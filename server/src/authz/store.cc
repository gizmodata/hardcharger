#include "authz/store.hpp"

#include "store_format.hpp"

#include <openssl/rand.h>

#include <algorithm>
#include <boost/json.hpp>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <duckdb.hpp>
#include <duckdb/common/file_open_flags.hpp>
#include <duckdb/common/local_file_system.hpp>
#include <duckdb/common/virtual_file_system.hpp>
#include <filesystem>
#include <limits>
#include <mutex>
#include <random>
#include <regex>
#include <set>
#include <string_view>
#include <thread>
#include <tuple>

#include "authz/authz.hpp"
#include "authz/duckdb_internal.hpp"
#include "authz/store_link.hpp"
#include "logging.hpp"
#include "redact.hpp"
#include "../platform.hpp"

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace hardcharger::authz {

namespace dd = duckdb;

bool IsStoreUnavailable(const arrow::Status& status) {
  return !status.ok() && status.message().find(kStoreUnavailable) != std::string::npos;
}

namespace {

namespace compat = hardcharger::authz::ddb;

// Format 2.0 is 2.14's. Its major is 2 so that Hardcharger 2.13 and earlier refuse a store 2.14
// upgraded (they accept a whole-number version up to 1, and read "1.1" as 1): those servers
// would run on it without 2.14's sign-in protections and could not create users. Released
// stores ("1", or no version: 1.0) and the 2.14 preview format 1.1 are migrated in place
// (ReadSchemaVersion).
constexpr StoreFormat kRbacFormat{2, 0};
constexpr const char* kSchema = "rbac_store.hardcharger_rbac";

std::string T(const char* table) { return std::string(kSchema) + "." + table; }

std::string Lower(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
  return text;
}

// libpq's and the postgres scanner's ways of saying the server is not there (as
// opposed to refusing a statement).
bool LooksUnreachable(const std::string& message) {
  for (const char* text :
       {"Unable to connect to Postgres", "Connection refused", "could not connect to server",
        "connection to server", "server closed the connection", "no connection to the server",
        "terminating connection", "could not receive data from server", "could not send data to server",
        "SSL SYSCALL error", "SSL connection has been closed", "timeout expired", "Connection timed out",
        "canceling statement due to statement timeout", "Operation timed out", "Network is unreachable",
        "No route to host", "could not translate host name"}) {
    if (message.find(text) != std::string::npos) return true;
  }
  return false;
}

arrow::Status StoreError(const std::string& what, const std::string& detail) {
  if (LooksUnreachable(detail)) {
    return arrow::Status::IOError(std::string("Hardcharger ") + kStoreUnavailable + ": " + what + ": " + detail);
  }
  return arrow::Status::IOError("Hardcharger access-control store: " + what + ": " + detail);
}

// A statement's error as Call() reports it, refiled by StoreError.
arrow::Status Refile(const arrow::Status& status, const std::string& what) {
  constexpr std::string_view kPrefix = "Hardcharger access-control store: statement failed: ";
  const std::string& message = status.message();
  if (message.rfind(kPrefix, 0) != 0) return status;  // a timeout, already filed
  return StoreError(what, message.substr(kPrefix.size()));
}

// The first word of a store statement (the server's own SQL), to name it in the log
// without its values.
std::string Keyword(const std::string& sql) {
  const auto start = sql.find_first_not_of(" \t\n");
  if (start == std::string::npos) return {};
  const auto end = sql.find_first_of(" \t\n(", start);
  std::string word = sql.substr(start, end == std::string::npos ? std::string::npos : end - start);
  std::transform(word.begin(), word.end(), word.begin(), [](unsigned char c) { return std::toupper(c); });
  return word;
}

arrow::Result<dd::unique_ptr<dd::QueryResult>> Query(StoreLink& conn, const std::string& sql) {
  auto result = conn.Call([sql](dd::Connection& c) -> dd::unique_ptr<dd::QueryResult> { return c.Query(sql); },
                          Keyword(sql));
  if (!result.ok()) return Refile(result.status(), "statement failed");
  return result;
}

arrow::Status Exec(StoreLink& conn, const std::string& sql) {
  ARROW_ASSIGN_OR_RAISE(auto result, Query(conn, sql));
  if (result->HasError()) return StoreError("statement failed", result->GetError());
  return arrow::Status::OK();
}

// A store query's rows. Cells are read through one row view of the result: DuckDB's
// ColumnDataCollection::GetValue builds a view of every row for each cell it reads, which
// made reading the store quadratic in its rows (5,000 owners: 1.5 s for one load, and each
// CREATE TABLE loaded twice).
class StoreRows {
 public:
  StoreRows() = default;  // a snapshot group that did not change
  explicit StoreRows(dd::unique_ptr<dd::QueryResult> result)
      : result_(std::move(result)), rows_(result_->Collection().GetRows()) {}
  dd::idx_t size() const { return rows_ ? rows_->size() : 0; }
  dd::Value GetValue(dd::idx_t col, dd::idx_t row) const { return rows_->GetValue(col, row); }

 private:
  dd::unique_ptr<dd::QueryResult> result_;
  std::optional<dd::ColumnDataRowCollection> rows_;
};

dd::idx_t RowCount(const StoreRows& rows) { return rows.size(); }

arrow::Result<std::unique_ptr<StoreRows>> Run(StoreLink& conn, const std::string& sql,
                                              dd::vector<dd::Value> params = {}) {
  auto result = conn.Call([sql, params = std::move(params)](dd::Connection& c) mutable -> dd::unique_ptr<dd::QueryResult> {
    auto stmt = c.Prepare(sql);
    if (stmt->HasError()) throw std::runtime_error("prepare failed: " + stmt->GetError());
    auto out = compat::ExecuteMaterialized(*stmt, params);
    if (out->HasError()) throw std::runtime_error(out->GetError());
    return out;
  }, Keyword(sql));
  if (!result.ok()) return Refile(result.status(), "statement failed");
  return std::make_unique<StoreRows>(std::move(*result));
}

dd::Value Text(const std::string& s) { return dd::Value(s); }
dd::Value OptText(const std::optional<std::string>& s) {
  return s ? dd::Value(*s) : dd::Value(dd::LogicalType::VARCHAR);
}
dd::Value Bool(bool b) { return dd::Value::BOOLEAN(b); }
dd::Value BigInt(int64_t v) { return dd::Value::BIGINT(v); }

// A statement failed because its table isn't there (a store an older server created).
bool IsMissingTableMessage(const std::string& text) {
  const std::string message = Lower(text);
  return message.find("does not exist") != std::string::npos || message.find("not found") != std::string::npos;
}

bool IsMissingTable(const arrow::Status& status) {
  const std::string message = Lower(status.message());
  return message.find("does not exist") != std::string::npos ||
         message.find("not found") != std::string::npos;
}

// String lists are stored as JSON arrays (["a","b"]).
std::string ToJson(const std::vector<std::string>& values) {
  boost::json::array array;
  for (const auto& value : values) array.emplace_back(value);
  return boost::json::serialize(array);
}
std::vector<std::string> FromJson(const std::string& text) {
  if (text.empty()) return {};
  boost::system::error_code ec;
  const auto parsed = boost::json::parse(text, ec);
  if (ec || !parsed.is_array()) return {};
  std::vector<std::string> out;
  for (const auto& v : parsed.as_array()) {
    if (v.is_string()) out.emplace_back(v.as_string());
  }
  return out;
}

std::string GetString(const StoreRows& result, dd::idx_t col, dd::idx_t row) {
  auto v = result.GetValue(col, row);
  return v.IsNull() ? std::string() : v.ToString();
}
std::optional<std::string> GetOptString(const StoreRows& result, dd::idx_t col, dd::idx_t row) {
  auto v = result.GetValue(col, row);
  if (v.IsNull()) return std::nullopt;
  return v.ToString();
}
bool GetBool(const StoreRows& result, dd::idx_t col, dd::idx_t row) {
  auto v = result.GetValue(col, row);
  return !v.IsNull() && v.GetValue<bool>();
}

std::string ScopeName(GrantScope scope) {
  switch (scope) {
    case GrantScope::kObject:
      return "object";
    case GrantScope::kSchema:
      return "schema";
    case GrantScope::kCatalog:
      return "catalog";
  }
  return "object";
}
GrantScope ScopeFrom(const std::string& s) {
  if (s == "schema") return GrantScope::kSchema;
  if (s == "catalog") return GrantScope::kCatalog;
  return GrantScope::kObject;
}

std::optional<Privilege> PrivilegeFrom(const std::string& name) {
  for (auto p : {Privilege::kSelect, Privilege::kInsert, Privilege::kUpdate, Privilege::kDelete,
                 Privilege::kCreateTable, Privilege::kCreateView, Privilege::kCreateSchema,
                 Privilege::kDropTable, Privilege::kDropView, Privilege::kDropSchema,
                 Privilege::kAlterTable, Privilege::kAlterView, Privilege::kCreateMacro,
                 Privilege::kDropMacro, Privilege::kCreateType, Privilege::kDropType,
                 Privilege::kCreateTrigger, Privilege::kDropTrigger, Privilege::kUsage,
                 Privilege::kCreateSequence, Privilege::kDropSequence, Privilege::kMaintain,
                 Privilege::kExecute, Privilege::kAll}) {
    if (PrivilegeName(p) == name) return p;
  }
  return std::nullopt;
}

std::string ObjectTypeName(ObjectType t) {
  switch (t) {
    case ObjectType::kTable:
      return "table";
    case ObjectType::kView:
      return "view";
    case ObjectType::kSchema:
      return "schema";
    case ObjectType::kSequence:
      return "sequence";  // never recorded
    case ObjectType::kTableFunction:
      return "table_function";  // never recorded
    case ObjectType::kTrigger:
      return "trigger";
  }
  return "table";
}
ObjectType ObjectTypeFrom(const std::string& s) {
  if (s == "view") return ObjectType::kView;
  if (s == "schema") return ObjectType::kSchema;
  if (s == "trigger") return ObjectType::kTrigger;
  return ObjectType::kTable;
}

std::string OwnerKindName(OwnerKind k) {
  switch (k) {
    case OwnerKind::kSystem:
      return "system";
    case OwnerKind::kUser:
      return "user";
    case OwnerKind::kRole:
      return "role";
  }
  return "system";
}
OwnerKind OwnerKindFrom(const std::string& s) {
  if (s == "user") return OwnerKind::kUser;
  if (s == "role") return OwnerKind::kRole;
  return OwnerKind::kSystem;
}

bool IsRetryableConflict(const std::string& message) {
  return message.find("could not serialize") != std::string::npos ||
         message.find("onflict") != std::string::npos ||  // DuckDB write-write conflicts
         message.find("deadlock detected") != std::string::npos;
}

bool LooksLikePostgres(const std::string& uri) {
  return uri.rfind("postgresql://", 0) == 0 || uri.rfind("postgres://", 0) == 0 ||
         uri.find("dbname=") != std::string::npos || uri.find("host=") != std::string::npos;
}

// The connection string with bounds on every way libpq can wait, each unless the string
// sets it already: connect_timeout (the whole connection setup, sign-in included), TCP
// keepalives and tcp_user_timeout (a peer that vanished without a reset; Linux), and the
// session's statement_timeout (a statement the server is slow to finish, lock waits
// included). The store's own deadline (StoreLink) covers what none of these can see,
// such as a paused server whose kernel still acknowledges.
std::string WithTimeouts(const std::string& uri, std::chrono::milliseconds timeout) {
  const int64_t seconds = std::max<int64_t>(2, (timeout.count() + 999) / 1000);  // libpq's minimum is 2
  const int64_t idle = std::max<int64_t>(1, seconds / 2);
  const std::vector<std::pair<std::string, std::string>> wanted = {
      {"connect_timeout", std::to_string(seconds)},
      {"keepalives", "1"},
      {"keepalives_idle", std::to_string(idle)},
      {"keepalives_interval", std::to_string(std::max<int64_t>(1, idle / 2))},
      {"keepalives_count", "3"},
      {"tcp_user_timeout", std::to_string(timeout.count())},
  };
  const std::string statement_timeout = "-c statement_timeout=" + std::to_string(timeout.count());
  const bool url = uri.rfind("postgresql://", 0) == 0 || uri.rfind("postgres://", 0) == 0;
  std::string out = uri;
  if (url) {
    // libpq allows '?' in the user info: the query starts at the first '?' after it.
    const auto scheme_end = uri.find("://") + 3;
    auto start = scheme_end;
    if (const auto at = uri.rfind('@'); at != std::string::npos && at >= scheme_end) start = at + 1;
    const auto query = uri.find('?', start);
    std::set<std::string> present;
    if (query != std::string::npos) {
      std::string rest = uri.substr(query + 1);
      for (std::size_t i = 0; i <= rest.size();) {
        auto amp = rest.find('&', i);
        if (amp == std::string::npos) amp = rest.size();
        const std::string pair = rest.substr(i, amp - i);
        present.insert(pair.substr(0, pair.find('=')));
        i = amp + 1;
      }
    }
    char separator = query == std::string::npos ? '?' : '&';
    if (separator == '&' && (out.back() == '&' || out.back() == '?')) separator = 0;
    auto append = [&](const std::string& key, const std::string& value) {
      if (present.contains(key)) return;
      if (separator != 0) out += separator;
      out += key + "=" + value;
      separator = '&';
    };
    for (const auto& [key, value] : wanted) append(key, value);
    std::string encoded;  // percent-encoded for the query string
    for (char c : statement_timeout) {
      if (c == ' ') encoded += "%20";
      else if (c == '=') encoded += "%3D";
      else encoded += c;
    }
    append("options", encoded);
    return out;
  }
  auto has = [&](const std::string& key) {
    return std::regex_search(uri, std::regex("(^|\\s)" + key + "\\s*="));
  };
  for (const auto& [key, value] : wanted) {
    if (!has(key)) out += " " + key + "=" + value;
  }
  if (!has("options")) out += " options='" + statement_timeout + "'";
  return out;
}

std::string Quote(const std::string& text) {
  std::string quoted = "'";
  for (char c : text) {
    if (c == '\'') quoted += '\'';
    quoted += c;
  }
  return quoted + "'";
}

// A DuckDB store's files (the database, its WAL, and the WAL's checkpoint and recovery
// copies) hold password hashes, so whatever the store's own instance creates is created
// 0600, whatever the process's umask. (DuckDB's private flag refuses an existing file,
// so it is asked for only when the file is new.)
class PrivateLocalFileSystem : public dd::LocalFileSystem {
 public:
  dd::unique_ptr<dd::FileHandle> OpenFile(const std::string& path, dd::FileOpenFlags flags,
                                          dd::optional_ptr<dd::FileOpener> opener) override {
    if ((flags.CreateFileIfNotExists() || flags.OverwriteExistingFile()) && !FileExists(path, opener)) {
      try {
        return dd::LocalFileSystem::OpenFile(path, flags | dd::FileFlags::FILE_FLAGS_PRIVATE, opener);
      } catch (const std::exception&) {
        if (!FileExists(path, opener)) throw;  // not a race with another open
      }
    }
    return dd::LocalFileSystem::OpenFile(path, flags, opener);
  }
};

#ifndef _WIN32
// The store's file holds password hashes and grants: no one but the server's user may
// read it, and anyone else who could write it could grant themselves anything.
arrow::Status CheckPrivate(const std::filesystem::path& file) {
  struct stat st {};
  if (::stat(file.c_str(), &st) != 0) return arrow::Status::OK();  // not there (yet)
  if (!S_ISREG(st.st_mode)) {
    return arrow::Status::Invalid("Hardcharger access control: the DuckDB store ", file.string(),
                                  " is not a regular file");
  }
  if ((st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
    char mode[8];
    std::snprintf(mode, sizeof(mode), "%04o", static_cast<unsigned>(st.st_mode & 07777));
    return arrow::Status::Invalid(
        "Hardcharger access control: the DuckDB store ", file.string(), " has mode ", mode,
        ", so other users of this host can read or change it; it holds password hashes and "
        "grants. Restrict it to the server's user (chmod 600 '",
        file.string(), "') and start again");
  }
  return arrow::Status::OK();
}
#endif

// The DuckDB store's file: absolute, its directory there, and (POSIX) private if it
// exists already.
arrow::Result<std::string> PrepareStoreFile(const std::string& given) {
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path file = fs::absolute(PathFromUtf8(given), ec);
  if (ec) return arrow::Status::Invalid("Hardcharger access control: no DuckDB store file '", given, "'");
  file = file.lexically_normal();
  if (!fs::is_directory(file.parent_path(), ec)) {
    return arrow::Status::Invalid("Hardcharger access control: the DuckDB store's directory ",
                                  Utf8NativePath(file.parent_path()), " does not exist");
  }
#ifndef _WIN32
  for (const char* suffix : {"", ".wal", ".wal.checkpoint", ".wal.recovery"}) {
    ARROW_RETURN_NOT_OK(CheckPrivate(fs::path(file.string() + suffix)));
  }
#endif
  return Utf8NativePath(file);
}

}  // namespace

// ---------------------------------------------------------------------------

std::string DuckDBStoreFile(const std::string& store_uri) { return RbacStore::DuckDBFile(store_uri); }

bool IsMissingSignInRecords(const std::string& message) {
  return message.find("login_events") != std::string::npos && IsMissingTableMessage(message);
}

std::string StoreConnectionWithTimeouts(const std::string& uri, std::chrono::milliseconds timeout) {
  return WithTimeouts(uri, timeout);
}

std::string RbacStore::DuckDBFile(const std::string& uri) {
  if (uri.rfind("duckdb:", 0) == 0) return uri.substr(7);
  std::string lower = uri;
  std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
  const std::string suffix = ".duckdb";
  if (lower.size() > suffix.size() && lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0 &&
      !LooksLikePostgres(uri)) {
    return uri;
  }
  return {};
}

bool StoreOpenIsRetryable(const arrow::Status& status) {
  if (status.ok()) return false;
  const std::string& message = status.message();
  // What waiting can't fix, even inside a "connection to server ... failed" message.
  for (const char* text : {"password authentication failed", "authentication failed", "no pg_hba.conf entry",
                           "does not exist", "has not been initialized", "permission denied", "is in use by another process",
                           "invalid connection option", "invalid URI", "missing \"=\"", "SSL is not enabled",
                           "server does not support SSL"}) {
    if (message.find(text) != std::string::npos) return false;
  }
  for (const char* text : {"the database system is starting up", "the database system is shutting down",
                           "the database system is in recovery mode", "the database system is not yet accepting",
                           "too many clients already", "too many connections", "remaining connection slots are reserved"}) {
    if (message.find(text) != std::string::npos) return true;
  }
  return IsStoreUnavailable(status);
}

arrow::Result<std::unique_ptr<RbacStore>> RbacStore::Open(const StoreOptions& options) {
  const auto started = std::chrono::steady_clock::now();
  const auto give_up = started + std::max(options.startup_timeout, std::chrono::milliseconds(0));
  auto wait = std::chrono::milliseconds(500);
  for (int attempt = 1;; ++attempt) {
    // A fresh instance each time: nothing of a failed attempt is reused.
    std::unique_ptr<RbacStore> store(new RbacStore());
    store->options_ = options;
    if (store->options_.timeout.count() <= 0) store->options_.timeout = std::chrono::milliseconds(10000);
    const arrow::Status opened = store->Redacted(store->OpenStore());
    if (opened.ok()) {
      if (attempt > 1) {
        Log(LogLevel::kInfo, "the access control store answered; startup goes on",
            {{"attempt", std::to_string(attempt)}});
      }
      return store;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!StoreOpenIsRetryable(opened) || now >= give_up) {
      if (attempt == 1) return opened;
      return arrow::Status(opened.code(), opened.message() + " (gave up after " + std::to_string(attempt) +
                                              " attempts in " +
                                              std::to_string(std::chrono::duration_cast<std::chrono::seconds>(now - started).count()) +
                                              " s, rbac_store_startup_timeout_seconds)");
    }
    const auto pause = std::min(wait, std::chrono::duration_cast<std::chrono::milliseconds>(give_up - now));
    Log(LogLevel::kWarning, "the access control store can't be reached yet; trying again",
        {{"attempt", std::to_string(attempt)},
         {"retry_in_seconds", std::to_string(static_cast<double>(pause.count()) / 1000.0).substr(0, 4)},
         {"error", opened.message()}});
    store.reset();  // its DuckDB instance and secret directory go before the wait
    std::this_thread::sleep_for(pause);
    wait = std::min(wait * 2, std::chrono::milliseconds(10000));
  }
}

arrow::Status RbacStore::OpenStore() {
  const std::string& uri = options_.uri;
  const bool duckdb_file = uri.rfind("duckdb:", 0) == 0 || !DuckDBFile(uri).empty();
  if (duckdb_file) {
    const std::string file = DuckDBFile(uri);
    if (file.empty()) {
      return arrow::Status::Invalid("Hardcharger access control: duckdb: needs a file (duckdb:/path/to/rbac.duckdb)");
    }
    ARROW_ASSIGN_OR_RAISE(file_path_, PrepareStoreFile(file));
  }
  dd::DBConfig config;
  config.SetOptionByName("hardcharger_require_extension_repository_opt_in", dd::Value::BOOLEAN(true));
  if (duckdb_file) {
    config.file_system = dd::make_uniq<dd::VirtualFileSystem>(dd::make_uniq<PrivateLocalFileSystem>());
  }
  // The store is small: nothing spills to a temporary directory (by default a .tmp in
  // the working directory, which the serving instance can read).
  config.SetOptionByName("temp_directory", dd::Value(""));
  // The private instance must not pick up secrets from the host's DuckDB
  // profile (a default PostgreSQL secret there would change where the store
  // connects), so it gets an empty secret directory of its own.
  std::error_code ec;
  auto secret_dir = std::filesystem::temp_directory_path(ec) /
                    ("hardcharger-rbac-store-" + StoreTransaction::NewId());
  if (ec || !std::filesystem::create_directory(secret_dir, ec) || ec) {
    return StoreError("could not start", "no private secret directory");
  }
  std::filesystem::permissions(secret_dir, std::filesystem::perms::owner_all,
                               std::filesystem::perm_options::replace, ec);
  secret_dir_ = secret_dir.string();
  config.SetOptionByName("secret_directory", dd::Value(secret_dir_));
  try {
    link_ = std::make_shared<StoreLink>(std::make_unique<dd::DuckDB>(nullptr, &config), options_.timeout);
  } catch (const std::exception& e) {
    return StoreError("could not start", e.what());
  }
  auto& conn = *link_;

  if (uri == "memory") {
    description_ = "in-memory (tests only)";
    ARROW_RETURN_NOT_OK(Exec(conn, "ATTACH ':memory:' AS rbac_store"));
  } else if (duckdb_file) {
    description_ = "DuckDB file " + file_path_ + " (one server only)";
    if (options_.read_only && !std::filesystem::exists(PathFromUtf8(file_path_), ec)) {
      return arrow::Status::Invalid("Hardcharger access control: the access control store has not been initialized: "
                                    "the DuckDB store file ", file_path_, " does not exist");
    }
    // A read-only opening that records sign-ins (--verify-credentials) opens the file for
    // writing from the start, waiting up to the store's timeout for another such opening to
    // close it: a DuckDB file has one writer, so overlapping checks run one after another,
    // each reading the records of the one before and writing its own.
    const bool exclusive = options_.read_only && options_.record_sign_ins;
    const auto give_up = std::chrono::steady_clock::now() + options_.timeout;
    dd::unique_ptr<dd::QueryResult> attach;
    for (int attempt = 0;; ++attempt) {
      ARROW_ASSIGN_OR_RAISE(attach, Query(conn, "ATTACH " + Quote(file_path_) + " AS rbac_store" +
                                                    (options_.read_only && !exclusive ? " (READ_ONLY)" : "")));
      if (!exclusive || !attach->HasError() || attach->GetError().find("Could not set lock") == std::string::npos ||
          std::chrono::steady_clock::now() >= give_up) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(std::min(20 * (attempt + 1), 200)));
    }
    if (exclusive && !attach->HasError()) sign_ins_writable_ = exclusive_file_ = true;
    if (attach->HasError()) {
      std::string error = attach->GetError();
      if (auto nl = error.find('\n'); nl != std::string::npos) error.resize(nl);
      // DuckDB's file lock (Windows: the file's sharing mode): another process has it open.
      if (error.find("Could not set lock") != std::string::npos ||
          error.find("being used by another process") != std::string::npos) {
        return StoreError("the DuckDB store " + file_path_ + " is in use by another process",
                          error +
                              ". A DuckDB store serves a single server; for several replicas, use a "
                              "PostgreSQL store (rbac_store_uri: postgresql://...)");
      }
      return StoreError("could not open the DuckDB store " + file_path_, error);
    }
  } else if (LooksLikePostgres(uri)) {
    description_ = "PostgreSQL";
    ARROW_ASSIGN_OR_RAISE(auto load, Query(conn, "LOAD postgres"));
    if (load->HasError()) {
      ARROW_RETURN_NOT_OK(Exec(conn, "INSTALL postgres"));
      ARROW_RETURN_NOT_OK(Exec(conn, "LOAD postgres"));
    }
    connect_uri_ = WithTimeouts(uri, options_.timeout);
    // The connection string carries credentials: never log it (Redacted() takes it out of
    // every error, as given and as rewritten).
    ARROW_ASSIGN_OR_RAISE(auto attach, Query(conn, "ATTACH " + Quote(connect_uri_) + " AS rbac_store (TYPE postgres" +
                                                       std::string(options_.read_only ? ", READ_ONLY)" : ")")));
    if (attach->HasError()) {
      std::string error = attach->GetError();
      if (auto nl = error.find('\n'); nl != std::string::npos) error.resize(nl);
      return StoreError("could not connect to the PostgreSQL store", error);
    }
  } else {
    return arrow::Status::Invalid(
        "Hardcharger access control: the store must be a PostgreSQL connection string "
        "(postgresql://user@host/db or 'host=... dbname=...') or a DuckDB file "
        "(duckdb:/path/to/rbac.duckdb)");
  }

  if (options_.read_only) {
    ARROW_RETURN_NOT_OK(ReadSchemaVersion().status());
    ARROW_RETURN_NOT_OK(ProbeSystemAdmins());
    return CheckOwnership();
  }
  // Two replicas starting at once can race on CREATE ... IF NOT EXISTS.
  arrow::Status init;
  for (int attempt = 0; attempt < 5; ++attempt) {
    init = InitializeSchema();
    if (init.ok() || IsStoreUnavailable(init) || init.IsInvalid()) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(100 * (attempt + 1)));
  }
  ARROW_RETURN_NOT_OK(init);
  ARROW_RETURN_NOT_OK(ProbeSystemAdmins());
  ARROW_RETURN_NOT_OK(CheckOwnership());
  CheckpointFile();
  return arrow::Status::OK();
}

arrow::Status RbacStore::ProbeSystemAdmins() {
  // Outside any transaction, so a table that can't be read fails only this statement.
  auto probe = Run(*link_, "SELECT principal_kind, principal_id, granted_by FROM " + T("system_admins") + " LIMIT 0");
  if (probe.ok()) {
    system_admins_readable_ = true;
    return arrow::Status::OK();
  }
  if (IsStoreUnavailable(probe.status())) return probe.status();
  system_admins_readable_ = false;
  // A store an earlier version made, opened read-only, has no such table: nothing to say.
  const bool expected = options_.read_only && probe.status().message().find("does not exist") != std::string::npos;
  if (!expected) {
    Log(LogLevel::kWarning,
        "the access control store's SYSTEM ADMIN grants can't be read: nobody holds SYSTEM ADMIN, and it can't be "
        "granted, until the table hardcharger_rbac.system_admins is repaired (or dropped: a server creates it "
        "when it starts) and this server restarted. The administrator is not affected",
        {{"error", Redact(probe.status().message())}});
  }
  return arrow::Status::OK();
}

std::string RbacStore::Redact(const std::string& text) const {
  return RedactCredentials(text, {connect_uri_, options_.uri});
}

arrow::Status RbacStore::Redacted(const arrow::Status& status) const {
  if (status.ok()) return status;
  return arrow::Status(status.code(), Redact(status.message()));
}

StoreTurn::~StoreTurn() {
  if (store_) store_->Unlock();
}

arrow::Status RbacStore::Lock(StoreTurn& turn) {
  UniqueMutexLock lock(turn_mutex_);
  const uint64_t ticket = next_ticket_++;
  // Checked at every handover, and between them often enough to notice a hang well within
  // the timeout. The callers ahead may take long (reading a large store is work of their
  // own, not the store's), but a statement outstanding for the whole timeout is a store that
  // doesn't answer, and the line behind it gives up.
  const auto check = std::clamp<std::chrono::milliseconds>(options_.timeout / 10, std::chrono::milliseconds(10),
                                                           std::chrono::milliseconds(250));
  while (serving_ != ticket) {
    if (link_->Hung()) {
      abandoned_.insert(ticket);
      return link_->TimedOut();
    }
    turn_cv_.wait_for(lock.native(), check);
  }
  turn.store_ = this;
  return arrow::Status::OK();
}

void RbacStore::Unlock() {
  MutexLock lock(turn_mutex_);
  ++serving_;
  while (abandoned_.erase(serving_) > 0) ++serving_;
  turn_cv_.notify_all();
}

// A DuckDB store keeps nothing in its WAL past a write: each change is checkpointed into
// the database file at once. A WAL lost or replaced (DuckDB skips one it can't read, and
// with it every change since the last checkpoint: a REVOKE would come undone) then costs
// nothing. Writes are rare (access-control statements), so this is cheap. A failed
// checkpoint leaves the change in the WAL, committed: the next write tries again.
void RbacStore::CheckpointFile() {
  if (file_path_.empty()) return;
  (void)Query(*link_, "CHECKPOINT rbac_store");
}

RbacStore::~RbacStore() {
  link_.reset();
  if (!secret_dir_.empty()) {
    std::error_code ec;
    std::filesystem::remove_all(secret_dir_, ec);
  }
}

// The store says which cluster it serves (meta cluster_id, written by the first server
// with a cluster_id to open it): grants name catalogs, and another cluster's catalogs of
// the same names are other data. Replicas of one cluster share the store; another
// cluster is refused unless sharing is asked for (rbac_store_shared).
arrow::Status RbacStore::CheckOwnership() {
  auto& conn = *link_;
  auto read = [&]() -> arrow::Result<std::string> {
    ARROW_ASSIGN_OR_RAISE(auto r, Run(conn, "SELECT value FROM " + T("meta") + " WHERE key = 'cluster_id'"));
    return RowCount(*r) == 0 ? std::string() : GetString(*r, 0, 0);
  };
  ARROW_ASSIGN_OR_RAISE(cluster_id_, read());
  // A read-only opening never claims the store: a server does, when it first serves it.
  if (cluster_id_.empty() && !options_.cluster_id.empty() && !options_.read_only) {
    ARROW_RETURN_NOT_OK(Run(conn,
                            "INSERT INTO " + T("meta") +
                                " (key, value) SELECT 'cluster_id', $1 WHERE NOT EXISTS (SELECT 1 FROM " + T("meta") +
                                " WHERE key = 'cluster_id')",
                            {Text(options_.cluster_id)})
                            .status());
    ARROW_ASSIGN_OR_RAISE(cluster_id_, read());  // another cluster may have been first
  }
  if (!cluster_id_.empty() && !options_.cluster_id.empty() && !options_.shared &&
      Lower(cluster_id_) != Lower(options_.cluster_id)) {
    return arrow::Status::Invalid(
        "Hardcharger access control: the access control store belongs to cluster ", cluster_id_,
        ", and this server's cluster_id is ", options_.cluster_id,
        ". Grants name catalogs, so another cluster's grants would apply to this cluster's "
        "catalogs of the same names: give each cluster a store of its own, or set "
        "rbac_store_shared=true to share users, roles and grants between the clusters");
  }
  return arrow::Status::OK();
}

arrow::Result<std::string> RbacStore::ReadSchemaVersion() {
  auto& conn = *link_;
  auto rows = Run(conn, "SELECT COALESCE((SELECT value FROM " + T("meta") + " WHERE key = 'schema_version'), '1')");
  if (!rows.ok() && IsStoreUnavailable(rows.status())) return rows.status();
  if (!rows.ok() || RowCount(**rows) == 0) {
    return arrow::Status::Invalid(
        "Hardcharger access control: the access control store has not been initialized (no ", kSchema,
        " schema with a version): a server creates it when it first opens the store",
        rows.ok() ? std::string() : " (" + rows.status().message() + ")");
  }
  const auto version = GetString(**rows, 0, 0);
  const auto error = kRbacFormat.Check("the access control store's schema", version, {{1, 0}, {1, 1}});
  if (!error.empty()) return arrow::Status::Invalid("Hardcharger access control: ", error);
  return version;
}

namespace {
struct UserColumn {
  const char* name;
  const char* type;
};
constexpr UserColumn kUserColumns214[] = {{"idp_issuer", "VARCHAR"},
                                          {"idp_subject", "VARCHAR"},
                                          {"password_changed_at_ms", "BIGINT"},
                                          {"password_reset_fingerprint", "VARCHAR"},
                                          {"password_reset_by", "VARCHAR"},
                                          {"password_reset_at_ms", "BIGINT"}};

arrow::Result<std::set<std::string>> UserColumns(StoreLink& conn) {
  ARROW_ASSIGN_OR_RAISE(
      auto rows, Run(conn,
                     "SELECT column_name FROM information_schema.columns WHERE "
                     "table_catalog = 'rbac_store' AND table_schema = 'hardcharger_rbac' AND table_name = 'users'"));
  std::set<std::string> names;
  for (dd::idx_t r = 0; r < RowCount(*rows); ++r) names.insert(GetString(*rows, 0, r));
  return names;
}
arrow::Result<std::set<std::string>> PreviewPasswordTables(StoreLink& conn) {
  ARROW_ASSIGN_OR_RAISE(auto tables, Run(conn,
                                         "SELECT table_name FROM information_schema.tables WHERE "
                                         "table_catalog = 'rbac_store' AND table_schema = 'hardcharger_rbac' "
                                         "AND table_name IN ('password_changes', 'password_resets')"));
  std::set<std::string> names;
  for (dd::idx_t r = 0; r < RowCount(*tables); ++r) names.insert(GetString(*tables, 0, r));
  return names;
}
}  // namespace

arrow::Status RbacStore::UpgradeUserColumns() {
  auto& conn = *link_;
  const bool postgres = !connect_uri_.empty();
  const auto users = postgres ? "hardcharger_rbac.users" : T("users");
  auto native = [&](const std::string& sql) {
    return Exec(conn, postgres ? "CALL postgres_execute('rbac_store', " + Quote(sql) + ")" : sql);
  };
  ARROW_ASSIGN_OR_RAISE(auto columns, UserColumns(conn));
  for (const auto& col : kUserColumns214) {
    if (!columns.contains(col.name)) {
      ARROW_RETURN_NOT_OK(native("ALTER TABLE " + users + " ADD COLUMN IF NOT EXISTS " + col.name + " " + col.type));
    }
  }
  ARROW_RETURN_NOT_OK(
      native("CREATE UNIQUE INDEX IF NOT EXISTS users_sso_identity ON " + users + " (idp_issuer, idp_subject)"));
  if (postgres) ARROW_RETURN_NOT_OK(Exec(conn, "CALL postgres_clear_cache()"));

  // Early local 2.14 builds kept password metadata in two one-to-one tables.
  // Copy and retire each table in one transaction so restarting cannot replay stale data.
  ARROW_ASSIGN_OR_RAISE(auto legacy, PreviewPasswordTables(conn));
  for (const auto& name : legacy) {
    const std::string assignments = name == "password_changes"
                                        ? "password_changed_at_ms = p.changed_at_ms"
                                        : "password_reset_fingerprint = p.password_fingerprint, password_reset_by = "
                                          "p.set_by, password_reset_at_ms = p.set_at_ms";
    const auto table = T(name.c_str());
    ARROW_RETURN_NOT_OK(Exec(conn, "BEGIN TRANSACTION"));
    auto status = Exec(conn, "UPDATE " + T("users") + " AS u SET " + assignments + " FROM " + table +
                                 " AS p WHERE u.user_id = p.user_id");
    if (status.ok()) status = Exec(conn, "DROP TABLE " + table);
    if (status.ok()) status = Exec(conn, "COMMIT");
    if (!status.ok()) {
      (void)Exec(conn, "ROLLBACK");
      return status;
    }
  }
  return arrow::Status::OK();
}

arrow::Status RbacStore::InitializeSchema() {
  auto& conn = *link_;
  ARROW_RETURN_NOT_OK(Exec(conn, std::string("CREATE SCHEMA IF NOT EXISTS ") + kSchema));
  const std::string ddl[] = {
      "CREATE TABLE IF NOT EXISTS " + T("meta") + " (key VARCHAR PRIMARY KEY, value VARCHAR NOT NULL)",
      "CREATE TABLE IF NOT EXISTS " + T("users") +
          " (user_id VARCHAR PRIMARY KEY, name VARCHAR NOT NULL, name_key VARCHAR NOT "
          "NULL "
          "UNIQUE, password_hash VARCHAR, enabled BOOLEAN NOT NULL)",
      "CREATE TABLE IF NOT EXISTS " + T("roles") +
          " (role_id VARCHAR PRIMARY KEY, name VARCHAR NOT NULL, name_key VARCHAR NOT "
          "NULL "
          "UNIQUE, builtin BOOLEAN NOT NULL)",
      "CREATE TABLE IF NOT EXISTS " + T("memberships") +
          " (member_kind VARCHAR NOT NULL, member_id VARCHAR NOT NULL, role_id VARCHAR "
          "NOT "
          "NULL, admin_option BOOLEAN NOT NULL, granted_by VARCHAR, PRIMARY KEY "
          "(member_kind, "
          "member_id, role_id))",
      "CREATE TABLE IF NOT EXISTS " + T("object_grants") +
          " (grant_id VARCHAR PRIMARY KEY, role_id VARCHAR NOT NULL, scope VARCHAR NOT "
          "NULL, "
          "catalog_name VARCHAR NOT NULL, schema_path VARCHAR NOT NULL, object_name "
          "VARCHAR "
          "NOT NULL, privilege VARCHAR NOT NULL, columns VARCHAR NOT NULL, grant_option "
          "BOOLEAN NOT NULL, granted_by VARCHAR)",
      "CREATE TABLE IF NOT EXISTS " + T("owners") +
          " (object_key VARCHAR PRIMARY KEY, catalog_name VARCHAR NOT NULL, schema_path "
          "VARCHAR NOT NULL, object_name VARCHAR NOT NULL, object_type VARCHAR NOT NULL, "
          "owner_kind VARCHAR NOT NULL, owner_id VARCHAR NOT NULL, definition_hash "
          "VARCHAR NOT "
          "NULL)",
      // Which servers hold an object of a name in a catalog each server holds its own copy of
      // (Snapshot::holders), on a store servers share. 2.15.
      "CREATE TABLE IF NOT EXISTS " + T("name_holders") +
          " (object_key VARCHAR NOT NULL, catalog_name VARCHAR NOT NULL, schema_path VARCHAR NOT NULL, "
          "object_name VARCHAR NOT NULL, object_type VARCHAR NOT NULL, server VARCHAR NOT NULL)",
      // When each holder last said it runs (RbacStore::BeatHolder); seen_ms 0: it stopped.
      // seen_at is the store's own clock at the beat (servers' clocks may disagree): what
      // "still running" is read from. Written without bumping the data version.
      "CREATE TABLE IF NOT EXISTS " + T("name_holder_servers") +
          " (server VARCHAR PRIMARY KEY, seen_ms BIGINT NOT NULL, instance VARCHAR, seen_at TIMESTAMPTZ)",
      "CREATE TABLE IF NOT EXISTS " + T("tenants") +
          " (tenant_id VARCHAR PRIMARY KEY, name VARCHAR NOT NULL, name_key VARCHAR NOT "
          "NULL "
          "UNIQUE, default_catalog VARCHAR NOT NULL)",
      "CREATE TABLE IF NOT EXISTS " + T("principal_tenants") +
          " (principal_kind VARCHAR NOT NULL, principal_id VARCHAR NOT NULL, tenant_id "
          "VARCHAR NOT "
          "NULL, PRIMARY KEY (principal_kind, principal_id))",
      "CREATE TABLE IF NOT EXISTS " + T("catalog_tenants") +
          " (catalog_key VARCHAR PRIMARY KEY, catalog_name VARCHAR NOT NULL, tenant_id "
          "VARCHAR NOT "
          "NULL)",
      "CREATE TABLE IF NOT EXISTS " + T("group_mappings") +
          " (mapping_id VARCHAR PRIMARY KEY, issuer VARCHAR NOT NULL, group_name VARCHAR "
          "NOT "
          "NULL, role_id VARCHAR NOT NULL, UNIQUE (issuer, group_name, role_id))",
      "CREATE TABLE IF NOT EXISTS " + T("scoped_tokens") +
          " (token_id VARCHAR PRIMARY KEY, name VARCHAR NOT NULL, name_key VARCHAR NOT "
          "NULL, "
          "user_id VARCHAR NOT NULL, parent_id VARCHAR NOT NULL, privileges VARCHAR NOT "
          "NULL, "
          "catalogs VARCHAR NOT NULL, expires_at VARCHAR NOT NULL, created_by VARCHAR "
          "NOT NULL, "
          "UNIQUE (user_id, name_key))",
      "CREATE TABLE IF NOT EXISTS " + T("user_attributes") +
          " (user_id VARCHAR NOT NULL, attribute VARCHAR NOT NULL, value VARCHAR NOT "
          "NULL, "
          "PRIMARY KEY (user_id, attribute))",
      "CREATE TABLE IF NOT EXISTS " + T("row_policies") +
          " (policy_id VARCHAR PRIMARY KEY, name VARCHAR NOT NULL, table_key VARCHAR NOT "
          "NULL, "
          "catalog_name VARCHAR NOT NULL, schema_path VARCHAR NOT NULL, object_name "
          "VARCHAR NOT "
          "NULL, permissive BOOLEAN NOT NULL, role_ids VARCHAR NOT NULL, predicate "
          "VARCHAR NOT "
          "NULL)",
      "CREATE TABLE IF NOT EXISTS " + T("masking_policies") +
          " (policy_id VARCHAR PRIMARY KEY, name VARCHAR NOT NULL, name_key VARCHAR NOT "
          "NULL "
          "UNIQUE, parameter VARCHAR NOT NULL, parameter_type VARCHAR NOT NULL, "
          "return_type "
          "VARCHAR NOT NULL, body VARCHAR NOT NULL)",
      "CREATE TABLE IF NOT EXISTS " + T("mask_bindings") +
          " (table_key VARCHAR NOT NULL, column_key VARCHAR NOT NULL, catalog_name "
          "VARCHAR NOT "
          "NULL, schema_path VARCHAR NOT NULL, object_name VARCHAR NOT NULL, column_name "
          "VARCHAR "
          "NOT NULL, policy_id VARCHAR NOT NULL, exempt_role_ids VARCHAR NOT NULL, "
          "PRIMARY KEY "
          "(table_key, column_key))",
      "CREATE TABLE IF NOT EXISTS " + T("system_privileges") +
          " (role_id VARCHAR NOT NULL, privilege VARCHAR NOT NULL, admin_option BOOLEAN "
          "NOT NULL, "
          "granted_by VARCHAR NOT NULL, PRIMARY KEY (role_id, privilege, granted_by))",
      // The storage privileges that 2.1 and earlier don't know: READ / WRITE OBJECT STORAGE
      // and HTTP, and any storage privilege granted ON LOCATION (location '' is everywhere).
      // Since 2.14 also EXEMPT ROW POLICIES and EXEMPT MASKING POLICIES (location '').
      // A table of their own, so that a server that predates them never reads them (it
      // would take a location grant for one everywhere, or refuse the store for a name it
      // doesn't know): to it, their holders simply lack them.
      "CREATE TABLE IF NOT EXISTS " + T("storage_privileges") +
          " (role_id VARCHAR NOT NULL, privilege VARCHAR NOT NULL, location VARCHAR NOT NULL, "
          "admin_option BOOLEAN NOT NULL, granted_by VARCHAR NOT NULL, "
          "PRIMARY KEY (role_id, privilege, location, granted_by))",
      // SYSTEM ADMIN (2.14): who may act as the administrator in a session that asks to.
      // Format 1.1 records each grant against the principal that holds it.
      "CREATE TABLE IF NOT EXISTS " + T("system_admins") +
          " (principal_kind VARCHAR NOT NULL, principal_id VARCHAR NOT NULL, granted_by VARCHAR NOT NULL, "
          "PRIMARY KEY (principal_kind, principal_id))",
      // 2.14: the login guard's sign-in records (login_events.hpp). Not access-control data:
      // written without bumping the data version.
      "CREATE TABLE IF NOT EXISTS " + T("login_events") +
          " (event_id VARCHAR PRIMARY KEY, at_ms BIGINT NOT NULL, kind VARCHAR NOT NULL, "
          "user_key VARCHAR NOT NULL, user_name VARCHAR NOT NULL, address VARCHAR NOT NULL, "
          "origin VARCHAR NOT NULL)",
  };
  ARROW_RETURN_NOT_OK(Exec(conn, ddl[0]));  // meta, which says the schema's version
  ARROW_ASSIGN_OR_RAISE(auto previous_version, ReadSchemaVersion());
  for (const auto& sql : ddl) ARROW_RETURN_NOT_OK(Exec(conn, sql));
  ARROW_RETURN_NOT_OK(UpgradeUserColumns());
  if (!connect_uri_.empty()) {
    // A rolling window of committed versions and the keys changed by each. An older
    // writer advances data_version without a journal entry, forcing a full read.
    ARROW_RETURN_NOT_OK(Exec(conn, "CREATE TABLE IF NOT EXISTS " + T("snapshot_changes") +
                                       " (version BIGINT PRIMARY KEY, changed_keys VARCHAR NOT NULL)"));
    ARROW_RETURN_NOT_OK(Exec(conn,
                             "CALL postgres_execute('rbac_store', 'CREATE INDEX IF NOT EXISTS "
                             "name_holders_object_key ON hardcharger_rbac.name_holders (object_key)')"));
    // Every replica reads the newest sign-in records about once a second: in PostgreSQL by
    // an index (DuckDB can't create one through the attachment; a missing index only costs
    // time, so a failure here is not one).
    (void)Query(conn, "CALL postgres_execute('rbac_store', 'CREATE INDEX IF NOT EXISTS login_events_at ON " +
                          std::string("hardcharger_rbac.login_events (at_ms)')"));
    // A store an earlier 2.15 build made has no seen_at yet.
    ARROW_RETURN_NOT_OK(Exec(conn, "CALL postgres_execute('rbac_store', 'ALTER TABLE hardcharger_rbac.name_holder_servers "
                                   "ADD COLUMN IF NOT EXISTS seen_at TIMESTAMPTZ')"));
  }
  ARROW_RETURN_NOT_OK(Run(conn, "INSERT INTO " + T("meta") +
                                    " (key, value) SELECT 'data_version', '1' WHERE NOT EXISTS (SELECT 1 FROM " +
                                    T("meta") + " WHERE key = 'data_version')")
                          .status());
  // Before 2.2, READ / WRITE FILESYSTEM also covered object storage and URLs: whoever held
  // one everywhere keeps that reach, once, as the new privileges everywhere (with its
  // admin option and grantor). An administrator can revoke them.
  ARROW_RETURN_NOT_OK(
      Run(conn, "INSERT INTO " + T("storage_privileges") +
                    " (role_id, privilege, location, admin_option, granted_by) SELECT s.role_id, m.new_privilege, '', "
                    "s.admin_option, s.granted_by FROM " +
                    T("system_privileges") +
                    " s JOIN (VALUES ('READ FILESYSTEM', 'READ OBJECT STORAGE'), ('READ FILESYSTEM', 'READ HTTP'), "
                    "('WRITE FILESYSTEM', 'WRITE OBJECT STORAGE'), ('WRITE FILESYSTEM', 'WRITE HTTP')) "
                    "m(old_privilege, new_privilege) ON s.privilege = m.old_privilege "
                    "WHERE NOT EXISTS (SELECT 1 FROM " +
                    T("meta") +
                    " WHERE key = 'storage_privileges_split') "
                    "AND NOT EXISTS (SELECT 1 FROM " +
                    T("storage_privileges") +
                    " t WHERE t.role_id = s.role_id AND t.privilege = m.new_privilege AND t.location = '' "
                    "AND t.granted_by = s.granted_by)")
          .status());
  ARROW_RETURN_NOT_OK(
      Run(conn, "INSERT INTO " + T("meta") +
                    " (key, value) SELECT 'storage_privileges_split', '1' WHERE NOT EXISTS (SELECT 1 FROM " +
                    T("meta") + " WHERE key = 'storage_privileges_split')")
          .status());
  // Before 2.15 the store kept no holders: on a store servers share, every name with an owner
  // on record is held by servers not on record (kHoldersUnknown), once, so that no drop
  // takes it as free.
  if (shared_by_servers()) ARROW_RETURN_NOT_OK(
      Run(conn, "INSERT INTO " + T("name_holders") +
                    " (object_key, catalog_name, schema_path, object_name, object_type, server) SELECT o.object_key, "
                    "o.catalog_name, o.schema_path, o.object_name, o.object_type, '" + std::string(kHoldersUnknown) +
                    "' FROM " + T("owners") + " o WHERE NOT EXISTS (SELECT 1 FROM " + T("meta") +
                    " WHERE key = 'name_holders') AND NOT EXISTS (SELECT 1 FROM " + T("name_holders") +
                    " h WHERE h.object_key = o.object_key AND h.server = '" + std::string(kHoldersUnknown) + "')")
          .status());
  ARROW_RETURN_NOT_OK(
      Run(conn, "INSERT INTO " + T("meta") +
                    " (key, value) SELECT 'name_holders', '1' WHERE NOT EXISTS (SELECT 1 FROM " + T("meta") +
                    " WHERE key = 'name_holders')")
          .status());
  ARROW_RETURN_NOT_OK(
      Run(conn,
          "INSERT INTO " + T("roles") +
              " (role_id, name, name_key, builtin) SELECT $1, $2, $3, true WHERE NOT EXISTS (SELECT 1 FROM " +
              T("roles") + " WHERE role_id = $1)",
          {Text(kPublicRoleId), Text(kPublicRoleName), Text(FoldIdentifier(kPublicRoleName))})
          .status());
  // Publish the format only after every migration and seed has succeeded. A failed
  // migration can be retried from the legacy marker.
  if (previous_version == kRbacFormat.Text()) return arrow::Status::OK();
  const auto meta = T("meta");
  const auto version = Text(kRbacFormat.Text());
  ARROW_RETURN_NOT_OK(Run(conn,
                          "INSERT INTO " + meta +
                              " (key, value) SELECT 'schema_version', $1 WHERE NOT EXISTS (SELECT 1 FROM " + meta +
                              " WHERE key = 'schema_version')",
                          {version})
                          .status());
  ARROW_RETURN_NOT_OK(Run(conn,
                          "UPDATE " + meta +
                              " SET value = $1 WHERE key = 'schema_version' "
                              "AND COALESCE(value, '1') = $2",
                          {version, Text(previous_version)})
                          .status());
  ARROW_ASSIGN_OR_RAISE(auto recorded, ReadSchemaVersion());
  if (recorded != kRbacFormat.Text()) return StoreError("schema migration", "version changed during startup");
  return arrow::Status::OK();
}

std::string RbacStore::FormatVersion() { return kRbacFormat.Text(); }

arrow::Result<int64_t> RbacStore::CurrentVersion() {
  StoreTurn turn;
  ARROW_RETURN_NOT_OK(Lock(turn));
  return Redacted(VersionLocked());
}

arrow::Result<int64_t> RbacStore::VersionLocked() {
  ARROW_ASSIGN_OR_RAISE(auto result, Run(*link_, "SELECT value FROM " + T("meta") + " WHERE key = 'data_version'"));
  if (RowCount(*result) != 1) return StoreError("corrupt store", "no data version");
  const auto text = GetString(*result, 0, 0);
  int64_t version = 0;
  const auto end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, version);
  if (parsed.ec != std::errc{} || parsed.ptr != end || version < 1)
    return StoreError("corrupt store", "invalid data version");
  return version;
}

void StoreChanges::Key(const char* group, const std::string& key) {
  auto [it, added] = groups.try_emplace(group);
  if (added || !it->second.empty()) it->second.insert(key);
}

void StoreChanges::All(const char* group) { groups[group].clear(); }

std::string StoreChanges::Encode() const {
  boost::json::object result;
  for (const auto& [group, keys] : groups) {
    boost::json::array values;
    for (const auto& key : keys) values.emplace_back(key);
    result[group] = std::move(values);
  }
  return boost::json::serialize(result);
}

bool StoreChanges::Append(const std::string& encoded) {
  boost::system::error_code ec;
  auto parsed = boost::json::parse(encoded, ec);
  if (ec || !parsed.is_object()) return false;
  for (const auto& [name, values] : parsed.as_object()) {
    // An unfamiliar journal format must not advance a cache past a change it cannot interpret.
    static const std::set<std::string> known{"users",          "roles",         "memberships",       "object_grants",
                                             "names",          "privileges",    "row_policies",      "masking_policies",
                                             "mask_bindings",  "tenants",       "principal_tenants", "catalog_tenants",
                                             "group_mappings", "scoped_tokens", "system_admins"};
    const std::string group(name);
    if (!known.contains(group) || !values.is_array()) return false;
    if (values.as_array().empty()) All(group.c_str());
    for (const auto& value : values.as_array()) {
      if (!value.is_string()) return false;
      Key(group.c_str(), std::string(value.as_string()));
    }
  }
  return true;
}

arrow::Result<std::shared_ptr<const Snapshot>> RbacStore::Load() {
  StoreTurn turn;
  ARROW_RETURN_NOT_OK(Lock(turn));
  if (options_.read_only || !shared_by_servers()) {
    ARROW_ASSIGN_OR_RAISE(auto version, Redacted(VersionLocked()));
    return Redacted(LoadLocked(version, nullptr, {}));
  }
  // Pin one PostgreSQL MVCC snapshot across the version, journal and canonical rows.
  auto& conn = *link_;
  ARROW_RETURN_NOT_OK(Redacted(Exec(conn, "BEGIN TRANSACTION")));
  auto read = [&]() -> arrow::Result<std::shared_ptr<const Snapshot>> {
    ARROW_ASSIGN_OR_RAISE(auto version, VersionLocked());
    ARROW_ASSIGN_OR_RAISE(auto snap, CommittedLocked(version));
    ARROW_RETURN_NOT_OK(Exec(conn, "COMMIT"));
    return snap;
  }();
  if (!read.ok()) {
    // StoreLink rolls back a call that outlives its deadline. A synchronous connection
    // failure or PostgreSQL statement timeout still leaves our DuckDB transaction open.
    if (read.status().message().find("timed out after") == std::string::npos) (void)Query(conn, "ROLLBACK");
    return Redacted(read.status());
  }
  cached_ = *read;
  return read;
}

arrow::Result<std::shared_ptr<const Snapshot>> RbacStore::CommittedLocked(int64_t version) {
  const Snapshot* base = nullptr;
  StoreChanges changes;
  if (cached_ && cached_->version() > version)
    return StoreError("cannot refresh", "the store data version went backwards");
  if (cached_) {
    base = cached_.get();
    const auto from = base->version();
    if (from < version) {
      ARROW_ASSIGN_OR_RAISE(auto rows, Run(*link_,
                                           "SELECT version, changed_keys FROM " + T("snapshot_changes") +
                                               " WHERE version > $1 AND version <= $2 ORDER BY version",
                                           {BigInt(from), BigInt(version)}));
      if (RowCount(*rows) != static_cast<uint64_t>(version - from)) base = nullptr;
      for (dd::idx_t r = 0; base && r < RowCount(*rows); ++r) {
        if (rows->GetValue(0, r).GetValue<int64_t>() != from + static_cast<int64_t>(r) + 1 ||
            !changes.Append(GetString(*rows, 1, r)))
          base = nullptr;
      }
    }
  }
  return LoadLocked(version, base, changes);
}

namespace {
// Select changed groups directly in PostgreSQL. Version gaps and first reads use
// all canonical rows. Identifiers below are fixed by the caller. Values are PostgreSQL
// escape string literals even if the store disabled standard_conforming_strings.
std::string PgValue(const std::string& value) {
  std::string literal = "E'";
  for (char ch : value) {
    if (ch == '\\' || ch == '\'') literal += '\\';
    literal += ch;
  }
  return literal + "'";
}

class SnapshotReader {
 public:
  SnapshotReader(StoreLink& conn, const Snapshot* base, const StoreChanges& changes)
      : conn_(conn), base_(base), changes_(changes) {}

  arrow::Result<std::unique_ptr<StoreRows>> Read(const char* group, const char* table, const char* key_column,
                                                 const std::string& columns, const std::string& order = {}) const {
    const std::string suffix = order.empty() ? "" : " ORDER BY " + order;
    if (!base_) return Run(conn_, "SELECT " + columns + " FROM " + T(table) + suffix);
    auto it = changes_.groups.find(group);
    if (it == changes_.groups.end()) return std::make_unique<StoreRows>();
    std::string where;
    if (!it->second.empty()) {
      std::string keys;
      for (const auto& key : it->second) {
        if (!keys.empty()) keys += ", ";
        keys += PgValue(key);
      }
      where = " WHERE " + std::string(key_column) + " IN (" + keys + ")";
    }
    const std::string sql = "SELECT " + columns + " FROM hardcharger_rbac." + table + where + suffix;
    return Run(conn_, "SELECT * FROM postgres_query('rbac_store', " + Quote(sql) + ")");
  }

  template <typename T, typename Member, typename Key>
  std::vector<T> Retain(const char* group, Member member, Key key) const {
    std::vector<T> retained;
    if (!base_) return retained;
    const auto it = changes_.groups.find(group);
    const auto& before = (base_->*member)();
    if (it == changes_.groups.end()) return before;
    if (it->second.empty()) return retained;
    retained.reserve(before.size());
    for (const auto& record : before) {
      if (!it->second.contains(key(record))) retained.push_back(record);
    }
    return retained;
  }

  // A filtered read returns a sorted tail after the retained rows. Restore the order of
  // the original full query before exposing rows through the snapshot or its indexes.
  template <typename T, typename Key>
  void RestoreOrder(const char* group, std::vector<T>& records, Key key) const {
    if (base_ && changes_.groups.contains(group)) std::ranges::stable_sort(records, {}, key);
  }

 private:
  StoreLink& conn_;
  const Snapshot* base_;
  const StoreChanges& changes_;
};
}  // namespace

arrow::Result<std::shared_ptr<const Snapshot>> RbacStore::LoadLocked(int64_t version, const Snapshot* base,
                                                                     const StoreChanges& changes) {
  auto& conn = *link_;
  auto set_context = [&](Snapshot& snapshot) -> arrow::Status {
    snapshot.SetPendingAttachments(pending_attachments_);
    {
      std::lock_guard<std::mutex> lock(conflicts_mutex_);
      snapshot.SetConflicts(conflicts_);
    }
    // Beats and local conflicts do not advance the data version. Recheck them even
    // when every canonical row still comes from the cached snapshot.
    auto state = ReadServerState(conn);
    if (!state.ok() && !options_.read_only) return state.status();
    if (state.ok()) snapshot.SetServerState(std::move(*state));
    return arrow::Status::OK();
  };
  if (base && changes.groups.empty()) {
    auto snapshot = base->WithVersion(version);
    ARROW_RETURN_NOT_OK(set_context(*snapshot));
    return snapshot;
  }
  const SnapshotReader reader(conn, base, changes);
  const bool reuse_names = base && !changes.groups.contains("names");
  auto owners = reuse_names ? std::vector<OwnerRecord>()
                            : reader.Retain<OwnerRecord>("names", &Snapshot::owners,
                                                         [](const auto& r) { return OwnerKey(r.type, r.object); });
  ARROW_ASSIGN_OR_RAISE(
      auto o,
      reader.Read("names", "owners", "object_key",
                  "catalog_name, schema_path, object_name, object_type, owner_kind, owner_id, definition_hash"));
  for (dd::idx_t r = 0; r < RowCount(*o); ++r) {
    OwnerRecord owner;
    owner.object.catalog = GetString(*o, 0, r);
    owner.object.schema_path = FromJson(GetString(*o, 1, r));
    owner.object.object_name = GetString(*o, 2, r);
    owner.type = ObjectTypeFrom(GetString(*o, 3, r));
    owner.owner_kind = OwnerKindFrom(GetString(*o, 4, r));
    owner.owner_id = GetString(*o, 5, r);
    owner.definition_hash = GetString(*o, 6, r);
    owners.push_back(std::move(owner));
  }

  std::map<std::string, NameHolders> holders;
  if (base && !reuse_names) {
    const auto it = changes.groups.find("names");
    if (!it->second.empty()) {
      for (const auto& [key, h] : base->holders()) {
        if (!it->second.contains(key)) holders.emplace(key, h);
      }
    }
  }
  // A store opened read-only may predate these tables (2.14): none on record.
  auto h_rows = reader.Read("names", "name_holders", "object_key",
                            "object_key, catalog_name, schema_path, object_name, object_type, server");
  if (!h_rows.ok() && !options_.read_only) return h_rows.status();
  for (dd::idx_t r = 0; h_rows.ok() && r < RowCount(**h_rows); ++r) {
    const auto& h = *h_rows;
    auto& entry = holders[GetString(*h, 0, r)];
    entry.object.catalog = GetString(*h, 1, r);
    entry.object.schema_path = FromJson(GetString(*h, 2, r));
    entry.object.object_name = GetString(*h, 3, r);
    entry.type = ObjectTypeFrom(GetString(*h, 4, r));
    entry.servers.insert(GetString(*h, 5, r));
  }

  if (base && changes.groups.size() == 1 && changes.groups.contains("names")) {
    auto snapshot = base->WithVersion(version);
    snapshot->SetOwners(std::move(owners));
    snapshot->SetHolders(std::move(holders));
    ARROW_RETURN_NOT_OK(set_context(*snapshot));
    return snapshot;
  }

  auto users = reader.Retain<UserRecord>("users", &Snapshot::users, [](const auto& r) { return r.id; });
  auto password_resets =
      reader.Retain<PasswordResetRecord>("users", &Snapshot::password_resets, [](const auto& r) { return r.user_id; });
  std::set<std::string> columns;
  if (options_.read_only) {
    ARROW_ASSIGN_OR_RAISE(columns, UserColumns(conn));
    ARROW_ASSIGN_OR_RAISE(auto preview, PreviewPasswordTables(conn));
    if (!preview.empty()) {
      return arrow::Status::Invalid(
          "open this pre-release 2.14 RBAC store with a writable server to migrate its password metadata before "
          "verifying credentials");
    }
  }
  std::string projection = "user_id, name, password_hash, enabled";
  for (const auto& col : kUserColumns214) {
    projection += ", ";
    projection += !options_.read_only || columns.contains(col.name) ? col.name : "NULL";
  }
  ARROW_ASSIGN_OR_RAISE(auto u, reader.Read("users", "users", "user_id", projection, "name_key"));
  for (dd::idx_t r = 0; r < RowCount(*u); ++r) {
    UserRecord user{GetString(*u, 0, r), GetString(*u, 1, r), GetOptString(*u, 2, r), GetBool(*u, 3, r), {},
                    std::nullopt};
    const auto issuer = GetOptString(*u, 4, r);
    const auto subject = GetOptString(*u, 5, r);
    if (issuer.has_value() != subject.has_value())
      return StoreError("corrupt store", "incomplete SSO identity for user " + user.name);
    if (issuer) user.sso_identity = ProviderIdentity{*issuer, *subject};
    if (!u->GetValue(6, r).IsNull()) user.password_changed_at_ms = u->GetValue(6, r).GetValue<int64_t>();
    if (const auto reset = GetOptString(*u, 7, r)) {
      password_resets.push_back({user.id, *reset, GetString(*u, 8, r), u->GetValue(9, r).GetValue<int64_t>()});
    }
    users.push_back(std::move(user));
  }
  ARROW_ASSIGN_OR_RAISE(auto ua, reader.Read("users", "user_attributes", "user_id", "user_id, attribute, value"));
  for (dd::idx_t r = 0; r < RowCount(*ua); ++r) {
    const std::string id = GetString(*ua, 0, r);
    for (auto& user : users) {
      if (user.id == id) user.attributes[GetString(*ua, 1, r)] = GetString(*ua, 2, r);
    }
  }

  auto roles = reader.Retain<RoleRecord>("roles", &Snapshot::roles, [](const auto& r) { return r.id; });
  ARROW_ASSIGN_OR_RAISE(auto ro, reader.Read("roles", "roles", "role_id", "role_id, name, builtin", "name_key"));
  for (dd::idx_t r = 0; r < RowCount(*ro); ++r) {
    roles.push_back({GetString(*ro, 0, r), GetString(*ro, 1, r), GetBool(*ro, 2, r)});
  }

  auto memberships =
      reader.Retain<MembershipRecord>("memberships", &Snapshot::memberships, [](const auto& r) { return r.member_id; });
  ARROW_ASSIGN_OR_RAISE(auto m, reader.Read("memberships", "memberships", "member_id",
                                            "member_kind, member_id, role_id, admin_option, granted_by"));
  for (dd::idx_t r = 0; r < RowCount(*m); ++r) {
    memberships.push_back(
        {GetString(*m, 0, r) == "role" ? PrincipalKind::kRole : PrincipalKind::kUser,
         GetString(*m, 1, r), GetString(*m, 2, r), GetBool(*m, 3, r), GetString(*m, 4, r)});
  }

  auto grants =
      reader.Retain<ObjectGrantRecord>("object_grants", &Snapshot::grants, [](const auto& r) { return r.id; });
  ARROW_ASSIGN_OR_RAISE(auto g, reader.Read("object_grants", "object_grants", "grant_id",
                                            "grant_id, role_id, scope, catalog_name, schema_path, object_name, "
                                            "privilege, columns, grant_option, granted_by",
                                            "grant_id"));
  for (dd::idx_t r = 0; r < RowCount(*g); ++r) {
    auto privilege = PrivilegeFrom(GetString(*g, 6, r));
    if (!privilege) continue;  // written by a newer version; never widens access
    ObjectGrantRecord grant;
    grant.id = GetString(*g, 0, r);
    grant.role_id = GetString(*g, 1, r);
    grant.scope = ScopeFrom(GetString(*g, 2, r));
    grant.target.catalog = GetString(*g, 3, r);
    grant.target.schema_path = FromJson(GetString(*g, 4, r));
    grant.target.object_name = GetString(*g, 5, r);
    grant.privilege = *privilege;
    grant.columns = FromJson(GetString(*g, 7, r));
    grant.grant_option = GetBool(*g, 8, r);
    grant.granted_by = GetString(*g, 9, r);
    grants.push_back(std::move(grant));
  }

  auto system_privileges = reader.Retain<SystemPrivilegeRecord>("privileges", &Snapshot::system_privileges,
                                                                [](const auto& r) { return r.role_id; });
  ARROW_ASSIGN_OR_RAISE(
      auto sp, reader.Read("privileges", "system_privileges", "role_id", "role_id, privilege, admin_option, granted_by",
                           "role_id, privilege, granted_by"));
  for (dd::idx_t r = 0; r < RowCount(*sp); ++r) {
    auto privilege = SystemPrivilegeFromName(GetString(*sp, 1, r));
    if (!privilege) return StoreError("corrupt store", "unknown system privilege");
    system_privileges.push_back(
        {GetString(*sp, 0, r), *privilege, GetBool(*sp, 2, r), GetString(*sp, 3, r)});
  }
  ARROW_ASSIGN_OR_RAISE(auto stp, reader.Read("privileges", "storage_privileges", "role_id",
                                              "role_id, privilege, location, admin_option, granted_by",
                                              "role_id, privilege, location, granted_by"));
  for (dd::idx_t r = 0; r < RowCount(*stp); ++r) {
    // A privilege a later Hardcharger added: this server doesn't know it, so nobody holds it.
    auto privilege = SystemPrivilegeFromName(GetString(*stp, 1, r));
    if (!privilege) continue;
    if (IsAccountPrivilege(*privilege) || IsPolicyExemption(*privilege)) {
      // The account privileges and the policy exemptions (2.14) live here too, everywhere
      // and with no admin option, where a 2.13 server skips them: a row that says otherwise
      // gives nothing more.
      if (!GetString(*stp, 2, r).empty()) continue;
      system_privileges.push_back({GetString(*stp, 0, r), *privilege, false, GetString(*stp, 4, r)});
      continue;
    }
    if (!StorageOf(*privilege)) continue;
    system_privileges.push_back({GetString(*stp, 0, r), *privilege, GetBool(*stp, 3, r), GetString(*stp, 4, r),
                                 GetString(*stp, 2, r)});
  }

  auto row_policies =
      reader.Retain<RowPolicyRecord>("row_policies", &Snapshot::row_policies, [](const auto& r) { return r.id; });
  ARROW_ASSIGN_OR_RAISE(
      auto rp, reader.Read("row_policies", "row_policies", "policy_id",
                           "policy_id, name, catalog_name, schema_path, object_name, permissive, role_ids, predicate",
                           "policy_id"));
  for (dd::idx_t r = 0; r < RowCount(*rp); ++r) {
    RowPolicyRecord p;
    p.id = GetString(*rp, 0, r);
    p.name = GetString(*rp, 1, r);
    p.table = {GetString(*rp, 2, r), FromJson(GetString(*rp, 3, r)), GetString(*rp, 4, r)};
    p.permissive = GetBool(*rp, 5, r);
    p.role_ids = FromJson(GetString(*rp, 6, r));
    p.predicate = GetString(*rp, 7, r);
    row_policies.push_back(std::move(p));
  }
  auto masking_policies = reader.Retain<MaskingPolicyRecord>("masking_policies", &Snapshot::masking_policies,
                                                             [](const auto& r) { return r.id; });
  ARROW_ASSIGN_OR_RAISE(auto mp,
                        reader.Read("masking_policies", "masking_policies", "policy_id",
                                    "policy_id, name, parameter, parameter_type, return_type, body", "name_key"));
  for (dd::idx_t r = 0; r < RowCount(*mp); ++r) {
    masking_policies.push_back({GetString(*mp, 0, r), GetString(*mp, 1, r), GetString(*mp, 2, r),
                                GetString(*mp, 3, r), GetString(*mp, 4, r), GetString(*mp, 5, r)});
  }
  auto mask_bindings = reader.Retain<MaskBindingRecord>("mask_bindings", &Snapshot::mask_bindings,
                                                        [](const auto& r) { return ObjectKey(r.table); });
  ARROW_ASSIGN_OR_RAISE(auto mb,
                        reader.Read("mask_bindings", "mask_bindings", "table_key",
                                    "catalog_name, schema_path, object_name, column_name, policy_id, exempt_role_ids",
                                    "table_key, column_key"));
  for (dd::idx_t r = 0; r < RowCount(*mb); ++r) {
    mask_bindings.push_back(
        {{GetString(*mb, 0, r), FromJson(GetString(*mb, 1, r)), GetString(*mb, 2, r)},
         GetString(*mb, 3, r),
         GetString(*mb, 4, r),
         FromJson(GetString(*mb, 5, r))});
  }

  auto tenants = reader.Retain<TenantRecord>("tenants", &Snapshot::tenants, [](const auto& r) { return r.id; });
  ARROW_ASSIGN_OR_RAISE(auto tn,
                        reader.Read("tenants", "tenants", "tenant_id", "tenant_id, name, default_catalog", "name_key"));
  for (dd::idx_t r = 0; r < RowCount(*tn); ++r) {
    tenants.push_back({GetString(*tn, 0, r), GetString(*tn, 1, r), GetString(*tn, 2, r)});
  }
  auto principal_tenants = reader.Retain<PrincipalTenantRecord>("principal_tenants", &Snapshot::principal_tenants,
                                                                [](const auto& r) { return r.principal_id; });
  ARROW_ASSIGN_OR_RAISE(auto pt, reader.Read("principal_tenants", "principal_tenants", "principal_id",
                                             "principal_kind, principal_id, tenant_id"));
  for (dd::idx_t r = 0; r < RowCount(*pt); ++r) {
    principal_tenants.push_back(
        {GetString(*pt, 0, r) == "role" ? PrincipalKind::kRole : PrincipalKind::kUser,
         GetString(*pt, 1, r), GetString(*pt, 2, r)});
  }
  auto catalog_tenants = reader.Retain<CatalogTenantRecord>("catalog_tenants", &Snapshot::catalog_tenants,
                                                            [](const auto& r) { return FoldIdentifier(r.catalog); });
  ARROW_ASSIGN_OR_RAISE(auto ct, reader.Read("catalog_tenants", "catalog_tenants", "catalog_key",
                                             "catalog_name, tenant_id", "catalog_key"));
  for (dd::idx_t r = 0; r < RowCount(*ct); ++r) {
    catalog_tenants.push_back({GetString(*ct, 0, r), GetString(*ct, 1, r)});
  }

  auto group_mappings = reader.Retain<GroupMappingRecord>("group_mappings", &Snapshot::group_mappings,
                                                          [](const auto& r) { return r.id; });
  ARROW_ASSIGN_OR_RAISE(auto gm, reader.Read("group_mappings", "group_mappings", "mapping_id",
                                             "mapping_id, issuer, group_name, role_id", "group_name, issuer, role_id"));
  for (dd::idx_t r = 0; r < RowCount(*gm); ++r) {
    group_mappings.push_back(
        {GetString(*gm, 0, r), GetString(*gm, 1, r), GetString(*gm, 2, r), GetString(*gm, 3, r)});
  }

  auto scoped_tokens =
      reader.Retain<ScopedTokenRecord>("scoped_tokens", &Snapshot::scoped_tokens, [](const auto& r) { return r.id; });
  ARROW_ASSIGN_OR_RAISE(auto st,
                        reader.Read("scoped_tokens", "scoped_tokens", "token_id",
                                    "token_id, name, user_id, parent_id, privileges, catalogs, expires_at, created_by",
                                    "user_id, name_key"));
  for (dd::idx_t r = 0; r < RowCount(*st); ++r) {
    ScopedTokenRecord t;
    t.id = GetString(*st, 0, r);
    t.name = GetString(*st, 1, r);
    t.user_id = GetString(*st, 2, r);
    t.parent_id = GetString(*st, 3, r);
    for (const auto& p : FromJson(GetString(*st, 4, r))) {
      if (auto privilege = PrivilegeFrom(p)) t.privileges.push_back(*privilege);
    }
    t.catalogs = FromJson(GetString(*st, 5, r));
    t.expires_at = std::stoll(GetString(*st, 6, r));
    t.created_by = GetString(*st, 7, r);
    scoped_tokens.push_back(std::move(t));
  }

  // SYSTEM ADMIN grants: read only from a table that was there, in the shape this server
  // writes, when the store was opened (ProbeSystemAdmins). The administrator is the way
  // back in when it wasn't, so that never stops the server, a sign-in or another
  // access-control change: nobody holds SYSTEM ADMIN, and the log says why.
  auto system_admins = reader.Retain<SystemAdminRecord>("system_admins", &Snapshot::system_admins,
                                                        [](const auto& r) { return r.principal_id; });
  if (system_admins_readable_) {
    ARROW_ASSIGN_OR_RAISE(auto sa,
                          reader.Read("system_admins", "system_admins", "principal_id",
                                      "principal_kind, principal_id, granted_by", "principal_kind, principal_id"));
    for (dd::idx_t r = 0; r < RowCount(*sa); ++r) {
      const std::string kind = GetString(*sa, 0, r);
      const std::string id = GetString(*sa, 1, r);
      // A row that is not a user's or a role's names nobody.
      if ((kind != "user" && kind != "role") || id.empty()) continue;
      system_admins.push_back(
          {kind == "role" ? PrincipalKind::kRole : PrincipalKind::kUser, id, GetString(*sa, 2, r)});
    }
  }

  const auto by_name = [](const auto& r) { return FoldIdentifier(r.name); };
  reader.RestoreOrder("users", users, by_name);
  reader.RestoreOrder("roles", roles, by_name);
  reader.RestoreOrder("tenants", tenants, by_name);
  reader.RestoreOrder("object_grants", grants, [](const auto& r) { return r.id; });
  reader.RestoreOrder("privileges", system_privileges, [](const auto& r) {
    const bool storage_table = !r.location.empty() || !IsOriginalSystemPrivilege(r.privilege);
    return std::make_tuple(storage_table, r.role_id, SystemPrivilegeName(r.privilege), r.location, r.granted_by);
  });
  reader.RestoreOrder("row_policies", row_policies, [](const auto& r) { return r.id; });
  reader.RestoreOrder("masking_policies", masking_policies, by_name);
  reader.RestoreOrder("mask_bindings", mask_bindings,
                      [](const auto& r) { return std::make_pair(ObjectKey(r.table), FoldIdentifier(r.column)); });
  reader.RestoreOrder("catalog_tenants", catalog_tenants, [](const auto& r) { return FoldIdentifier(r.catalog); });
  reader.RestoreOrder("group_mappings", group_mappings,
                      [](const auto& r) { return std::tie(r.group, r.issuer, r.role_id); });
  reader.RestoreOrder("scoped_tokens", scoped_tokens,
                      [](const auto& r) { return std::make_pair(r.user_id, FoldIdentifier(r.name)); });
  reader.RestoreOrder("system_admins", system_admins,
                      [](const auto& r) { return std::make_pair(r.kind == PrincipalKind::kUser, r.principal_id); });

  auto snapshot = std::make_shared<Snapshot>(
      version, std::move(users), std::move(roles), std::move(memberships), std::move(grants),
      std::move(owners), std::move(system_privileges), std::move(row_policies),
      std::move(masking_policies), std::move(mask_bindings), std::move(tenants),
      std::move(principal_tenants), std::move(catalog_tenants), std::move(group_mappings),
      std::move(scoped_tokens), std::move(system_admins), std::move(password_resets));
  if (reuse_names) {
    snapshot->ReuseNames(*base);
  } else {
    snapshot->SetHolders(std::move(holders));
  }
  snapshot->SetLocalHolder(options_.holder);
  ARROW_RETURN_NOT_OK(set_context(*snapshot));
  return snapshot;
}

namespace {
int64_t WallMsNow() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// Times in the server registry are the store's (PostgreSQL's clock_timestamp()), never a
// server's own clock: two servers whose clocks disagree must still agree on who runs.
constexpr const char* kStoreNowMs = "(extract(epoch from clock_timestamp()) * 1000)::bigint";

// The rows of `sql` run in the store's PostgreSQL itself (in the current transaction).
std::string InStore(const std::string& sql) { return "SELECT * FROM postgres_query('rbac_store', " + Quote(sql) + ")"; }
std::string ExecInStore(const std::string& sql) { return "CALL postgres_execute('rbac_store', " + Quote(sql) + ")"; }

arrow::Result<int64_t> StoreNowMs(StoreLink& conn) {
  ARROW_ASSIGN_OR_RAISE(auto now, Run(conn, InStore(std::string("SELECT CAST(") + kStoreNowMs + " AS VARCHAR)")));
  if (RowCount(*now) != 1) return arrow::Status::IOError("the access-control store did not say what time it is");
  return std::stoll(GetString(*now, 0, 0));
}
}  // namespace

arrow::Result<std::shared_ptr<const ServerState>> RbacStore::ReadServerState(StoreLink& conn) {
  auto state = std::make_shared<ServerState>();
  state->shared_store = shared_by_servers();
  state->cluster_mode = options_.cluster_mode;
  state->identity_lost = identity_lost_.load();
  state->local_instance = options_.instance;
  if (shared_by_servers()) {
    // seen_ms 0: stopped; otherwise the beat's store time (seen_at), compared with the store's
    // time now (loaded_at_ms).
    ARROW_ASSIGN_OR_RAISE(
        auto hs, Run(conn, InStore(std::string("SELECT server, CAST(CASE WHEN seen_ms = 0 THEN 0 WHEN seen_at IS NULL "
                                               "THEN 1 ELSE (extract(epoch from seen_at) * 1000)::bigint END AS VARCHAR), "
                                               "coalesce(instance, ''), CAST(") +
                                   kStoreNowMs + " AS VARCHAR) FROM hardcharger_rbac.name_holder_servers")));
    for (dd::idx_t r = 0; r < RowCount(*hs); ++r) {
      state->servers[GetString(*hs, 0, r)] = ServerBeat{std::stoll(GetString(*hs, 1, r)), GetString(*hs, 2, r)};
    }
    if (RowCount(*hs) > 0) {
      state->loaded_at_ms = std::stoll(GetString(*hs, 3, 0));
    } else {
      ARROW_ASSIGN_OR_RAISE(state->loaded_at_ms, StoreNowMs(conn));
    }
  } else {
    state->loaded_at_ms = WallMsNow();
  }
  return std::shared_ptr<const ServerState>(std::move(state));
}

arrow::Status RbacStore::Mutate(
    const std::function<arrow::Status(StoreTransaction&, const Snapshot&)>& fn) {
  return Transact(
      [&](StoreTransaction& txn) -> arrow::Status {
        ARROW_ASSIGN_OR_RAISE(txn.before_, CommittedLocked(txn.version_ - 1));
        // This is the preceding committed version, read before any canonical row is written.
        // The follow-up load needs only this transaction's own change keys after commit.
        if (shared_by_servers()) cached_ = txn.before_;
        return fn(txn, *txn.before_);
      },
      nullptr);
}

arrow::Result<int64_t> RbacStore::Write(const std::function<arrow::Status(StoreTransaction&)>& fn) {
  int64_t version = 0;
  ARROW_RETURN_NOT_OK(Transact(fn, &version));
  return version;
}

arrow::Status RbacStore::Transact(const std::function<arrow::Status(StoreTransaction&)>& fn,
                                  int64_t* version) {
  if (options_.read_only) {
    return arrow::Status::Invalid(
        "Hardcharger access control: the access control store was opened read-only; nothing is written");
  }
  StoreTurn turn;
  ARROW_RETURN_NOT_OK(Lock(turn));
  auto& conn = *link_;
  arrow::Status last;
  // Replicas may prepare writes concurrently. Only one can commit from a
  // given version. The loser re-reads the store and reruns the whole body.
  // Under steady contention a few attempts are not enough, so keep trying for
  // a while, with jitter so two replicas do not retry in lockstep.
  thread_local std::minstd_rand jitter(std::random_device{}());
  constexpr int kAttempts = 40;
  for (int attempt = 0; attempt < kAttempts; ++attempt) {
    const auto began = std::chrono::steady_clock::now();
    ARROW_RETURN_NOT_OK(Redacted(Exec(conn, "BEGIN TRANSACTION")));
    int64_t base = 0;
    bool version_mismatch = false;
    auto body = [&]() -> arrow::Status {
      // Pin the snapshot before checking permissions or writing canonical
      // rows. Reload() can see this attempt's proposed version and changes.
      ARROW_ASSIGN_OR_RAISE(base, VersionLocked());
      if (base == std::numeric_limits<int64_t>::max()) return StoreError("cannot write", "data version exhausted");
      const auto bumped = base + 1;
      StoreTransaction txn(*this, conn, bumped);
      ARROW_RETURN_NOT_OK(fn(txn));
      if (shared_by_servers()) {
        ARROW_RETURN_NOT_OK(Run(conn,
                                "INSERT INTO " + T("snapshot_changes") + " (version, changed_keys) VALUES ($1, $2)",
                                {BigInt(bumped), Text(txn.changes_.Encode())})
                                .status());
        // A lagging reader can always reload. Bound journal growth without a prune per write.
        if (bumped % 64 == 0) {
          ARROW_RETURN_NOT_OK(
              Run(conn, "DELETE FROM " + T("snapshot_changes") + " WHERE version < $1", {BigInt(bumped - 128)})
                  .status());
        }
      }
      // Take the shared row last, after the mutation and its journal entry.
      // A concurrent commit invalidates the entire attempt, including any
      // decisions made from its old snapshot, even for disjoint writes.
      const auto meta = shared_by_servers() ? "hardcharger_rbac.meta" : T("meta");
      std::string update = "UPDATE " + meta + " SET value = $1 WHERE key = 'data_version' "
                                               "AND CAST(value AS BIGINT) = $2 RETURNING value";
      if (shared_by_servers()) {
        // An attached UPDATE can count matched rows even when a PostgreSQL
        // trigger suppressed the change. Ask PostgreSQL what it wrote.
        update = "SELECT * FROM postgres_query('rbac_store', " + Quote(update) +
                 ", params := row($1::VARCHAR, $2::BIGINT), use_transaction := true)";
      }
      const auto next = std::to_string(bumped);
      ARROW_ASSIGN_OR_RAISE(auto updated, Run(conn, update, {Text(next), BigInt(base)}));
      if (RowCount(*updated) != 1 || GetString(*updated, 0, 0) != next) {
        version_mismatch = true;
        return StoreError("cannot write", "the store did not advance the data version");
      }
      auto commit = Exec(conn, "COMMIT");
      if (!commit.ok() && commit.message().find("timed out after") != std::string::npos) {
        return arrow::Status::IOError(commit.message(),
                                      " while committing: the change may have been applied");
      }
      return commit;
    };
    last = Redacted(body());
    if (last.ok()) {
      if (version) *version = base + 1;
      CheckpointFile();
      return last;
    }
    // A store that did not answer is not asked to roll back: the store's thread does that
    // once the statement returns. Neither that nor an unreachable store is retried.
    if (last.message().find("timed out after") != std::string::npos) return last;
    (void)Query(conn, "ROLLBACK");
    if (IsStoreUnavailable(last)) return last;
    if (!IsRetryableConflict(last.message())) {
      // PostgreSQL checks uniqueness against concurrent commits, even those
      // outside our snapshot. A competing insert of a name or journal version
      // can therefore fail before we reach the version update. Retry only
      // when another writer actually advanced the version.
      const bool duplicate = last.message().find("duplicate key value violates unique constraint") != std::string::npos;
      if (!shared_by_servers() || !base || (!version_mismatch && !duplicate))
        return last;
      ARROW_ASSIGN_OR_RAISE(auto current, Redacted(VersionLocked()));
      if (current <= base) return last;
    }
    // An attempt that waited on another writer's row lock fails only once that writer has
    // committed: the row is free, so retry at once (a writer taking turns quickly, such as a
    // first start's chunks, would otherwise take it again during the backoff). Conflicts found
    // without waiting (DuckDB's, or two retries in step) back off with jitter.
    if (std::chrono::steady_clock::now() - began >= std::chrono::milliseconds(50)) continue;
    const int backoff_ms = std::min(10 * (attempt + 1), 200) + static_cast<int>(jitter() % 25);
    std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
  }
  return last;
}

// ---- Sign-in records ----

arrow::Status RbacStore::RegisterHolder() {
  if (options_.read_only || !shared_by_servers()) return arrow::Status::OK();
  // The other process under this holder id, as first seen: (seen_ms, instance).
  std::optional<std::pair<int64_t, std::string>> other;
  for (;;) {
    std::optional<std::pair<int64_t, std::string>> found;
    int64_t found_age_ms = 0;
    bool taken = false;
    ARROW_RETURN_NOT_OK(Write([&](StoreTransaction& txn) -> arrow::Status {
                          found.reset();
                          found_age_ms = 0;
                          taken = false;
                          // Ages by the store's clock (seen_at; a row without one counts as old).
                          ARROW_ASSIGN_OR_RAISE(
                              auto row,
                              Run(txn.conn_,
                                  InStore(std::string("SELECT CAST(seen_ms AS VARCHAR), coalesce(instance, ''), CAST(CASE "
                                                      "WHEN seen_at IS NULL THEN 0 ELSE (extract(epoch from seen_at) * "
                                                      "1000)::bigint END AS VARCHAR), CAST(") +
                                          kStoreNowMs + " AS VARCHAR) FROM hardcharger_rbac.name_holder_servers WHERE server = " +
                                          Quote(options_.holder))));
                          if (RowCount(*row) == 1) {
                            const int64_t seen_ms = std::stoll(GetString(*row, 0, 0));
                            const std::string instance = GetString(*row, 1, 0);
                            const int64_t seen_at = std::stoll(GetString(*row, 2, 0));
                            const int64_t now = std::stoll(GetString(*row, 3, 0));
                            if (seen_ms > 0 && instance != options_.instance && seen_at > now - Snapshot::kHolderLeaseMs) {
                              found = std::make_pair(seen_at, instance);
                              found_age_ms = now - seen_at;
                              return arrow::Status::OK();
                            }
                          }
                          ARROW_RETURN_NOT_OK(Run(txn.conn_, "DELETE FROM " + T("name_holder_servers") + " WHERE server = $1",
                                                  {Text(options_.holder)})
                                                  .status());
                          ARROW_RETURN_NOT_OK(Exec(txn.conn_, ExecInStore(
                                                                  "INSERT INTO hardcharger_rbac.name_holder_servers (server, "
                                                                  "seen_ms, instance, seen_at) VALUES (" +
                                                                  Quote(options_.holder) + ", " + std::string(kStoreNowMs) +
                                                                  ", " + Quote(options_.instance) + ", clock_timestamp())")));
                          taken = true;
                          return arrow::Status::OK();
                        })
                            .status());
    if (taken) return arrow::Status::OK();
    if (!found) return arrow::Status::OK();
    if (other && (found->second != other->second || found->first > other->first)) {
      return arrow::Status::Invalid(
          "Hardcharger access control: another running server uses this server's identity in the access-control "
          "store (", options_.holder,
          "): two servers may not share one. A copy of this server's database file serves elsewhere (delete its "
          "<database>.holder-id on the copy so it gets its own), or two servers have one cluster node name in one "
          "cluster");
    }
    if (!other) {
      other = found;
      Log(LogLevel::kWarning,
          "another process said it runs under this server's identity in the access-control store moments ago; "
          "waiting to tell a crashed predecessor from a second server with the same identity",
          {{"holder", options_.holder}});
    }
    const int64_t wait_ms = Snapshot::kHolderLeaseMs - found_age_ms;
    std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp<int64_t>(wait_ms, 200, Snapshot::kHolderBeatMs)));
  }
}

arrow::Result<std::shared_ptr<const ServerState>> RbacStore::BeatHolder() {
  if (options_.read_only || !shared_by_servers()) return std::shared_ptr<const ServerState>();
  StoreTurn turn;
  ARROW_RETURN_NOT_OK(Lock(turn));
  auto& conn = *link_;
  if (!identity_lost_.load()) {
    ARROW_ASSIGN_OR_RAISE(auto updated, Run(conn,
                                            "UPDATE " + T("name_holder_servers") +
                                                " SET seen_ms = $1 WHERE server = $2 AND instance = $3",
                                            {BigInt(WallMsNow()), Text(options_.holder), Text(options_.instance)}));
    // seen_at, what "still running" is read from, by the store's own clock (ReadServerState).
    ARROW_RETURN_NOT_OK(Exec(conn, ExecInStore("UPDATE hardcharger_rbac.name_holder_servers SET seen_at = "
                                               "clock_timestamp() WHERE server = " + Quote(options_.holder) +
                                               " AND instance = " + Quote(options_.instance) + " AND seen_ms > 0")));
    if (RowCount(*updated) == 1 && std::stoll(GetString(*updated, 0, 0)) == 0) {
      identity_lost_.store(true);
      Log(LogLevel::kError,
          "another process took this server's identity in the access-control store: two servers share it (a copied "
          "database file, one cluster node name twice). Until this server restarts, users' records don't apply to "
          "objects in its own catalogs and users create none there",
          {{"holder", options_.holder}});
    }
  }
  return ReadServerState(conn);
}

arrow::Result<std::shared_ptr<const ServerState>> RbacStore::ReadServers() {
  if (!shared_by_servers()) return std::shared_ptr<const ServerState>();
  StoreTurn turn;
  ARROW_RETURN_NOT_OK(Lock(turn));
  return ReadServerState(*link_);
}

arrow::Status RbacStore::StopHolder() {
  if (options_.read_only || !shared_by_servers() || identity_lost_.load()) return arrow::Status::OK();
  return Write([&](StoreTransaction& txn) -> arrow::Status {
           return Run(txn.conn_,
                      "UPDATE " + T("name_holder_servers") + " SET seen_ms = 0 WHERE server = $1 AND instance = $2",
                      {Text(options_.holder), Text(options_.instance)})
               .status();
         })
      .status();
}

arrow::Status RbacStore::AppendLoginEvents(const std::vector<LoginEventRecord>& events) {
  if (events.empty()) return arrow::Status::OK();
  if (options_.read_only && !options_.record_sign_ins) {
    return arrow::Status::Invalid(
        "Hardcharger access control: the access control store was opened read-only; nothing is written");
  }
  StoreTurn turn;
  ARROW_RETURN_NOT_OK(Lock(turn));
  auto& conn = *link_;
  ARROW_RETURN_NOT_OK(EnableSignInWrites());
  ARROW_RETURN_NOT_OK(Redacted(Exec(conn, "BEGIN TRANSACTION")));
  auto body = [&]() -> arrow::Status {
    for (const auto& e : events) {
      ARROW_RETURN_NOT_OK(
          Run(conn,
              "INSERT INTO " + T("login_events") +
                  " (event_id, at_ms, kind, user_key, user_name, address, origin) VALUES ($1, $2, $3, $4, $5, $6, $7)",
              {Text(e.id), BigInt(e.at_ms), Text(e.kind), Text(e.user_key), Text(e.user_name), Text(e.address),
               Text(e.origin)})
              .status());
    }
    return Exec(conn, "COMMIT");
  };
  auto status = Redacted(body());
  if (!status.ok()) {
    if (status.message().find("timed out after") == std::string::npos) (void)Query(conn, "ROLLBACK");
    return status;
  }
  CheckpointFile();
  return status;
}

arrow::Status RbacStore::EnableSignInWrites() {
  if (!options_.read_only || sign_ins_writable_) return arrow::Status::OK();
  // A read-only opening that records sign-ins attaches for writing only now, when it has
  // one to write: until then the store is as untouched as any read-only opening leaves it.
  auto& conn = *link_;
  ARROW_RETURN_NOT_OK(Redacted(Exec(conn, "DETACH rbac_store")));
  ARROW_RETURN_NOT_OK(Redacted(Exec(conn, connect_uri_.empty()
                                              ? "ATTACH " + Quote(file_path_) + " AS rbac_store"
                                              : "ATTACH " + Quote(connect_uri_) + " AS rbac_store (TYPE postgres)")));
  sign_ins_writable_ = true;
  return arrow::Status::OK();
}

arrow::Result<bool> RbacStore::TakeLoginLock(const std::string& key, const std::string& holder, int64_t now_ms,
                                             int64_t stale_before_ms) {
  if (options_.read_only && !options_.record_sign_ins) {
    return arrow::Status::Invalid(
        "Hardcharger access control: the access control store was opened read-only; nothing is written");
  }
  // A DuckDB file this opening holds for writing admits no other check until it closes:
  // the file is the lock, and nothing is written for it.
  if (exclusive_file_) return true;
  StoreTurn turn;
  ARROW_RETURN_NOT_OK(Lock(turn));
  auto& conn = *link_;
  ARROW_RETURN_NOT_OK(EnableSignInWrites());
  ARROW_RETURN_NOT_OK(Redacted(Exec(conn, "BEGIN TRANSACTION")));
  auto body = [&]() -> arrow::Status {
    ARROW_RETURN_NOT_OK(Run(conn, "DELETE FROM " + T("login_events") + " WHERE event_id = $1 AND kind = 'lock' AND at_ms < $2",
                            {Text(key), BigInt(stale_before_ms)})
                            .status());
    ARROW_RETURN_NOT_OK(Run(conn, "INSERT INTO " + T("login_events") +
        " (event_id, at_ms, kind, user_key, user_name, address, origin) VALUES ($1, $2, 'lock', '', '', '', $3)",
                            {Text(key), BigInt(now_ms), Text(holder)})
                            .status());
    return Exec(conn, "COMMIT");
  };
  auto status = Redacted(body());
  if (status.ok()) {
    CheckpointFile();
    return true;
  }
  if (options_.read_only && IsMissingTable(status)) {
    // A store a server older than 2.14 made keeps no sign-in records: none to take turns on.
    (void)Query(conn, "ROLLBACK");
    return true;
  }
  if (status.message().find("timed out after") == std::string::npos) (void)Query(conn, "ROLLBACK");
  // Another holder has it: its row's key (PostgreSQL's unique violation, DuckDB's duplicate
  // key or a write-write conflict with a holder taking it at the same moment).
  const std::string& message = status.message();
  if (message.find("uplicate key") != std::string::npos || message.find("unique constraint") != std::string::npos ||
      message.find("PRIMARY KEY") != std::string::npos || IsRetryableConflict(message)) {
    return false;
  }
  return status;
}

arrow::Status RbacStore::ReleaseLoginLock(const std::string& key, const std::string& holder) {
  if (exclusive_file_) return arrow::Status::OK();
  auto released = ReleaseLoginLockRow(key, holder);
  if (!released.ok() && options_.read_only && IsMissingTable(released)) return arrow::Status::OK();
  return released;
}

arrow::Status RbacStore::ReleaseLoginLockRow(const std::string& key, const std::string& holder) {
  StoreTurn turn;
  ARROW_RETURN_NOT_OK(Lock(turn));
  ARROW_RETURN_NOT_OK(EnableSignInWrites());
  ARROW_RETURN_NOT_OK(Redacted(Run(*link_,
                                   "DELETE FROM " + T("login_events") +
                                       " WHERE event_id = $1 AND kind = 'lock' AND origin = $2",
                                   {Text(key), Text(holder)})
                                   .status()));
  CheckpointFile();
  return arrow::Status::OK();
}

arrow::Result<std::vector<LoginEventRecord>> RbacStore::LoginEventsSince(int64_t since_ms) {
  StoreTurn turn;
  ARROW_RETURN_NOT_OK(Lock(turn));
  auto rows = Run(*link_,
                  "SELECT event_id, at_ms, kind, user_key, user_name, address, origin FROM " + T("login_events") +
                      " WHERE at_ms >= $1 ORDER BY at_ms, event_id",
                  {BigInt(since_ms)});
  std::vector<LoginEventRecord> out;
  if (!rows.ok()) {
    // A store a 2.14 server never opened (only a read-only opening sees one): no records.
    if (options_.read_only && IsMissingTable(rows.status())) return out;
    return Redacted(rows.status());
  }
  for (dd::idx_t r = 0; r < RowCount(**rows); ++r) {
    out.push_back({GetString(**rows, 0, r), (*rows)->GetValue(1, r).GetValue<int64_t>(), GetString(**rows, 2, r),
                   GetString(**rows, 3, r), GetString(**rows, 4, r), GetString(**rows, 5, r),
                   GetString(**rows, 6, r)});
  }
  return out;
}

arrow::Status RbacStore::PruneLoginEvents(int64_t failures_before_ms, int64_t successes_before_ms) {
  if (options_.read_only) return arrow::Status::OK();
  StoreTurn turn;
  ARROW_RETURN_NOT_OK(Lock(turn));
  auto& conn = *link_;
  ARROW_RETURN_NOT_OK(Redacted(Run(conn,
                                   "DELETE FROM " + T("login_events") +
                                       " WHERE (kind <> 'success' AND at_ms < $1) OR (kind = 'success' AND at_ms < $2)",
                                   {BigInt(failures_before_ms), BigInt(successes_before_ms)})
                                   .status()));
  // One success record per (user, address) is all the guard needs: the latest.
  ARROW_RETURN_NOT_OK(Redacted(Run(conn,
                                   "DELETE FROM " + T("login_events") + " WHERE kind = 'success' AND event_id IN "
                                   "(SELECT a.event_id FROM " + T("login_events") + " a JOIN " + T("login_events") +
                                       " b ON a.user_key = b.user_key AND a.address = b.address "
                                       "AND b.kind = 'success' AND (b.at_ms > a.at_ms OR (b.at_ms = a.at_ms AND "
                                       "b.event_id > a.event_id)) WHERE a.kind = 'success')")
                                   .status()));
  CheckpointFile();
  return arrow::Status::OK();
}

// ---------------------------------------------------------------------------

std::string StoreTransaction::NewId() {
  unsigned char bytes[16];
  if (RAND_bytes(bytes, sizeof(bytes)) != 1) {
    // Fall back to a time-seeded id; uniqueness is still enforced by the store.
    auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    for (size_t i = 0; i < sizeof(bytes); ++i)
      bytes[i] = static_cast<unsigned char>(now >> (i % 8));
  }
  bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0f) | 0x40);
  bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3f) | 0x80);
  static const char* kHex = "0123456789abcdef";
  std::string id;
  for (size_t i = 0; i < sizeof(bytes); ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) id += '-';
    id += kHex[bytes[i] >> 4];
    id += kHex[bytes[i] & 0x0f];
  }
  return id;
}

arrow::Status StoreTransaction::InsertUser(const UserRecord& user) {
  changes_.Key("users", user.id);
  changes_.Key("system_admins", user.id);
  return Run(conn_,
             "INSERT INTO " + T("users") +
                 " (user_id, name, name_key, password_hash, enabled) VALUES ($1, $2, $3, $4, $5)",
             {Text(user.id), Text(user.name), Text(FoldIdentifier(user.name)), OptText(user.password_hash),
              Bool(user.enabled)})
      .status();
}

arrow::Status StoreTransaction::LinkIdentity(const std::string& user_id, const ProviderIdentity& identity) {
  changes_.Key("users", user_id);
  if (identity.issuer.empty() || identity.subject.empty())
    return arrow::Status::Invalid("SSO requires both issuer and subject");
  return Run(conn_, "UPDATE " + T("users") + " SET idp_issuer = $2, idp_subject = $3 WHERE user_id = $1",
             {Text(user_id), Text(identity.issuer), Text(identity.subject)})
      .status();
}

arrow::Status StoreTransaction::UnlinkIdentity(const std::string& user_id) {
  changes_.Key("users", user_id);
  return Run(conn_, "UPDATE " + T("users") + " SET idp_issuer = NULL, idp_subject = NULL WHERE user_id = $1",
             {Text(user_id)})
      .status();
}

arrow::Status StoreTransaction::UpdateUser(const UserRecord& user) {
  changes_.Key("users", user.id);
  return Run(conn_,
             "UPDATE " + T("users") + " SET password_hash = $2, enabled = $3 WHERE user_id = $1",
             {Text(user.id), OptText(user.password_hash), Bool(user.enabled)})
      .status();
}

arrow::Status StoreTransaction::SetUserAttribute(const std::string& user_id,
                                                 const std::string& attribute,
                                                 const std::optional<std::string>& value) {
  changes_.Key("users", user_id);
  ARROW_RETURN_NOT_OK(
      Run(conn_, "DELETE FROM " + T("user_attributes") + " WHERE user_id = $1 AND attribute = $2",
          {Text(user_id), Text(attribute)})
          .status());
  if (!value) return arrow::Status::OK();
  return Run(conn_, "INSERT INTO " + T("user_attributes") + " (user_id, attribute, value) VALUES ($1, $2, $3)",
             {Text(user_id), Text(attribute), Text(*value)})
      .status();
}

arrow::Status StoreTransaction::SetPasswordChangedAt(const std::string& user_id, std::optional<int64_t> at_ms) {
  changes_.Key("users", user_id);
  return Run(conn_, "UPDATE " + T("users") + " SET password_changed_at_ms = $2 WHERE user_id = $1",
             {Text(user_id), at_ms ? BigInt(*at_ms) : dd::Value(dd::LogicalType::BIGINT)})
      .status();
}

arrow::Status StoreTransaction::UpsertTenant(const TenantRecord& t) {
  changes_.Key("tenants", t.id);
  ARROW_RETURN_NOT_OK(
      Run(conn_, "DELETE FROM " + T("tenants") + " WHERE tenant_id = $1", {Text(t.id)}).status());
  return Run(conn_,
             "INSERT INTO " + T("tenants") + " (tenant_id, name, name_key, default_catalog) VALUES ($1, $2, $3, $4)",
             {Text(t.id), Text(t.name), Text(FoldIdentifier(t.name)), Text(t.default_catalog)})
      .status();
}

arrow::Status StoreTransaction::DeleteTenant(const std::string& tenant_id) {
  changes_.Key("tenants", tenant_id);
  changes_.All("principal_tenants");
  changes_.All("catalog_tenants");
  changes_.All("privileges");
  changes_.All("system_admins");
  ARROW_RETURN_NOT_OK(
      Run(conn_, "DELETE FROM " + T("catalog_tenants") + " WHERE tenant_id = $1", {Text(tenant_id)})
          .status());
  ARROW_RETURN_NOT_OK(Run(conn_, "DELETE FROM " + T("principal_tenants") + " WHERE tenant_id = $1",
                          {Text(tenant_id)})
                          .status());
  return Run(conn_, "DELETE FROM " + T("tenants") + " WHERE tenant_id = $1", {Text(tenant_id)})
      .status();
}

arrow::Status StoreTransaction::SetPrincipalTenant(PrincipalKind kind, const std::string& id,
                                                   const std::string& tenant_id) {
  changes_.Key("principal_tenants", id);
  changes_.All("privileges");
  changes_.All("system_admins");
  const std::string kind_name = kind == PrincipalKind::kRole ? "role" : "user";
  ARROW_RETURN_NOT_OK(Run(conn_,
                          "DELETE FROM " + T("principal_tenants") +
                              " WHERE principal_kind = $1 AND principal_id = $2",
                          {Text(kind_name), Text(id)})
                          .status());
  if (tenant_id.empty()) return arrow::Status::OK();
  return Run(conn_,
             "INSERT INTO " + T("principal_tenants") + " (principal_kind, principal_id, tenant_id) VALUES ($1, $2, $3)",
             {Text(kind_name), Text(id), Text(tenant_id)})
      .status();
}

arrow::Status StoreTransaction::SetCatalogTenant(const std::string& catalog,
                                                 const std::string& tenant_id) {
  changes_.Key("catalog_tenants", FoldIdentifier(catalog));
  ARROW_RETURN_NOT_OK(Run(conn_, "DELETE FROM " + T("catalog_tenants") + " WHERE catalog_key = $1",
                          {Text(FoldIdentifier(catalog))})
                          .status());
  if (tenant_id.empty()) return arrow::Status::OK();
  return Run(conn_,
             "INSERT INTO " + T("catalog_tenants") + " (catalog_key, catalog_name, tenant_id) VALUES ($1, $2, $3)",
             {Text(FoldIdentifier(catalog)), Text(catalog), Text(tenant_id)})
      .status();
}

arrow::Status StoreTransaction::InsertScopedToken(const ScopedTokenRecord& t) {
  changes_.Key("scoped_tokens", t.id);
  std::vector<std::string> privileges;
  for (auto p : t.privileges) privileges.push_back(PrivilegeName(p));
  return Run(conn_,
             "INSERT INTO " + T("scoped_tokens") +
                 " (token_id, name, name_key, user_id, parent_id, privileges, catalogs, expires_at, created_by) VALUES "
                 "($1, $2, $3, $4, $5, $6, $7, $8, $9)",
             {Text(t.id), Text(t.name), Text(FoldIdentifier(t.name)), Text(t.user_id), Text(t.parent_id),
              Text(ToJson(privileges)), Text(ToJson(t.catalogs)), Text(std::to_string(t.expires_at)),
              Text(t.created_by)})
      .status();
}

arrow::Status StoreTransaction::DeleteScopedToken(const std::string& token_id) {
  changes_.Key("scoped_tokens", token_id);
  return Run(conn_, "DELETE FROM " + T("scoped_tokens") + " WHERE token_id = $1", {Text(token_id)})
      .status();
}

arrow::Status StoreTransaction::InsertGroupMapping(const GroupMappingRecord& m) {
  changes_.Key("group_mappings", m.id);
  return Run(conn_,
             "INSERT INTO " + T("group_mappings") +
                 " (mapping_id, issuer, group_name, role_id) VALUES ($1, $2, $3, $4)",
             {Text(m.id), Text(m.issuer), Text(m.group), Text(m.role_id)})
      .status();
}

arrow::Status StoreTransaction::DeleteGroupMapping(const std::string& mapping_id) {
  changes_.Key("group_mappings", mapping_id);
  return Run(conn_, "DELETE FROM " + T("group_mappings") + " WHERE mapping_id = $1",
             {Text(mapping_id)})
      .status();
}

arrow::Status StoreTransaction::UpsertRowPolicy(const RowPolicyRecord& p) {
  ARROW_RETURN_NOT_OK(DeleteRowPolicy(p.id));
  return Run(conn_,
             "INSERT INTO " + T("row_policies") +
                 " (policy_id, name, table_key, catalog_name, schema_path, object_name, permissive, role_ids, "
                 "predicate) VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9)",
             {Text(p.id), Text(p.name), Text(ObjectKey(p.table)), Text(p.table.catalog),
              Text(ToJson(p.table.schema_path)), Text(p.table.object_name), Bool(p.permissive),
              Text(ToJson(p.role_ids)), Text(p.predicate)})
      .status();
}

arrow::Status StoreTransaction::DeleteRowPolicy(const std::string& policy_id) {
  changes_.Key("row_policies", policy_id);
  return Run(conn_, "DELETE FROM " + T("row_policies") + " WHERE policy_id = $1", {Text(policy_id)})
      .status();
}

arrow::Status StoreTransaction::UpsertMaskingPolicy(const MaskingPolicyRecord& m) {
  changes_.Key("masking_policies", m.id);
  ARROW_RETURN_NOT_OK(
      Run(conn_, "DELETE FROM " + T("masking_policies") + " WHERE policy_id = $1", {Text(m.id)})
          .status());
  return Run(conn_,
             "INSERT INTO " + T("masking_policies") +
                 " (policy_id, name, name_key, parameter, parameter_type, return_type, body) VALUES ($1, $2, $3, $4, "
                 "$5, $6, $7)",
             {Text(m.id), Text(m.name), Text(FoldIdentifier(m.name)), Text(m.parameter), Text(m.parameter_type),
              Text(m.return_type), Text(m.body)})
      .status();
}

arrow::Status StoreTransaction::DeleteMaskingPolicy(const std::string& policy_id) {
  changes_.Key("masking_policies", policy_id);
  changes_.All("mask_bindings");
  ARROW_RETURN_NOT_OK(
      Run(conn_, "DELETE FROM " + T("mask_bindings") + " WHERE policy_id = $1", {Text(policy_id)})
          .status());
  return Run(conn_, "DELETE FROM " + T("masking_policies") + " WHERE policy_id = $1",
             {Text(policy_id)})
      .status();
}

arrow::Status StoreTransaction::SetMaskBinding(const MaskBindingRecord& b, bool remove) {
  changes_.Key("mask_bindings", ObjectKey(b.table));
  ARROW_RETURN_NOT_OK(
      Run(conn_, "DELETE FROM " + T("mask_bindings") + " WHERE table_key = $1 AND column_key = $2",
          {Text(ObjectKey(b.table)), Text(FoldIdentifier(b.column))})
          .status());
  if (remove) return arrow::Status::OK();
  return Run(conn_,
             "INSERT INTO " + T("mask_bindings") +
                 " (table_key, column_key, catalog_name, schema_path, object_name, column_name, policy_id, "
                 "exempt_role_ids) VALUES ($1, $2, $3, $4, $5, $6, $7, $8)",
             {Text(ObjectKey(b.table)), Text(FoldIdentifier(b.column)), Text(b.table.catalog),
              Text(ToJson(b.table.schema_path)), Text(b.table.object_name), Text(b.column), Text(b.policy_id),
              Text(ToJson(b.exempt_role_ids))})
      .status();
}

arrow::Status StoreTransaction::DeleteUser(const std::string& user_id) {
  changes_.Key("users", user_id);
  changes_.Key("memberships", user_id);
  changes_.All("scoped_tokens");
  ARROW_RETURN_NOT_OK(
      Run(conn_,
          "DELETE FROM " + T("memberships") + " WHERE member_kind = 'user' AND member_id = $1",
          {Text(user_id)})
          .status());
  ARROW_RETURN_NOT_OK(
      Run(conn_, "DELETE FROM " + T("user_attributes") + " WHERE user_id = $1", {Text(user_id)}).status());
  ARROW_RETURN_NOT_OK(SetPrincipalTenant(PrincipalKind::kUser, user_id, ""));
  ARROW_RETURN_NOT_OK(
      Run(conn_, "DELETE FROM " + T("scoped_tokens") + " WHERE user_id = $1", {Text(user_id)})
          .status());
  ARROW_RETURN_NOT_OK(DeleteSystemAdmin(PrincipalKind::kUser, user_id));
  return Run(conn_, "DELETE FROM " + T("users") + " WHERE user_id = $1", {Text(user_id)}).status();
}

arrow::Status StoreTransaction::InsertRole(const RoleRecord& role) {
  changes_.Key("roles", role.id);
  changes_.Key("privileges", role.id);
  changes_.Key("system_admins", role.id);
  return Run(conn_, "INSERT INTO " + T("roles") + " (role_id, name, name_key, builtin) VALUES ($1, $2, $3, $4)",
             {Text(role.id), Text(role.name), Text(FoldIdentifier(role.name)), Bool(role.builtin)})
      .status();
}

arrow::Status StoreTransaction::DeleteRole(const std::string& role_id) {
  changes_.Key("roles", role_id);
  changes_.All("memberships");
  changes_.All("object_grants");
  changes_.Key("privileges", role_id);
  changes_.All("group_mappings");
  ARROW_RETURN_NOT_OK(Run(conn_,
                          "DELETE FROM " + T("memberships") +
                              " WHERE role_id = $1 OR (member_kind = 'role' AND member_id = $1)",
                          {Text(role_id)})
                          .status());
  ARROW_RETURN_NOT_OK(
      Run(conn_, "DELETE FROM " + T("object_grants") + " WHERE role_id = $1", {Text(role_id)})
          .status());
  ARROW_RETURN_NOT_OK(
      Run(conn_, "DELETE FROM " + T("system_privileges") + " WHERE role_id = $1", {Text(role_id)})
          .status());
  ARROW_RETURN_NOT_OK(
      Run(conn_, "DELETE FROM " + T("storage_privileges") + " WHERE role_id = $1", {Text(role_id)})
          .status());
  ARROW_RETURN_NOT_OK(SetPrincipalTenant(PrincipalKind::kRole, role_id, ""));
  ARROW_RETURN_NOT_OK(
      Run(conn_, "DELETE FROM " + T("group_mappings") + " WHERE role_id = $1", {Text(role_id)})
          .status());
  ARROW_RETURN_NOT_OK(DeleteSystemAdmin(PrincipalKind::kRole, role_id));
  return Run(conn_, "DELETE FROM " + T("roles") + " WHERE role_id = $1", {Text(role_id)}).status();
}

arrow::Status StoreTransaction::InsertMembership(const MembershipRecord& m) {
  changes_.Key("memberships", m.member_id);
  return Run(conn_,
             "INSERT INTO " + T("memberships") +
                 " (member_kind, member_id, role_id, admin_option, granted_by) VALUES ($1, $2, $3, $4, $5)",
             {Text(m.member_kind == PrincipalKind::kRole ? "role" : "user"), Text(m.member_id), Text(m.role_id),
              Bool(m.admin_option), Text(m.granted_by)})
      .status();
}

arrow::Status StoreTransaction::DeleteMembership(PrincipalKind member_kind,
                                                 const std::string& member_id,
                                                 const std::string& role_id) {
  changes_.Key("memberships", member_id);
  return Run(conn_,
             "DELETE FROM " + T("memberships") +
                 " WHERE member_kind = $1 AND member_id = $2 AND role_id = $3",
             {Text(member_kind == PrincipalKind::kRole ? "role" : "user"), Text(member_id),
              Text(role_id)})
      .status();
}

arrow::Status StoreTransaction::InsertGrant(const ObjectGrantRecord& g) {
  changes_.Key("object_grants", g.id);
  return Run(conn_,
             "INSERT INTO " + T("object_grants") +
                 " (grant_id, role_id, scope, catalog_name, schema_path, object_name, privilege, columns, "
                 "grant_option, granted_by) VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10)",
             {Text(g.id), Text(g.role_id), Text(ScopeName(g.scope)), Text(g.target.catalog),
              Text(ToJson(g.target.schema_path)), Text(g.target.object_name), Text(PrivilegeName(g.privilege)),
              Text(ToJson(g.columns)), Bool(g.grant_option), Text(g.granted_by)})
      .status();
}

arrow::Status StoreTransaction::UpdateGrant(const ObjectGrantRecord& g) {
  changes_.Key("object_grants", g.id);
  return Run(conn_,
             "UPDATE " + T("object_grants") +
                 " SET columns = $2, grant_option = $3, granted_by = $4 WHERE grant_id = "
                 "$1",
             {Text(g.id), Text(ToJson(g.columns)), Bool(g.grant_option), Text(g.granted_by)})
      .status();
}

arrow::Status StoreTransaction::DeleteGrant(const std::string& grant_id) {
  changes_.Key("object_grants", grant_id);
  return Run(conn_, "DELETE FROM " + T("object_grants") + " WHERE grant_id = $1", {Text(grant_id)})
      .status();
}

arrow::Status StoreTransaction::AddHolder(const ObjectPath& object, ObjectType type, const std::string& server) {
  changes_.Key("names", OwnerKey(type, object));
  const std::string key = OwnerKey(type, object);
  ARROW_RETURN_NOT_OK(
      Run(conn_, "DELETE FROM " + T("name_holders") + " WHERE object_key = $1 AND server = $2", {Text(key), Text(server)})
          .status());
  return Run(conn_,
             "INSERT INTO " + T("name_holders") +
                 " (object_key, catalog_name, schema_path, object_name, object_type, server) VALUES ($1, $2, $3, $4, $5, $6)",
             {Text(key), Text(object.catalog), Text(ToJson(object.schema_path)), Text(object.object_name),
              Text(ObjectTypeName(type)), Text(server)})
      .status();
}

namespace {
// Rows per multi-row statement: a few hundred parameters each.
constexpr std::size_t kRowsPerStatement = 64;

}  // namespace

// Rows inserted in one statement, a list of values per column. PostgreSQL
// receives one write per chunk instead of dozens of separate statements.
static arrow::Status InsertColumns(StoreLink& conn, const std::string& table, const std::vector<std::string>& names,
                            std::vector<dd::vector<dd::Value>> columns) {
  // unnest() zips the lists row by row only while they are equally long (a shorter one would
  // fill with NULLs): every column has a value per row, or nothing is written.
  if (columns.size() != names.size()) {
    return arrow::Status::Invalid("access-control store: ", columns.size(), " columns of values for ", names.size(),
                                  " names into ", table);
  }
  for (const auto& column : columns) {
    if (column.size() != columns.front().size()) {
      return arrow::Status::Invalid("access-control store: columns of ", columns.front().size(), " and ",
                                    column.size(), " values into ", table);
    }
  }
  if (columns.empty() || columns.front().empty()) return arrow::Status::OK();
  std::string list, select;
  dd::vector<dd::Value> params;
  for (std::size_t c = 0; c < names.size(); ++c) {
    list += (c ? ", " : "") + names[c];
    select += (c ? ", unnest($" : "unnest($") + std::to_string(c + 1) + "::VARCHAR[])";
    params.push_back(dd::Value::LIST(dd::LogicalType::VARCHAR, std::move(columns[c])));
  }
  return Run(conn, "INSERT INTO " + table + " (" + list + ") SELECT " + select, std::move(params)).status();
}

arrow::Status StoreTransaction::AdoptNames(const std::vector<std::pair<ObjectPath, ObjectType>>& owned,
                                           const std::vector<std::pair<ObjectPath, ObjectType>>& held,
                                           const std::string& server) {
  if (owned.empty() && held.empty()) return arrow::Status::OK();
  if (store_.shared_by_servers()) {
    // One remote command inside the current transaction. For the usual
    // first start the holder rows are exactly the newly inserted owner rows.
    const auto same = [](const auto& a, const auto& b) {
      return a.second == b.second && a.first.catalog == b.first.catalog && a.first.schema_path == b.first.schema_path &&
             a.first.object_name == b.first.object_name;
    };
    const bool hold_inserted = std::ranges::equal(owned, held, same);
    auto encode = [&](const auto& names) {
      boost::json::array rows;
      rows.reserve(names.size());
      for (const auto& [object, type] : names) {
        const std::string key = OwnerKey(type, object);
        changes_.Key("names", key);
        rows.emplace_back(boost::json::array{key, object.catalog, ToJson(object.schema_path),
                                             object.object_name, ObjectTypeName(type)});
      }
      return Text(boost::json::serialize(rows));
    };
    const std::string columns = "object_key, catalog_name, schema_path, object_name, object_type";
    const std::string fields = "row_data->>0, row_data->>1, row_data->>2, row_data->>3, row_data->>4";
    std::string sql = "WITH adopted AS (INSERT INTO hardcharger_rbac.owners (" + columns +
                      ", owner_kind, owner_id, definition_hash) SELECT " + fields +
                      ", 'system', '', '' FROM jsonb_array_elements($1::text::jsonb) AS rows(row_data) RETURNING " +
                      columns + ") INSERT INTO hardcharger_rbac.name_holders (" + columns + ", server) SELECT ";
    dd::vector<dd::Value> params{encode(owned), Text(server)};
    std::string bindings = "row($1::VARCHAR, $2::VARCHAR";
    if (hold_inserted) {
      sql += columns + ", $2::text FROM adopted";
    } else {
      // Already owned names can need a holder without changing their owner.
      sql += fields + ", $2::text FROM jsonb_array_elements($3::text::jsonb) AS rows(row_data) "
                      "CROSS JOIN (SELECT count(*) FROM adopted) AS owners_written";
      params.push_back(encode(held));
      bindings += ", $3::VARCHAR";
    }
    return Run(conn_, "CALL postgres_execute('rbac_store', " + Quote(sql) + ", params := " + bindings +
                          "), use_transaction := true)", std::move(params)).status();
  }
  {
    std::vector<dd::vector<dd::Value>> columns(8);
    for (const auto& [object, type] : owned) {
      changes_.Key("names", OwnerKey(type, object));
      std::size_t c = 0;
      for (auto v : {Text(OwnerKey(type, object)), Text(object.catalog), Text(ToJson(object.schema_path)),
                     Text(object.object_name), Text(ObjectTypeName(type)), Text(OwnerKindName(OwnerKind::kSystem)),
                     Text(""), Text("")}) {
        columns[c++].push_back(std::move(v));
      }
    }
    ARROW_RETURN_NOT_OK(InsertColumns(conn_, T("owners"),
                                      {"object_key", "catalog_name", "schema_path", "object_name", "object_type",
                                       "owner_kind", "owner_id", "definition_hash"},
                                      std::move(columns)));
  }
  std::vector<dd::vector<dd::Value>> columns(6);
  for (const auto& [object, type] : held) {
    changes_.Key("names", OwnerKey(type, object));
    std::size_t c = 0;
    for (auto v : {Text(OwnerKey(type, object)), Text(object.catalog), Text(ToJson(object.schema_path)),
                   Text(object.object_name), Text(ObjectTypeName(type)), Text(server)}) {
      columns[c++].push_back(std::move(v));
    }
  }
  return InsertColumns(conn_, T("name_holders"),
                       {"object_key", "catalog_name", "schema_path", "object_name", "object_type", "server"},
                       std::move(columns));
}

arrow::Status StoreTransaction::ReleaseHolders(const std::vector<std::pair<ObjectPath, ObjectType>>& released,
                                               const std::string& server) {
  for (std::size_t from = 0; from < released.size(); from += kRowsPerStatement) {
    const std::size_t rows = std::min(kRowsPerStatement, released.size() - from);
    dd::vector<dd::Value> params{Text(server)};
    std::string keys;
    for (std::size_t i = from; i < from + rows; ++i) {
      changes_.Key("names", OwnerKey(released[i].second, released[i].first));
      keys += (i == from ? "$" : ", $") + std::to_string(params.size() + 1);
      params.push_back(Text(OwnerKey(released[i].second, released[i].first)));
    }
    ARROW_RETURN_NOT_OK(Run(conn_,
                            "DELETE FROM " + T("name_holders") + " WHERE server = $1 AND object_key IN (" + keys + ")",
                            std::move(params))
                            .status());
  }
  return arrow::Status::OK();
}

arrow::Result<std::map<std::string, StoreTransaction::NameState>> StoreTransaction::ReadNameState(
    const std::vector<std::string>& keys) {
  std::map<std::string, NameState> out;
  if (keys.empty()) return out;
  // Filter in the store holding the names. A local join to unnest over an attached
  // PostgreSQL table transfers every existing owner and holder for each startup chunk.
  const bool postgres = store_.shared_by_servers();
  std::string wanted;
  dd::Value param;
  if (postgres) {
    // postgres_query binds scalar parameters. Encode the list as one text value.
    wanted = "SELECT json_array_elements_text($1::json)";
    param = Text(ToJson(keys));
  } else {
    wanted = "SELECT unnest($1::VARCHAR[])";
    dd::vector<dd::Value> list;
    for (const auto& key : keys) list.push_back(Text(key));
    param = dd::Value::LIST(dd::LogicalType::VARCHAR, std::move(list));
  }
  // An IN subquery can become a hash semi-join with a full scan of each
  // growing table per startup chunk, especially before PostgreSQL analyzes
  // the new rows. An array lets it probe both object_key indexes directly.
  const std::string matches = postgres ? " WHERE object_key = ANY(ARRAY(SELECT object_key FROM wanted))"
                                       : " WHERE object_key IN (SELECT object_key FROM wanted)";
  const std::string schema = postgres ? "hardcharger_rbac" : kSchema;
  std::string sql = "WITH wanted(object_key) AS (" + wanted + ") SELECT object_key, true AS owned, owner_kind FROM " +
                    schema + ".owners" + matches + " UNION ALL SELECT object_key, false, server FROM " +
                    schema + ".name_holders" + matches;
  if (postgres) {
    sql = "SELECT * FROM postgres_query('rbac_store', " + Quote(sql) +
          ", params := row($1::VARCHAR), use_transaction := true)";
  }
  ARROW_ASSIGN_OR_RAISE(auto rows, Run(conn_, sql, {std::move(param)}));
  for (dd::idx_t r = 0; r < RowCount(*rows); ++r) {
    auto& state = out[GetString(*rows, 0, r)];
    const std::string value = GetString(*rows, 2, r);
    if (GetBool(*rows, 1, r)) {
      state.owned = true;
      state.owner_kind = value == "user" ? OwnerKind::kUser : value == "role" ? OwnerKind::kRole : OwnerKind::kSystem;
    } else {
      state.holders.insert(value);
    }
  }
  return out;
}

arrow::Status StoreTransaction::RemoveHolder(const ObjectPath& object, ObjectType type, const std::string& server) {
  changes_.Key("names", OwnerKey(type, object));
  return Run(conn_, "DELETE FROM " + T("name_holders") + " WHERE object_key = $1 AND server = $2",
             {Text(OwnerKey(type, object)), Text(server)})
      .status();
}

arrow::Status StoreTransaction::ForgetHolders(const ObjectPath& object, ObjectType type) {
  changes_.Key("names", OwnerKey(type, object));
  return Run(conn_, "DELETE FROM " + T("name_holders") + " WHERE object_key = $1", {Text(OwnerKey(type, object))})
      .status();
}

arrow::Status StoreTransaction::UpsertOwner(const OwnerRecord& o) {
  ARROW_RETURN_NOT_OK(DeleteOwner(o.object, o.type));
  return Run(conn_,
             "INSERT INTO " + T("owners") +
                 " (object_key, catalog_name, schema_path, object_name, object_type, owner_kind, owner_id, "
                 "definition_hash) VALUES ($1, $2, $3, $4, $5, $6, $7, $8)",
             {Text(OwnerKey(o.type, o.object)), Text(o.object.catalog), Text(ToJson(o.object.schema_path)),
              Text(o.object.object_name), Text(ObjectTypeName(o.type)), Text(OwnerKindName(o.owner_kind)),
              Text(o.owner_id), Text(o.definition_hash)})
      .status();
}

// A system privilege granted everywhere lives in system_privileges, where every server
// reads it, unless it is one of the storage privileges 2.1 and earlier don't know or an
// account privilege (2.14); those, and every location grant, live in storage_privileges.
namespace {
bool InStorageTable(const SystemPrivilegeRecord& r) {
  return !r.location.empty() || !IsOriginalSystemPrivilege(r.privilege);
}
}  // namespace

arrow::Status StoreTransaction::UpsertSystemPrivilege(const SystemPrivilegeRecord& r) {
  ARROW_RETURN_NOT_OK(DeleteSystemPrivilege(r));
  if (InStorageTable(r)) {
    return Run(conn_,
               "INSERT INTO " + T("storage_privileges") +
                   " (role_id, privilege, location, admin_option, granted_by) VALUES ($1, $2, $3, $4, $5)",
               {Text(r.role_id), Text(SystemPrivilegeName(r.privilege)), Text(r.location), Bool(r.admin_option),
                Text(r.granted_by)})
        .status();
  }
  return Run(conn_,
             "INSERT INTO " + T("system_privileges") +
                 " (role_id, privilege, admin_option, granted_by) VALUES ($1, $2, $3, $4)",
             {Text(r.role_id), Text(SystemPrivilegeName(r.privilege)), Bool(r.admin_option), Text(r.granted_by)})
      .status();
}

arrow::Status StoreTransaction::DeleteSystemPrivilege(const SystemPrivilegeRecord& r) {
  changes_.Key("privileges", r.role_id);
  if (InStorageTable(r)) {
    return Run(conn_,
               "DELETE FROM " + T("storage_privileges") +
                   " WHERE role_id = $1 AND privilege = $2 AND location = $3 AND granted_by = $4",
               {Text(r.role_id), Text(SystemPrivilegeName(r.privilege)), Text(r.location), Text(r.granted_by)})
        .status();
  }
  return Run(conn_,
             "DELETE FROM " + T("system_privileges") +
                 " WHERE role_id = $1 AND privilege = $2 AND granted_by = $3",
             {Text(r.role_id), Text(SystemPrivilegeName(r.privilege)), Text(r.granted_by)})
      .status();
}

arrow::Status StoreTransaction::SetPasswordReset(const std::string& user_id,
                                                 const std::optional<PasswordResetRecord>& record) {
  changes_.Key("users", user_id);
  if (!record) {
    return Run(conn_,
               "UPDATE " + T("users") +
                   " SET password_reset_fingerprint = NULL, password_reset_by = NULL, password_reset_at_ms = NULL "
                   "WHERE user_id = $1",
               {Text(user_id)})
        .status();
  }
  return Run(conn_,
             "UPDATE " + T("users") +
                 " SET password_reset_fingerprint = $2, password_reset_by = $3, password_reset_at_ms = $4 WHERE "
                 "user_id = $1",
             {Text(user_id), Text(record->password_fingerprint), Text(record->set_by), BigInt(record->set_at_ms)})
      .status();
}

arrow::Status StoreTransaction::UpsertSystemAdmin(const SystemAdminRecord& r) {
  if (!store_.system_admins_readable_) {
    return StoreError("SYSTEM ADMIN can't be granted",
                      "the store's table hardcharger_rbac.system_admins could not be read when this server "
                      "started (see its log)");
  }
  ARROW_RETURN_NOT_OK(DeleteSystemAdmin(r.kind, r.principal_id));
  return Run(conn_,
             "INSERT INTO " + T("system_admins") + " (principal_kind, principal_id, granted_by) VALUES ($1, $2, $3)",
             {Text(r.kind == PrincipalKind::kRole ? "role" : "user"), Text(r.principal_id), Text(r.granted_by)})
      .status();
}

arrow::Status StoreTransaction::DeleteSystemAdmin(PrincipalKind kind, const std::string& principal_id) {
  changes_.Key("system_admins", principal_id);
  // Nothing is read from a table that could not be read, so there is nothing to take away
  // (and DROP USER / DROP ROLE, which come through here, must go on working).
  if (!store_.system_admins_readable_) return arrow::Status::OK();
  return Run(conn_, "DELETE FROM " + T("system_admins") + " WHERE principal_kind = $1 AND principal_id = $2",
             {Text(kind == PrincipalKind::kRole ? "role" : "user"), Text(principal_id)})
      .status();
}

arrow::Result<std::shared_ptr<const Snapshot>> StoreTransaction::Reload() {
  return store_.LoadLocked(version_, store_.shared_by_servers() ? before_.get() : nullptr, changes_);
}

arrow::Status StoreTransaction::DeleteOwner(const ObjectPath& object, ObjectType type) {
  changes_.Key("names", OwnerKey(type, object));
  return Run(conn_, "DELETE FROM " + T("owners") + " WHERE object_key = $1",
             {Text(OwnerKey(type, object))})
      .status();
}

}  // namespace hardcharger::authz
