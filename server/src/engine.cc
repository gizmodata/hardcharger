#include "engine.hpp"

#include <arrow/array.h>
#include <arrow/record_batch.h>
#include <arrow/scalar.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <regex>
#include <set>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>

#include "auth.hpp"
#include "duckdb_sql.hpp"
#include "duckdb_read_only.hpp"
#include "instrumentation.hpp"
#include "logging.hpp"
#include "redact.hpp"
#include "platform.hpp"
#include "settings.hpp"
#include "sql_functions.hpp"
#include "version.hpp"
#include "chargewire/server.hpp"

namespace hardcharger {

namespace json = boost::json;

// The values bound to a statement's masked placeholders (`token => ?`), which an error may
// quote as it may quote a literal: RedactError replaces them too. More than a bulk
// execution's worth cannot be listed, and then the error is not shown at all.
struct BoundSecrets {
  static constexpr std::size_t kMost = 1000;
  std::mutex mutex;
  std::vector<std::string> values;
  bool overflow = false;

  void Add(std::string value) {
    if (value.empty()) return;
    std::lock_guard lock(mutex);
    if (values.size() >= kMost) overflow = true;
    else values.push_back(std::move(value));
  }
  // `value` is bound to a masked placeholder (`masked`), or is any other text parameter,
  // which may still be a URL or a connection string with a credential inside.
  void Bound(std::string_view value, bool masked) {
    if (masked) Add(std::string(value));
    for (auto& inner : CredentialsIn(value)) Add(std::move(inner));
  }
};
using chargewire::Error;
using chargewire::ErrorCode;

namespace {

thread_local Session* current_session = nullptr;

// Marks this thread as running `session`'s statement, for the SQL functions.
class SessionScope {
 public:
  explicit SessionScope(Session* session) : previous_(current_session) { current_session = session; }
  ~SessionScope() { current_session = previous_; }
  SessionScope(const SessionScope&) = delete;
  SessionScope& operator=(const SessionScope&) = delete;

 private:
  Session* previous_;
};

// Where DuckDB keeps installed extensions and persistent secrets. DuckDB puts them under
// HOME (~/.duckdb/extensions, ~/.duckdb/stored_secrets) and, without HOME, can't INSTALL
// at all ("Can't find the home directory") and keeps secrets relative to the working
// directory. Services and containers often run without HOME, or with one the account
// can't write (a container run as a user with no account in the image gets HOME=/). So:
//  - HOME unset, the account's home (the password database) writable: DuckDB's
//    home_directory is that home, as '~' is for the sensitive-path guard;
//  - no writable home at all: the extension and secret directories go under the data
//    directory (the database file's directory; the working directory for an in-memory
//    database), in .duckdb/, as they would under a home.
// Init SQL can still move either (SET GLOBAL extension_directory = ...).
std::vector<std::pair<std::string, std::string>> DuckDBDirectories(const Config& config) {
  const std::string home = HomeDirectory();
  if (IsWritableDirectory(home)) {
    if (HomeFromEnvironment()) return {};
    Log(LogLevel::kInfo, "HOME is not set: DuckDB's home directory is the account's", {{"home_directory", home}});
    return {{"home_directory", home}};
  }
  std::error_code ec;
  const bool file = !config.database.empty() && config.database != ":memory:";
  std::filesystem::path data = file ? std::filesystem::absolute(PathFromUtf8(config.database), ec).parent_path()
                                    : std::filesystem::current_path(ec);
  if (!IsWritableDirectory(data.string())) {
    Log(LogLevel::kWarning, "no writable home or data directory: INSTALL and persistent secrets fail until init SQL "
                            "sets extension_directory and secret_directory to a writable directory",
        {{"home", home}, {"data_directory", data.string()}});
  }
  const std::string extensions = (data / ".duckdb" / "extensions").string();
  const std::string secrets = (data / ".duckdb" / "stored_secrets").string();
  Log(LogLevel::kInfo, "no writable home directory: DuckDB's extensions and persistent secrets are kept in the data "
                       "directory",
      {{"home", home}, {"extension_directory", extensions}, {"secret_directory", secrets}});
  return {{"extension_directory", extensions}, {"secret_directory", secrets}};
}

chargewire_duckdb::DuckDBBackend::Options EngineOptions(const Config& config) {
  chargewire_duckdb::DuckDBBackend::Options options;
  options.database = config.database.empty() ? ":memory:" : config.database;
  options.read_only = config.read_only;
  // Adding an extension repository introduces a signing key. Require administrator opt-in on every server.
  options.instance_options.emplace_back("hardcharger_require_extension_repository_opt_in", "true");
  // Short server queries should finish without walking every pipeline to estimate progress.
  options.instance_options.emplace_back("hardcharger_delay_query_progress", "true");
  if (!config.memory_limit.empty()) {
    options.instance_options.emplace_back("memory_limit", config.memory_limit);
  }
  if (config.allow_unsigned_extensions) {
    options.instance_options.emplace_back("allow_unsigned_extensions", "true");
  }
  // Match GizmoSQL/DuckDB on native platforms: known extensions install/load on demand.
  // Administrators can override either setting or the repository through init SQL.
#if defined(HARDCHARGER_IOS) || defined(HARDCHARGER_ANDROID_PLAY)
  // Store builds run only the extensions signed into the app.
  options.instance_options.emplace_back("autoinstall_known_extensions", "false");
  options.instance_options.emplace_back("autoload_known_extensions", "false");
#else
  // The baseline build on a CPU too old for DuckDB's downloadable extensions (issue #62):
  // off while the instance opens its main database, which could otherwise fetch one (a
  // .sqlite file loads sqlite_scanner) before the guard is in place; on again once it is.
  const bool guarded = authz::BaselineCpuLacksV3();
#ifdef HARDCHARGER_BUILT_IN_EXTENSIONS
  if (guarded) {
    Log(LogLevel::kWarning,
        "this CPU lacks x86-64-v3 (AVX2), which DuckDB's downloadable extensions need: this baseline build "
        "loads only its built-in extensions",
        {{"built_in_extensions", HARDCHARGER_BUILT_IN_EXTENSIONS}});
  }
#endif
  options.instance_options.emplace_back("autoinstall_known_extensions", guarded ? "false" : "true");
  options.instance_options.emplace_back("autoload_known_extensions", guarded ? "false" : "true");
#endif
  // DuckDB calls parser_override hooks only when this is not 'default': the parse guard
  // (parse_guard.hpp) checks every text DuckDB parses through one, from the first statement.
  options.instance_options.emplace_back(kParserOverrideSetting, kParserOverrideValue);
  for (auto& option : DuckDBDirectories(config)) options.instance_options.push_back(std::move(option));
  if (!config.storage_version.empty()) {
    options.attach_options.emplace_back("STORAGE_VERSION", config.storage_version);
    // Also the default for a new plain ATTACH. DuckLake chooses its own metadata
    // storage version upstream; this default does not override its metadata choice.
    options.instance_options.emplace_back("storage_compatibility_version", config.storage_version);
  }
  options.result_batch_rows = static_cast<std::size_t>(config.result_batch_rows);
  return options;
}

// Statements that read: what may run on the server's own catalogs.
bool ReadOnlyStatement(DUCKDB_V2_STATEMENT_TYPE type) {
  return type == DUCKDB_V2_STATEMENT_TYPE_SELECT || type == DUCKDB_V2_STATEMENT_TYPE_EXPLAIN;
}

// PRAGMAs that only read (DuckDB runs each as a query of the pragma_* table function).
bool IsReadingPragma(const Piece& piece) {
  const auto& t = piece.tokens;
  if (t.size() < 2 || !t[0].IsWord("PRAGMA")) return false;
  if (t.size() > 2 && t[2].IsOp("=")) return false;  // PRAGMA name = value is a SET
  static const std::set<std::string> kReading = {
      "table_info", "show",     "show_tables", "show_tables_expanded", "show_databases", "database_list",
      "database_size", "storage_info", "metadata_info", "version", "platform", "functions", "collations",
      "user_agent"};
  return kReading.contains(t[1].Value());
}

// The kinds of statement a "readonly" principal may run, as GizmoSQL 1.x allowed them: reads,
// and statements that change only its own session (transactions, SET VARIABLE, session
// settings, USE, reading PRAGMAs). What each of them really does is then checked by DuckDB's
// own analysis (authz::BindReadOnlySession): a write anywhere in a SELECT, a SET VARIABLE's
// value or a transaction is refused all the same. Everything else (CREATE, temporary objects
// included; DROP, ALTER, INSERT, UPDATE, DELETE, MERGE, COPY, EXPORT, IMPORT, ATTACH, DETACH,
// INSTALL, LOAD, CHECKPOINT, VACUUM, CALL, SQL-level PREPARE / EXECUTE) is refused.
bool ReadOnlySessionMayRun(duckdb_v2_connection_handle connection, const Piece& piece,
                           DUCKDB_V2_STATEMENT_TYPE type) {
  switch (type) {
    case DUCKDB_V2_STATEMENT_TYPE_SELECT:
    case DUCKDB_V2_STATEMENT_TYPE_EXPLAIN:
    case DUCKDB_V2_STATEMENT_TYPE_TRANSACTION:   // BEGIN, COMMIT, ROLLBACK, ABORT, END
    case DUCKDB_V2_STATEMENT_TYPE_VARIABLE_SET:  // SET VARIABLE, RESET VARIABLE
      return true;
    case DUCKDB_V2_STATEMENT_TYPE_SET:  // SET / RESET of a setting, USE
      return authz::ReadOnlySessionMaySet(connection, piece.text);
    case DUCKDB_V2_STATEMENT_TYPE_PRAGMA:
      return IsReadingPragma(piece);
    default:
      return false;
  }
}

// SQL as logs and instrumentation keep it: shortened, and never with the credentials it
// carries (the catalog logs and instrumentation tables are durable, and admins read them).
// Within a request the text was read once (MaskedSqlScope), and this is that reading.
std::string Abbreviate(std::string_view sql) { return LoggableSql(sql); }

std::string JsonText(const json::value& value) {
  if (value.is_null()) return {};
  if (value.is_string()) return std::string(value.as_string());
  return json::serialize(value);
}

void CollectBound(const MaskedStatement& statement, const json::value& parameters, BoundSecrets& bound) {
  if (parameters.is_array()) {
    const auto& items = parameters.as_array();
    for (std::size_t i = 0; i < items.size(); i++) {
      const bool masked = std::any_of(statement.parameters.begin(), statement.parameters.end(),
                                      [&](const MaskedParameter& p) { return p.ordinal == i + 1; });
      if (masked || items[i].is_string()) bound.Bound(JsonText(items[i]), masked);
    }
  } else if (parameters.is_object()) {
    for (const auto& item : parameters.as_object()) {
      const std::string_view key = item.key();
      const bool masked = std::any_of(statement.parameters.begin(), statement.parameters.end(), [&](const MaskedParameter& p) {
        return (!p.name.empty() && key == p.name) || (p.ordinal != 0 && key == std::to_string(p.ordinal));
      });
      if (masked || item.value().is_string()) bound.Bound(JsonText(item.value()), masked);
    }
  }
}

// Arrow bind rows on their way to the engine: what they bind to masked placeholders is kept.
class BoundRows final : public arrow::RecordBatchReader {
 public:
  BoundRows(std::shared_ptr<arrow::RecordBatchReader> rows, std::shared_ptr<const MaskedSql> statement,
            std::shared_ptr<BoundSecrets> bound)
      : rows_(std::move(rows)), statement_(std::move(statement)), bound_(std::move(bound)) {}
  std::shared_ptr<arrow::Schema> schema() const override { return rows_->schema(); }
  arrow::Status ReadNext(std::shared_ptr<arrow::RecordBatch>* batch) override {
    auto status = rows_->ReadNext(batch);
    if (status.ok() && *batch != nullptr) Collect(**batch);
    return status;
  }
  arrow::Status Close() override { return rows_->Close(); }

 private:
  void Collect(const arrow::RecordBatch& batch) {
    for (int column = 0; column < batch.num_columns(); column++) {
      const std::string& name = batch.schema()->field(column)->name();
      const bool masked = std::any_of(statement_->parameters.begin(), statement_->parameters.end(), [&](const MaskedParameter& p) {
        return p.ordinal == static_cast<std::size_t>(column) + 1 || (!p.name.empty() && p.name == name);
      });
      const auto type = batch.column(column)->type_id();
      const bool text = type == arrow::Type::STRING || type == arrow::Type::LARGE_STRING || type == arrow::Type::STRING_VIEW;
      if (!masked && !text) continue;
      for (int64_t row = 0; row < batch.num_rows(); row++) {
        auto scalar = batch.column(column)->GetScalar(row);
        if (!scalar.ok() || !(*scalar)->is_valid) continue;
        bound_->Bound((*scalar)->ToString(), masked);
        if (bound_->overflow) return;
      }
    }
  }

  std::shared_ptr<arrow::RecordBatchReader> rows_;
  const std::shared_ptr<const MaskedSql> statement_;
  const std::shared_ptr<BoundSecrets> bound_;
};

int64_t NowMicros() {
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

Error KilledError() {
  return Error::SessionEnded(chargewire::reason::kKilled,
                             "This session has been killed by an administrator (reason: killed). Sign in again "
                             "and open a new session to re-authenticate.");
}

// JDBC-style metadata views (getIndexInfo, view DDL).
constexpr const char* kSystemViews = R"SQL(
CREATE VIEW {catalog}.main.hardcharger_index_info AS
WITH idx_src AS (
  SELECT di.database_name, di.schema_name, di.table_name, di.is_unique, di.index_name,
         -- DuckDB renders the indexed expressions as a list, quoting names that need it
         -- (['"label"'] for a keyword); the view returns plain column names.
         list_transform(str_split(trim(BOTH '[]' FROM di.expressions), ', '),
                        lambda x: regexp_replace(regexp_replace(trim(x), '^''(.*)''$', '\1'), '^"(.*)"$', '\1')) AS cols
  FROM duckdb_indexes() di
), constraint_src AS (
  SELECT dc.database_name, dc.schema_name, dc.table_name, TRUE AS is_unique,
         dc.constraint_name AS index_name, dc.constraint_column_names AS cols
  FROM duckdb_constraints() dc
  WHERE dc.constraint_type IN ('PRIMARY KEY', 'UNIQUE')
), all_src AS (
  SELECT * FROM idx_src UNION ALL SELECT * FROM constraint_src
)
SELECT database_name AS "TABLE_CAT", schema_name AS "TABLE_SCHEM", table_name AS "TABLE_NAME",
       NOT is_unique AS "NON_UNIQUE", CAST(NULL AS VARCHAR) AS "INDEX_QUALIFIER",
       index_name AS "INDEX_NAME", CAST(3 AS SMALLINT) AS "TYPE",
       unnest(range(1, len(cols) + 1))::SMALLINT AS "ORDINAL_POSITION", unnest(cols) AS "COLUMN_NAME",
       CAST('A' AS VARCHAR) AS "ASC_OR_DESC", CAST(NULL AS BIGINT) AS "CARDINALITY",
       CAST(NULL AS BIGINT) AS "PAGES", CAST(NULL AS VARCHAR) AS "FILTER_CONDITION"
FROM all_src;
CREATE VIEW {catalog}.main.hardcharger_view_definition AS
SELECT database_name AS "TABLE_CAT", schema_name AS "TABLE_SCHEM", view_name AS "TABLE_NAME",
       sql AS "VIEW_DEFINITION"
FROM duckdb_views();
-- The SQL standard's privilege views, with its column names, over access control's table
-- functions: in a schema of their own, since DuckDB's information_schema can't be
-- extended, and named so they never shadow it (whatever the session's catalog).
CREATE SCHEMA {catalog}.hardcharger_information_schema;
CREATE VIEW {catalog}.hardcharger_information_schema.table_privileges AS {table_privileges};
CREATE VIEW {catalog}.hardcharger_information_schema.column_privileges AS
WITH tp AS ({table_privileges}),
cols AS (SELECT database_name AS c, schema_name AS s, table_name AS t, column_name AS col
         FROM duckdb_columns() WHERE NOT internal)
SELECT tp.grantor, tp.grantee, cols.c AS table_catalog, cols.s AS table_schema, cols.t AS table_name,
       cols.col AS column_name, tp.privilege_type, tp.is_grantable
FROM tp JOIN cols ON cols.c = tp.table_catalog AND cols.s = tp.table_schema AND cols.t = tp.table_name
WHERE tp.privilege_type IN ('SELECT', 'INSERT', 'UPDATE')
UNION
SELECT g.grantor, g.grantee, cols.c, cols.s, cols.t, cols.col, g.privilege,
       CASE WHEN g.with_grant_option THEN 'YES' ELSE 'NO' END
FROM hardcharger_grants() g
JOIN cols ON lower(cols.c) = lower(g.catalog_name) AND lower(cols.s) = lower(g.schema_name)
         AND lower(cols.t) = lower(g.object_name) AND lower(cols.col) = lower(g.column_name)
WHERE g.column_name IS NOT NULL;
CREATE VIEW {catalog}.hardcharger_information_schema.role_table_grants AS
SELECT * FROM ({table_privileges})
WHERE grantee IN (SELECT name FROM hardcharger_roles() WHERE is_active);
CREATE VIEW {catalog}.hardcharger_information_schema.applicable_roles AS
SELECT member AS grantee, role AS role_name, CASE WHEN admin_option THEN 'YES' ELSE 'NO' END AS is_grantable
FROM hardcharger_role_members() WHERE member_type IN ('USER', 'ROLE');
CREATE VIEW {catalog}.hardcharger_information_schema.enabled_roles AS
SELECT name AS role_name FROM hardcharger_roles() WHERE is_active;
)SQL";

// The SQL standard's TABLE_PRIVILEGES from hardcharger_grants(): one row per privilege on
// each table or view that exists, a schema's or catalog's grant expanded to every table and
// view in it, ALL to the four table privileges. Ownership, column-level and system grants
// are not table privileges (column-level ones are in column_privileges).
constexpr const char* kTablePrivileges = R"SQL(
WITH objects AS (
  SELECT database_name AS c, schema_name AS s, table_name AS t FROM duckdb_tables() WHERE NOT internal
  UNION ALL
  SELECT database_name, schema_name, view_name FROM duckdb_views() WHERE NOT internal
), grants AS (
  SELECT * FROM (
    SELECT g.*, unnest(CASE WHEN g.privilege = 'ALL' THEN ['SELECT', 'INSERT', 'UPDATE', 'DELETE']
                            ELSE [g.privilege] END) AS privilege_type
    FROM hardcharger_grants() g
    WHERE g.object_type IN ('CATALOG', 'SCHEMA', 'TABLE', 'VIEW') AND g.column_name IS NULL)
  WHERE privilege_type IN ('SELECT', 'INSERT', 'UPDATE', 'DELETE')
)
SELECT DISTINCT g.grantor, g.grantee, o.c AS table_catalog, o.s AS table_schema, o.t AS table_name,
       g.privilege_type, CASE WHEN g.with_grant_option THEN 'YES' ELSE 'NO' END AS is_grantable,
       'NO' AS with_hierarchy
FROM grants g
JOIN objects o ON lower(o.c) = lower(g.catalog_name)
 AND (g.object_type = 'CATALOG'
      OR (g.object_type = 'SCHEMA' AND (lower(o.s) = lower(g.schema_name)
                                        OR starts_with(lower(o.s), lower(g.schema_name) || '.')))
      OR (g.object_type IN ('TABLE', 'VIEW') AND lower(o.s) = lower(g.schema_name)
          AND lower(o.t) = lower(g.object_name)))
)SQL";

std::string Replace(std::string text, std::string_view from, std::string_view to) {
  for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
    text.replace(at, from.size(), to);
  }
  return text;
}

// The rows of `rows` whose first column (a catalog name) is none of `catalogs`.
std::shared_ptr<arrow::RecordBatchReader> WithoutCatalogs(std::shared_ptr<arrow::RecordBatchReader> rows,
                                                          const std::vector<std::string>& catalogs) {
  auto schema = rows->schema();
  arrow::RecordBatchVector kept;
  for (;;) {
    auto next = rows->Next();
    if (!next.ok()) throw Error(ErrorCode::kExecutionError, next.status().message());
    auto batch = *next;
    if (batch == nullptr) break;
    const auto names = std::static_pointer_cast<arrow::StringArray>(batch->column(0));
    int64_t run_start = 0;
    for (int64_t i = 0; i <= batch->num_rows(); i++) {
      const bool drop = i < batch->num_rows() && names->IsValid(i) &&
                        std::find(catalogs.begin(), catalogs.end(), names->GetView(i)) != catalogs.end();
      if (drop || i == batch->num_rows()) {
        if (i > run_start) kept.push_back(batch->Slice(run_start, i - run_start));
        run_start = i + 1;
      }
    }
  }
  auto reader = arrow::RecordBatchReader::Make(std::move(kept), schema);
  if (!reader.ok()) throw Error(ErrorCode::kExecutionError, reader.status().message());
  return *reader;
}

// Without access control, its statements get a clear error instead of DuckDB's syntax error.
void RefuseAccessControlStatement(std::string_view sql) {
  if (auto kind = authz::AccessControlStatementKind(sql)) {
    throw Error(ErrorCode::kSqlError,
                "Hardcharger access control is not enabled on this server, so " + *kind +
                    " is not available. (Server operators: set rbac_store_uri to turn it on)");
  }
}

// A readonly session changes nothing, the access-control store included: of the
// access-control statements it runs only SHOW ... and SET ROLE. (CREATE SCOPED TOKEN would
// hand it a token that signs in as a user, outside readonly.)
void RefuseStoreChangeWhenReadonly(const chargewire::Principal& principal, std::string_view sql) {
  if (principal.role != "readonly") return;
  const auto kind = authz::AccessControlStatementKind(sql);
  if (!kind || kind->starts_with("SHOW") || *kind == "SET ROLE") return;
  throw Error(ErrorCode::kPermissionDenied,
              "User '" + principal.name + "' has a readonly session and cannot run " + *kind + ".", "42501");
}

}  // namespace

// One info line for each statement a cancel stopped, whatever the statement log level (as
// GizmoSQL 1.x's "SQL Statement was successfully canceled"): its ids, its user, why it was
// stopped (Chargewire's cancel_reason: client, timeout, killed, cancelled, session_closed,
// server_shutdown) and how long since it was submitted, in seconds. That is from when the
// server accepted the request, the instant its timeout counts from, so a statement its
// timeout stopped shows at least the timeout: the wait for the session, the checks and the
// statement queue are included. A statement of a script counts from the script's
// submission. Work that reached the engine without a submission time counts from when
// Track() took it up.
static void LogCancelled(const Session& session, const LogFields& ids, std::string_view reason,
                  std::chrono::steady_clock::time_point submitted) {
  LogFields fields = {{"session_id", session.id()}};
  fields.insert(fields.end(), ids.begin(), ids.end());
  const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - submitted).count();
  fields.insert(fields.end(), {{"user", session.principal().name},
                               {"reason", std::string(reason)},
                               {"duration", std::format("{:.3f}", seconds)}});
  Log(LogLevel::kInfo, "statement cancelled", fields);
}

// A prepared statement with what its executions' sinks need of its text: the masked text
// and what the masking hid (the values an execution's error must not quote). Their lifetime
// is exactly the handle's; no raw SQL copy or growing pointer map.
class LoggedPrepared final : public chargewire::PreparedStatement {
 public:
  LoggedPrepared(std::unique_ptr<chargewire::PreparedStatement> inner, std::string id,
                 std::shared_ptr<const MaskedSql> masked)
      : inner(std::move(inner)), id(std::move(id)), masked(std::move(masked)) {}
  std::shared_ptr<arrow::Schema> ParameterSchema() override { return inner->ParameterSchema(); }
  std::shared_ptr<arrow::Schema> ResultSchema() override { return inner->ResultSchema(); }
  std::optional<bool> ReturnsRows() override { return inner->ReturnsRows(); }

  const std::unique_ptr<chargewire::PreparedStatement> inner;
  const std::string id;
  const std::shared_ptr<const MaskedSql> masked;
};

// One execution of a statement, from its queue slot to its result being let go: gives
// the slot back, counts it in metrics, logs its success and records its timeline in
// instrumentation, each exactly once.
class Execution {
 public:
  // `profile`: where DuckDB writes this execution's profile, when one is captured.
  // `recorded`: in instrumentation; `ids`: the log fields naming it. `started`: when Track()
  // took it up, what the duration metric counts from; `submitted`: what a cancel's log line
  // counts from (LogCancelled).
  Execution(Session& session, StatementKind kind, std::string sql, AdmissionSlot slot,
            std::chrono::steady_clock::time_point started, std::chrono::steady_clock::time_point submitted,
            ExecutionRecord record, bool recorded, LogFields ids, std::string profile)
      : session_(session),
        kind_(kind),
        sql_(std::move(sql)),
        slot_(std::move(slot)),
        started_(started),
        submitted_(submitted),
        record_(std::move(record)),
        recorded_(recorded),
        ids_(std::move(ids)),
        profile_(std::move(profile)) {
    if (auto* instrumentation = Instr()) {
      if (record_.enqueue_time) {
        instrumentation->ExecutionAdmitted(record_);
      } else {
        instrumentation->ExecutionStarted(record_);
      }
    }
  }
  ~Execution() {
    End("cancelled", "cancelled", "the result was abandoned");
    Close();
  }

  // The engine has the outcome (rows to read, or the update done).
  void Produced() {
    record_.end = std::chrono::system_clock::now();
    if (auto* instrumentation = Instr()) instrumentation->ExecutionProgress(record_);
  }
  void Batch(int64_t rows) {
    if (!record_.fetch_start) record_.fetch_start = std::chrono::system_clock::now();
    record_.rows += rows;
    if (auto* instrumentation = Instr()) instrumentation->ExecutionProgress(record_);
  }
  // status: ok, error or cancelled.
  void End(std::string_view status, std::string_view error_class, std::string_view error) {
    if (ended_) return;
    ended_ = true;
    const auto now = std::chrono::system_clock::now();
    if (!record_.end) record_.end = now;
    record_.fetch_end = now;
    record_.status = status == "ok" ? "success" : std::string(status);
    record_.error = std::string(error);
    if (status == "cancelled") record_.cancel_reason = session_.cancel_reason();
    // Stopped by a cancel (the reason says which); a result abandoned without one, such as
    // a client that stopped reading, is no cancelled statement.
    if (status == "cancelled" && !record_.cancel_reason.empty()) {
      LogCancelled(session_, ids_, record_.cancel_reason, submitted_);
    }
    if (record_.cancel_reason == "timeout") record_.status = "timeout";
    if (auto* instrumentation = Instr()) instrumentation->ExecutionProgress(record_);
    slot_.Release();
    session_.FinishRunning();
    Runtime& runtime = session_.runtime();
    if (status == "ok" && runtime.config.print_queries) {
      LogFields fields = {{"session_id", session_.id()}, {"user", session_.principal().name}};
      fields.insert(fields.end(), ids_.begin(), ids_.end());
      fields.insert(fields.end(), {{"kind", "sql"}, {"status", "success"}, {"is_internal", "false"}, {"sql", sql_}});
      session_.LogQuery(LogLevel::kInfo, "Client SQL command execution succeeded", fields);
    }
    runtime.metrics.RecordStatement(kind_, status, error_class,
                                    std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count());
  }
  // The result was let go (read to its end, abandoned, or an update's outcome taken).
  void Close() {
    if (closed_) return;
    closed_ = true;
    record_.cursor_close = std::chrono::system_clock::now();
    if (!profile_.empty()) {
      // DuckDB writes the profile when the query ends, which it has once the result is let go.
      std::ifstream in(profile_);
      std::stringstream contents;
      contents << in.rdbuf();
      record_.query_profile = contents.str();
      std::error_code ec;
      std::filesystem::remove(profile_, ec);
    }
    if (auto* instrumentation = Instr()) instrumentation->ExecutionFinished(record_);
  }

 private:
  Instrumentation* Instr() const { return recorded_ ? session_.runtime().instrumentation : nullptr; }

  Session& session_;
  const StatementKind kind_;
  const std::string sql_;
  AdmissionSlot slot_;
  const std::chrono::steady_clock::time_point started_;
  const std::chrono::steady_clock::time_point submitted_;
  ExecutionRecord record_;
  const bool recorded_;
  const LogFields ids_;
  const std::string profile_;
  bool ended_ = false;
  bool closed_ = false;
};

namespace {

// Rows of one tracked statement, driving its Execution.
//
// A read that fails because the session was killed (or the statement cancelled) throws
// the Chargewire error that says so: the SDK's reading loop reports a chargewire::Error as it
// is, where a plain Arrow failure would become an execution_error.
class TrackedReader : public arrow::RecordBatchReader {
 public:
  // `failed` logs a statement that fails while its rows are read, with the error as it may
  // be logged (`loggable`), as Session::Track logs one that fails before.
  TrackedReader(std::shared_ptr<arrow::RecordBatchReader> rows, std::shared_ptr<Execution> execution,
                std::function<std::string(std::string_view)> loggable,
                std::function<void(const std::string&)> failed,
                std::function<void(const arrow::Status&)> translate)
      : execution_(std::move(execution)),
        rows_(std::move(rows)),
        loggable_(std::move(loggable)),
        failed_(std::move(failed)),
        translate_(std::move(translate)) {}

  std::shared_ptr<arrow::Schema> schema() const override { return rows_->schema(); }
  arrow::Status ReadNext(std::shared_ptr<arrow::RecordBatch>* batch) override {
    auto status = rows_->ReadNext(batch);
    if (!status.ok()) {
      const std::string_view error_class = ClassifyStatementError(status.message());
      const std::string error = loggable_(status.message());
      execution_->End(error_class == "cancelled" ? "cancelled" : "error", error_class, error);
      if (error_class != "cancelled") failed_(error);
      if (translate_) translate_(status);
    } else if (*batch == nullptr) {
      execution_->End("ok", "", "");
    } else {
      execution_->Batch((*batch)->num_rows());
    }
    return status;
  }
  arrow::Status Close() override { return rows_->Close(); }

 private:
  // Declared before rows_, so the DuckDB result is gone (its query ended, its profile
  // written) before the execution closes.
  std::shared_ptr<Execution> execution_;
  std::shared_ptr<arrow::RecordBatchReader> rows_;
  std::function<std::string(std::string_view)> loggable_;
  std::function<void(const std::string&)> failed_;
  std::function<void(const arrow::Status&)> translate_;
};

}  // namespace

Session* CurrentSession() { return current_session; }

std::shared_ptr<arrow::RecordBatch> Session::AccessTableRows(authz::AccessTable table,
                                                             const std::optional<std::string>& user_name) const {
  if (!rbac_ || !guard_) return authz::EmptyAccessTable(table);
  return guard_->AccessTableRows(table, user_name);
}

// ---- Backend ----

Backend::Backend(Runtime& runtime, std::shared_ptr<authz::AccessControl> access)
    : DuckDBBackend(EngineOptions(runtime.config)),
      runtime_(runtime),
      access_(std::move(access)),
      sensitive_paths_(std::make_shared<SensitivePaths>(
          runtime.config.block_sensitive_paths, runtime.config.sensitive_paths,
          std::vector<std::string>{runtime.config.tls_key, runtime.config.tls_cert, runtime.config.mtls_ca_cert,
                                   runtime.config.init_sql_commands_file, runtime.config.config_file})),
      private_files_(std::make_shared<PrivateFiles>()) {
  // Before anything else parses on the instance: every text DuckDB parses from here on,
  // the init SQL's included, goes through the parse guard's checks first.
  parse_guard_ = ParseGuard::Install(
      instance(), static_cast<std::size_t>(SqlNestingLimit(runtime_.config)),
      static_cast<std::size_t>(runtime_.config.max_joined_tables),
      AutoCompletePolicy{.enabled = runtime_.config.enable_sql_auto_complete, .is_administrator = [] {
                           const Session* session = CurrentSession();
                           return session != nullptr && session->admin();
                         }});
  // Before anything else runs on the instance: from here on every plan of a bound
  // session is checked. (The server's own connections below, and those of
  // instrumentation, catalog logging and the health check, carry no principal, so the
  // check leaves them alone.)
  if (access_) access_->InstallEnforcement(instance());
  // And no statement opens the server's own files: a DuckDB access-control store, and
  // the files this instance attaches (each added once it is attached, below); nor, once
  // startup is over (below), a sensitive path.
  if (access_) private_files_->Add(access_->store_file(), "the access-control store", /*attached=*/false);
  authz::InstallFileGuard(instance(), private_files_, sensitive_paths_);
  // The baseline build on a CPU too old for DuckDB's downloadable extensions: only the
  // built-in ones load (issue #62).
#ifdef HARDCHARGER_BUILT_IN_EXTENSIONS
  const bool cpu_guarded = authz::InstallExtensionCpuGuard(instance(), HARDCHARGER_BUILT_IN_EXTENSIONS);
#endif
  chargewire_duckdb::Connection connection;
  chargewire_duckdb::Call([&](auto* err) { return duckdb_v2_connection_create(instance(), connection.out(), err); });
#ifdef HARDCHARGER_BUILT_IN_EXTENSIONS
  // The instance opened with autoinstall and autoload off (EngineOptions); with the guard in
  // place they are back to the default, and each attempt gets the guard's message.
  if (cpu_guarded) {
    chargewire_duckdb::RunSql(connection.get(), "SET GLOBAL autoinstall_known_extensions = true");
    chargewire_duckdb::RunSql(connection.get(), "SET GLOBAL autoload_known_extensions = true");
  }
#endif
  // An attached file is registered under the path DuckDB recorded for it, which its
  // storage opens it (and its WAL) by: DuckDB makes a relative one absolute.
  const auto add_attached = [&](const std::string& catalog_sql, const std::string& given, const char* category) {
    std::string path;
    try {
      path = chargewire_duckdb::QueryText(connection.get(),
                                   "SELECT path FROM duckdb_databases() WHERE database_name = " + catalog_sql);
    } catch (const std::exception&) {
    }
    private_files_->Add(path.empty() ? given : path, category, /*attached=*/true);
    if (!path.empty() && path != given) private_files_->Add(given, category, /*attached=*/true);
  };
  const auto& database = runtime_.config.database;
  if (!database.empty() && database != ":memory:") {
    add_attached("current_database()", database, "the server's database");
  }
  runtime_.instance_info =
      CollectInstanceInfo(runtime_.config, runtime_.instance_id, duckdb_version(), runtime_.started_at);
  RegisterSqlFunctions(connection.get(), runtime_);
  // current_user, session_user, user and current_role answer for the session (on every
  // server: without access control, as for the administrator).
  authz::InstallPolicyContextFunctions(instance());
  AttachSystemCatalog();
  if (runtime_.config.enable_instrumentation) {
    instrumentation_ = std::make_unique<Instrumentation>(runtime_, instance(), duckdb_version());
    instrumentation_->Attach();
  }
  if (runtime_.config.enable_catalog_logging) {
    catalog_log_ = std::make_unique<CatalogLog>(runtime_, instance());
    catalog_log_->Attach();
  }
  if (instrumentation_ && !instrumentation_->file().empty()) {
    add_attached(SqlLiteral(instrumentation_->catalog()), instrumentation_->file(), "the instrumentation database");
  }
  if (catalog_log_ && !catalog_log_->file().empty()) {
    add_attached(SqlLiteral(catalog_log_->catalog()), catalog_log_->file(), "the log database");
  }
  // On a thread with the statement threads' stack: DuckDB parses and binds the init SQL on
  // the thread that runs it, and this one may be the main thread (1 MB on Windows) or an
  // embedding's (512 KB on macOS and iOS).
  RunWithStack(kStatementThreadStackBytes, [this] { RunInitSql(); });
  {
    // DuckDB's own limit on a statement's nesting, set to what the threads that run
    // statements can take (max_sql_nesting), and the setting the parse guard needs, both
    // after the init SQL (the operator's, which may have changed either). DuckDB applies the
    // limit wherever it parses and binds, the SQL given to query() included. From here on
    // no statement changes the one or raises the other (ParseGuard::Lock).
    chargewire_duckdb::Connection connection;
    chargewire_duckdb::Call([&](auto* err) { return duckdb_v2_connection_create(instance(), connection.out(), err); });
    chargewire_duckdb::RunSql(connection.get(),
                              "SET GLOBAL max_expression_depth = " + std::to_string(SqlNestingLimit(runtime_.config)));
    chargewire_duckdb::RunSql(connection.get(), std::string("SET GLOBAL ") + kParserOverrideSetting + " = '" +
                                                    kParserOverrideValue + "'");
    // (With enable_sql_auto_complete, the autocomplete extension is loaded here, before any
    // session, so its functions are guarded before anyone can call them: no later load is
    // allowed.)
    parse_guard_->Lock(connection.get());
    if (runtime_.config.enable_sql_auto_complete && !parse_guard_->autocomplete_loaded()) {
      Log(LogLevel::kWarning,
          "enable_sql_auto_complete is on, but DuckDB's autocomplete extension could not be loaded at startup (it is "
          "neither linked in nor installable here): sql_auto_complete() and its siblings are unavailable");
    }
  }
  // After the init SQL, which attaches the catalogs the defaults name, and after the
  // instrumentation and log catalogs are known (neither can be the default).
  ResolveDefaultLocation();
  // Both after the init SQL, which may attach their catalogs.
  if (catalog_log_) {
    catalog_log_->Start();
    runtime_.catalog_log = catalog_log_.get();
  }
  if (instrumentation_) {
    instrumentation_->Start();
    runtime_.instrumentation = instrumentation_.get();
  }
  // Access control hides the server's own catalogs from everyone but the administrator.
  if (access_) {
    std::vector<std::string> hidden;
    if (instrumentation_) hidden.push_back(instrumentation_->catalog());
    if (catalog_log_) hidden.push_back(catalog_log_->catalog());
    access_->SetHiddenCatalogs(std::move(hidden));
  }
  // Init SQL may move DuckDB's secret directory; wherever it ends up is protected.
  sensitive_paths_->AddSecretDirectory(
      chargewire_duckdb::QueryText(connection.get(), "SELECT current_setting('secret_directory')"));
  // From here on the file system refuses the sensitive paths to every statement. The
  // startup above (the server's own attaches and the operator's init SQL) is the
  // operator's configuration, as it always was: an init SQL may read a mounted secret.
  sensitive_paths_->Activate();
}

Backend::~Backend() {
  StopHealthCheck();
  StopInstrumentation();
  if (catalog_log_) {
    runtime_.catalog_log = nullptr;
    catalog_log_->Stop();
  }
  if (!system_catalog_dir_.empty()) {
    std::error_code ec;
    std::filesystem::remove_all(system_catalog_dir_, ec);
  }
}

void Backend::AttachSystemCatalog() {
  // DuckDB can't make an in-memory catalog read-only once it holds the views, so they
  // are written to a small private file that is then attached READ_ONLY: every write to
  // the system catalog is refused by DuckDB itself, for every user.
  std::string base;
  try {
    base = MakePrivateTempDirectory("hardcharger-system-");
  } catch (const std::exception&) {
    throw std::runtime_error("cannot create a directory for the system catalog");
  }
  system_catalog_dir_ = base;
  runtime_.scratch_dir = base;
  const std::string file = system_catalog_dir_ + "/system.duckdb";
  chargewire_duckdb::Connection connection;
  chargewire_duckdb::Call([&](auto* err) { return duckdb_v2_connection_create(instance(), connection.out(), err); });
  const std::string quoted = "'" + Replace(file, "'", "''") + "'";
  chargewire_duckdb::RunSql(connection.get(), "ATTACH " + quoted + " AS _hardcharger_system_build (READ_WRITE)");
  chargewire_duckdb::RunSql(connection.get(), Replace(Replace(kSystemViews, "{table_privileges}", kTablePrivileges), "{catalog}",
                                               "_hardcharger_system_build"));
  chargewire_duckdb::RunSql(connection.get(), "DETACH _hardcharger_system_build");
  chargewire_duckdb::RunSql(connection.get(), "ATTACH " + quoted + " AS " + kSystemCatalog + " (READ_ONLY)");
}

void Backend::RunInitSql() {
  const Config& config = runtime_.config;
  std::string sql = config.init_sql_commands;
  if (!config.init_sql_commands_file.empty()) {
    std::ifstream in(config.init_sql_commands_file);
    if (!in) {
      throw std::runtime_error("cannot read init_sql_commands_file " + config.init_sql_commands_file);
    }
    std::stringstream contents;
    contents << in.rdbuf();
    sql += "\n" + contents.str();
  }
  if (sql.find_first_not_of(" \t\r\n;") == std::string::npos) {
    return;
  }
  chargewire_duckdb::Connection connection;
  chargewire_duckdb::Call([&](auto* err) {
    return duckdb_v2_connection_create(instance(), connection.out(), err);
  });
  // Statement by statement, in order: Hardcharger's own access-control statements (CREATE
  // USER, GRANT, ...) aren't DuckDB's and run as the administrator, as an administrator's
  // session would run them, on a connection of their own; everything else runs on DuckDB as
  // it always has, unchecked, as the operator's configuration.
  const auto pieces = SplitStatements(connection.get(), sql);
  const bool rbac = access_ != nullptr && !access_->catalog_rules_only();
  const Piece* current = nullptr;
  chargewire_duckdb::Connection administrator_connection;
  std::shared_ptr<authz::SessionGuard> administrator;
  try {
    // Without access control, its statements fail as a session's would, before anything runs.
    if (!rbac) {
      for (const Piece& piece : pieces) {
        current = &piece;
        RefuseAccessControlStatement(piece.text);
      }
    }
    for (const Piece& piece : pieces) {
      current = &piece;
      if (rbac && authz::LooksLikeAccessControlStatement(piece.text)) {
        if (!administrator) {
          chargewire_duckdb::Call([&](auto* err) {
            return duckdb_v2_connection_create(instance(), administrator_connection.out(), err);
          });
          administrator = access_->Bind(administrator_connection.get(),
                                        authz::Identity{.user_name = config.admin_username, .superuser = true});
        }
        administrator->Execute(piece.text, /*has_parameters=*/false, [&] {
          chargewire_duckdb::RunSql(administrator_connection.get(), piece.text);
          return chargewire::StatementOutcome{};
        });
      } else {
        chargewire_duckdb::RunSql(connection.get(), piece.text);
      }
    }
  } catch (const Error& error) {
    // DuckDB quotes an ATTACH's connection string, password included, in its errors, and the
    // failing line of a syntax error, a CREATE SECRET's or CREATE USER's literals included:
    // the reason is kept with those values replaced (RedactError), and the statement that
    // failed is named as the log would show it. At startup there is no client to ask.
    if (current == nullptr) throw InitSqlError("init SQL failed: " + LoggableError("", error.what()));
    const MaskedSql masked = MaskSql(current->text, 300);
    const std::string message = RedactError(error.what(), masked);
    const auto hint = ExtensionDependencyHint(message);
    throw InitSqlError("init SQL failed: " + (hint ? *hint + "\n" : std::string()) + message +
                             " (init SQL statement " + std::to_string(current - pieces.data() + 1) + " of " +
                             std::to_string(pieces.size()) + ": " + masked.text + ")");
  }
  // Where the init SQL left its connection: a final USE there is where GizmoSQL 1.x's
  // sessions started (ResolveDefaultLocation). Read from the connection, not the text, so
  // a USE in any form (USE x, USE x.y, SET schema, a file that ends in one) counts, and
  // a USE that a later one undid doesn't.
  try {
    init_sql_location_.emplace(chargewire_duckdb::QueryText(connection.get(), "SELECT current_database()"),
                               chargewire_duckdb::QueryText(connection.get(), "SELECT current_schema()"));
  } catch (const std::exception&) {
    // A connection that can't say (an init SQL that left a failed transaction): nothing to adopt.
  }
  Log(LogLevel::kInfo, "init SQL ran");
}

void Backend::ResolveDefaultLocation() {
  const Config& config = runtime_.config;
  chargewire_duckdb::Connection probe;
  chargewire_duckdb::Call([&](auto* err) { return duckdb_v2_connection_create(instance(), probe.out(), err); });
  // Where a session starts without any of this: the database's catalog and schema.
  const std::string base_catalog = chargewire_duckdb::QueryText(probe.get(), "SELECT current_database()");
  const std::string base_schema = chargewire_duckdb::QueryText(probe.get(), "SELECT current_schema()");
  runtime_.default_catalog = base_catalog;
  runtime_.default_schema = base_schema;

  const bool configured = !config.default_catalog.empty() || !config.default_schema.empty();
  std::string catalog;
  std::string schema;
  if (configured) {
    // default_schema alone: that schema in the database's catalog.
    catalog = config.default_catalog.empty() ? base_catalog : config.default_catalog;
    schema = config.default_schema;
  } else if (init_sql_location_ &&
             (init_sql_location_->first != base_catalog || init_sql_location_->second != base_schema)) {
    std::tie(catalog, schema) = *init_sql_location_;
  } else {
    return;
  }
  // As the option would be named in errors: the option, or the init SQL's USE.
  const std::string source = configured ? std::string() : "init SQL ended in USE " + catalog + "." + schema + ": ";

  // The server's own catalogs belong to it: DuckDB's system catalog, the read-only system
  // views, and the instrumentation and log catalogs, which only administrators may read.
  std::vector<std::string> reserved = {"system", kSystemCatalog};
  if (instrumentation_) reserved.push_back(instrumentation_->catalog());
  if (catalog_log_) reserved.push_back(catalog_log_->catalog());
  const auto lower = [](std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
    return text;
  };
  for (const auto& name : reserved) {
    if (lower(name) == lower(catalog)) {
      throw std::runtime_error(source + "default_catalog '" + catalog + "' is one of the server's own catalogs, " +
                               "which can't be where sessions start: name a catalog the init SQL attaches");
    }
  }
  // The names `sql` lists (one string_agg), for an error.
  const auto list = [&](const std::string& sql) {
    std::string names;
    try {
      names = chargewire_duckdb::QueryText(probe.get(), sql);
    } catch (const std::exception&) {
    }
    return names.empty() ? std::string("none") : names;
  };
  try {
    chargewire_duckdb::RunSql(probe.get(), "USE " + SqlIdentifier(catalog));
  } catch (const std::exception&) {
    std::string excluded;
    for (const auto& name : reserved) excluded += ", " + SqlLiteral(name);
    throw std::runtime_error(
        source + "default_catalog '" + catalog + "' is not attached: the attached catalogs are " +
        list("SELECT string_agg(database_name, ', ' ORDER BY database_name) FROM duckdb_databases() "
             "WHERE NOT internal AND database_name NOT IN (" + excluded.substr(2) + ")") +
        " (attach it in the init SQL)");
  }
  if (!schema.empty()) {
    try {
      chargewire_duckdb::RunSql(probe.get(), "USE " + SqlIdentifier(catalog) + "." + SqlIdentifier(schema));
    } catch (const std::exception&) {
      throw std::runtime_error(
          source + "default_schema '" + schema + "' does not exist in catalog '" + catalog + "': its schemas are " +
          list("SELECT string_agg(schema_name, ', ' ORDER BY schema_name) FROM duckdb_schemas() "
               "WHERE database_name = current_database()") +
          " (create it in the init SQL)");
    }
  }
  // DuckDB's own spelling of the names, which every session's USE takes.
  runtime_.default_catalog = chargewire_duckdb::QueryText(probe.get(), "SELECT current_database()");
  runtime_.default_schema = chargewire_duckdb::QueryText(probe.get(), "SELECT current_schema()");
  start_sessions_elsewhere_ = runtime_.default_catalog != base_catalog || runtime_.default_schema != base_schema;
  const std::string where = runtime_.default_catalog + "." + runtime_.default_schema;
  if (configured) {
    Log(LogLevel::kInfo, "sessions start in " + where + " (default_catalog, default_schema)");
  } else {
    Log(LogLevel::kInfo, "init SQL ended in USE " + where +
                             ": sessions start there (set default_catalog to choose explicitly)");
  }
}

void Backend::StartHealthCheck() {
  const Config& config = runtime_.config;
  health_ = std::make_unique<HealthChecker>(instance(), config.health_check_query,
                                            std::chrono::seconds(config.health_check_interval_seconds),
                                            std::chrono::seconds(config.health_check_staleness_seconds));
  health_->Start();
  runtime_.health = health_.get();
}

void Backend::StopInstrumentation() {
  if (instrumentation_) {
    instrumentation_->Stop();
    runtime_.instrumentation = nullptr;
  }
}

void Backend::StopHealthCheck() {
  if (health_) health_->Stop();
}

void Backend::CheckHealth() {
  if (health_) {
    health_->Check();
  } else {
    DuckDBBackend::CheckHealth();
  }
}

chargewire::ServerIdentity Backend::Identity() {
  return {"Hardcharger", std::string(kVersion) + " (DuckDB " + duckdb_version() + ")"};
}

json::object Backend::ServerInfo() {
  json::object info = DuckDBBackend::ServerInfo();
  // Hardcharger's own keys take its prefix (Chargewire §2.7).
  info["hardcharger_instance_id"] = runtime_.instance_id;
  info["hardcharger_access_control"] = access_ != nullptr && !access_->catalog_rules_only();
  return info;
}

std::unique_ptr<chargewire::EngineSession> Backend::NewSession(const chargewire::Principal& principal,
                                                          const std::string& session_id) {
  const bool capped = runtime_.sessions.Admit(principal);
  try {
    auto session = std::make_unique<Session>(runtime_, *sensitive_paths_, instance(), principal, session_id, capped,
                                             access_.get());
    // Before the client's own session options, which the SDK applies next and which win.
    if (start_sessions_elsewhere_) session->StartIn(runtime_.default_catalog, runtime_.default_schema);
    return session;
  } catch (...) {
    runtime_.sessions.Unadmit(capped);
    throw;
  }
}

std::unique_ptr<chargewire::EngineSession> Backend::OpenSession(const chargewire::Principal& principal,
                                                           const std::string& session_id,
                                                           const json::object& options) {
  auto session = NewSession(principal, session_id);
  if (options.empty()) return session;
  auto& own = static_cast<Session&>(*session);
  if (own.HeldUntilPasswordChanged()) {
    own.RefuseOptionsUntilPasswordChanged();
    return session;
  }
  auto errors = session->SetOptions(options);
  if (!errors.empty()) {
    // The first failure, with its own code (unknown_option or invalid_option_value), as
    // DuckDBBackend::OpenSession answers it.
    const auto& [name, error] = *errors.begin();
    throw chargewire::Error(error.code(), name + ": " + error.what());
  }
  return session;
}

// ---- Session ----

Session::Session(Runtime& runtime, const SensitivePaths& sensitive_paths, duckdb_v2_instance_handle instance,
                 chargewire::Principal principal, std::string id, bool capped,
                 authz::AccessControl* access)
    : DuckDBSession(instance, static_cast<std::size_t>(runtime.config.result_batch_rows)),
      runtime_(runtime),
      sensitive_paths_(sensitive_paths),
      principal_(std::move(principal)),
      // A rules-only administrator without catalog_access rules is unchecked and runs no
      // access-control statements, so it needs no guard: binding it would only add the
      // plan check's per-statement work to an unrestricted session. One whose token
      // carries rules is held to them (as GizmoSQL 1.x does, whatever the role), so it is
      // bound. An RBAC administrator keeps its guard (it runs GRANT, CREATE USER, ...).
      access_controlled_(access != nullptr &&
                         !(access->catalog_rules_only() && principal_.role == "admin" &&
                           !IdentityOf(principal_).catalog_access)),
      rbac_(access != nullptr && !access->catalog_rules_only()),
      id_(std::move(id)),
      started_at_us_(NowMicros()) {
  static const auto read_policy = [] {
    auto policy = std::make_shared<chargewire_duckdb::ReadOnlyPolicy>(
        chargewire_duckdb::ReadOnlyPolicy::Default());
    policy->table_functions.insert({
        "HARDCHARGER_SETTINGS", "HARDCHARGER_SESSIONS", "HARDCHARGER_METRICS",
        "HARDCHARGER_ACTIVE_CONNECTIONS", "HARDCHARGER_SERVER_INFO", "HARDCHARGER_MONITOR_INFO",
        "HARDCHARGER_LIVE_QUERIES", "HARDCHARGER_SERVER_SETTINGS", "HARDCHARGER_SESSION_SETTINGS",
        "HARDCHARGER_GRANTS", "HARDCHARGER_ROLE_MEMBERS", "HARDCHARGER_ROLES", "HARDCHARGER_USERS",
        "HARDCHARGER_POLICIES", "HARDCHARGER_EFFECTIVE_PRIVILEGES"});
    return policy;
  }();
  set_read_only_policy(read_policy);
  // User connections are created in exactly one place, the DuckDBSession constructor,
  // and bound here right after it, before any statement runs on them (and before the
  // session is listed anywhere, so a refused one leaves nothing behind).
  // Enable estimates (statement status: the Web UI's and the CLI's progress) without printing
  // progress bars in server logs. Hardcharger Engine waits for progress_bar_time (2 s by
  // default), then samples at most once every 100 ms. Keeping that work out of the
  // per-task path reduces lock contention on plans with many pipelines.
  chargewire_duckdb::RunSql(connection(), "SET enable_progress_bar = true; SET enable_progress_bar_print = false");
  if (access_controlled_) {
    authz::Identity who = IdentityOf(principal_);
    who.session_id = id_;
    guard_ = access->Bind(connection(), std::move(who));
  }
  if (principal_.role == "readonly") authz::BindReadOnlySession(connection(), principal_.name);
  // Every session, the administrator's and those of a server without access control
  // included: prepared DuckLake statements are bound again where they run (issue #93).
  authz::BindDuckLakePlanGuard(connection());
  runtime_.sessions.Add(this, capped);
  runtime_.metrics.CountSessionOpened();
  if (runtime_.instrumentation != nullptr) runtime_.instrumentation->SessionStarted(*this);
  LogAt(runtime_.session_log_level, LogLevel::kInfo, "session opened",
        {{"session_id", id_}, {"user", principal_.name}, {"role", principal_.role}});
}

Session::~Session() {
  // The guard may outlive this session briefly (the store's listener holds it while it
  // walks the sessions); it must not reach the connection once the base class closes it.
  if (guard_) guard_->Detach();
  runtime_.sessions.Remove(this);
  const std::string reason = killed_ ? "killed" : end_reason_.empty() ? "closed" : end_reason_;
  if (runtime_.instrumentation != nullptr) runtime_.instrumentation->SessionEnded(*this, reason);
  LogAt(runtime_.session_log_level, LogLevel::kInfo, "session closed",
        {{"session_id", id_}, {"user", principal_.name}, {"reason", reason}});
}

bool Session::StartIn(const std::string& catalog, const std::string& schema) {
  // A tenant's session that started in its tenant's default catalog stays there: the
  // tenant's choice is the more specific one.
  if (guard_ && guard_->started_in_tenant_catalog()) return false;
  SessionScope scope(this);
  try {
    // One statement, so the session moves to both or stays where it was. On a bound
    // connection it is the user's own USE to the plan check (no catalog they cannot see).
    chargewire_duckdb::RunSql(connection(), "USE " + SqlIdentifier(catalog) + "." + SqlIdentifier(schema));
    return true;
  } catch (const std::exception& error) {
    LogAt(runtime_.session_log_level, LogLevel::kDebug,
          "session starts in its usual catalog: its user may not use the default catalog",
          {{"session_id", id_}, {"user", principal_.name}, {"default", catalog + "." + schema},
           {"error", error.what()}});
    return false;
  }
}

void Session::SetReadOnly() {
  CheckAlive();
  DuckDBSession::SetReadOnly();
  if (guard_) guard_->SetReadOnly();
  read_only_session_ = true;
}

void Session::RequireWritableSqlFunction() {
  if (!read_only_session()) return;
  read_only_function_refused_ = true;
  throw chargewire_duckdb::ReadOnlyRefusal("a Hardcharger administrative function");
}

void Session::CheckAlive() const {
  if (killed_) throw KilledError();
  if (!access_controlled_) return;
  if (!guard_) {
    // Fail closed: under access control, a session without a guard runs nothing.
    throw Error(ErrorCode::kPermissionDenied,
                "Hardcharger blocked this request: the session is not bound to access control", "42501");
  }
  // Before anything in this request asks whether the session is an administrator's: a
  // session acting as System Admin is one only on the store's own word, as of now.
  guard_->VerifySystemAdmin();
  guard_->RequireLive();
}

authz::SessionPolicyContext Session::policy_context() const {
  if (guard_) return guard_->PolicyContextNow();
  // No access control: every session is the administrator's. (A session under access
  // control without a guard runs nothing: CheckAlive.)
  authz::SessionPolicyContext answers;
  answers.all_roles_active = !access_controlled_;
  return answers;
}

void Session::CheckEnded() {
  // Safe from any thread: killed_ is atomic, the guard is set once and locks its own state.
  if (killed_) throw KilledError();
  if (guard_) guard_->RequireLive();
}

namespace {

// DuckDB 2.0 drops a view's own catalog from the names in its query (BindCreateViewInfo:
// RemotePushdownOptimizer::StripCatalogName, so the view keeps working under another
// alias), and binds what is left with the ambiguity check for a two-part name. In a
// catalog that has a schema of its own name, CREATE VIEW x.x.v AS SELECT * FROM x.x.t
// then fails as "Ambiguous reference to catalog or schema "x"", though the name was fully
// qualified (DuckDB 1.5 accepts it). DuckDB's message says to qualify the name, which it
// already is; this says what really happens and what works instead.
void ExplainViewAmbiguity(std::string_view sql, const Error& error) {
  const std::string_view message = error.what();
  if (message.find("Ambiguous reference to catalog or schema") == std::string_view::npos) return;
  std::string lowered(sql.substr(0, 512));
  std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char c) { return std::tolower(c); });
  static const std::regex kCreateView(R"(^\s*create\s+(or\s+replace\s+)?(temp\s+|temporary\s+)?view\b)");
  if (!std::regex_search(lowered, kCreateView)) return;
  throw Error(error.code(),
              std::string(message) +
                  "\nHardcharger: DuckDB 2.0 drops the view's own catalog from the names in its query (x.x.t is "
                  "read as x.t), so in a catalog that has a schema with the catalog's name, a fully qualified "
                  "name is ambiguous too. Create the view in another catalog (CREATE VIEW memory.main.v AS SELECT "
                  "* FROM x.x.t) or use a schema with another name.",
              error.sqlstate());
}

// An extension dependency can be missing when automatic loading is disabled or fails.
// Put DuckDB's dependency reason first, with explicit installation instructions.
void ExplainExtensionDependency(const Error& error) {
  if (auto hint = ExtensionDependencyHint(error.what())) {
    throw Error(error.code(), *hint + "\n" + error.what(), error.sqlstate());
  }
}

}  // namespace

std::optional<std::string> ExtensionDependencyHint(std::string_view message) {
  static const std::regex kNeeds(R"(The (\w+) extension requires the (\w+) extension, but it could not be loaded)");
  std::match_results<std::string_view::const_iterator> match;
  if (!std::regex_search(message.begin(), message.end(), match, kNeeds)) return std::nullopt;
  const std::string extension = match[1].str();
  const std::string needed = match[2].str();
  return "Hardcharger: the " + extension + " extension needs the " + needed + " extension installed. Run INSTALL " +
         needed + "; then LOAD " + extension + " again (" + extension + " loads " + needed +
         " itself once it is installed). Check the extension repository and the "
         "autoinstall_known_extensions / autoload_known_extensions settings.";
}

chargewire::StatementOutcome Session::Guarded(std::string_view sql, bool has_parameters,
                                           const std::function<chargewire::StatementOutcome()>& run, const json::value& parameters) {
  try {
    return guard_ ? guard_->Execute(sql, has_parameters, run, parameters) : run();
  } catch (const Error& error) {
    ExplainViewAmbiguity(sql, error);
    ExplainExtensionDependency(error);
    throw;
  }
}

void Session::FinishRunning() {
  if (--running_ <= 0) {
    MutexLock lock(activity_mutex_);
    activity_.statement.clear();
    activity_.statement_started_us = 0;
  }
}

std::string Session::PrepareProfile(const std::string& execution_id, bool allowed) {
  // Disable an already-enabled profiler BEFORE executing sensitive SQL. Discarding its
  // JSON afterward would still write credentials into a temporary file.
  const int mode = allowed ? settings().capture_query_profile.value_or(runtime_.capture_query_profile.load()) : 0;
  if (mode == 0 && profile_mode_ == 0) return {};
  // The server's own settings on the session's connection: not the user's to check
  // (profiling_output names a file, which only an administrator may write).
  auto internal = [&](const std::string& sql) {
    auto run = [&] {
      if (read_only_session()) RunOwnSql(sql);
      else chargewire_duckdb::RunSql(connection(), sql);
    };
    if (guard_) {
      guard_->RunInternal(run);
    } else {
      run();
    }
  };
  if (mode != profile_mode_) {
    // DuckDB's profiler, per connection: JSON written to a file of the server's own.
    if (mode == 0) {
      internal("PRAGMA disable_profiling");
    } else {
      internal(std::string("SET enable_profiling = 'json'; SET profiling_mode = '") +
               (mode == 2 ? "detailed" : "standard") + "'");
    }
    profile_mode_ = mode;
  }
  if (mode == 0 || runtime_.scratch_dir.empty()) return {};
  const std::string path = runtime_.scratch_dir + "/profile-" + execution_id + ".json";
  internal("SET profiling_output = '" + path + "'");
  return path;
}

void Session::Kill() {
  // What it runs was stopped by the cancel KILL SESSION runs first (CancelSessionWork):
  // this only marks the session ended, so its requests say so.
  killed_ = true;
  runtime_.admission.WakeWaiters();
  runtime_.metrics.CountSessionReaped();
  Log(LogLevel::kInfo, "session killed", {{"session_id", id_}, {"user", principal_.name}});
}

void Session::Interrupt() {
  interrupted_ = true;
  runtime_.admission.WakeWaiters();
  DuckDBSession::Interrupt();
}

void Session::Cancel(std::string_view reason) {
  {
    MutexLock lock(activity_mutex_);
    if (activity_.cancel_reason.empty()) activity_.cancel_reason = std::string(reason);
  }
  Interrupt();
}

void Session::BeginStatement() {
  interrupted_ = false;
  read_only_function_refused_ = false;
  MutexLock lock(activity_mutex_);
  activity_.cancel_reason.clear();
}

std::string Session::cancel_reason() const {
  MutexLock lock(activity_mutex_);
  return activity_.cancel_reason;
}

Session::Activity Session::activity() const {
  MutexLock lock(activity_mutex_);
  return activity_;
}

std::string Session::tenant() const { return guard_ ? guard_->tenant_name() : std::string(); }

Session::Settings Session::settings() const {
  MutexLock lock(settings_mutex_);
  return settings_;
}

void Session::SetQueryTag(const json::object* tag) {
  request_query_tag_ = tag == nullptr ? std::string() : json::serialize(*tag);
}

void Session::SetStatementId(std::string_view id) { request_statement_id_ = std::string(id); }

void Session::SetStatementSubmitted(std::chrono::steady_clock::time_point submitted) {
  request_submitted_ = submitted;
}

std::string Session::RequestStatementId() const {
  return request_statement_id_.empty() ? chargewire::NewId("x") : request_statement_id_;
}

std::string Session::StatementQueryTag() const {
  return request_query_tag_.empty() ? settings().query_tag : request_query_tag_;
}

void Session::UpdateSettings(const std::function<void(Settings&)>& update) {
  MutexLock lock(settings_mutex_);
  update(settings_);
}

void Session::LogQuery(LogLevel level, std::string_view message, const LogFields& fields) const {
  // The statement log level (SET [GLOBAL] hardcharger.query_log_level) decides alone, so a
  // session that asks for DEBUG gets it whatever the logger's own level.
  LogAt(QueryLogLevel(), level, message, fields, true);
}

LogLevel Session::QueryLogLevel() const {
  MutexLock lock(settings_mutex_);
  return settings_.query_log_level.value_or(runtime_.query_log_level.load());
}

std::optional<std::chrono::milliseconds> Session::DefaultStatementTimeout() {
  std::optional<int64_t> seconds;
  {
    MutexLock lock(settings_mutex_);
    seconds = settings_.query_timeout;
  }
  return std::chrono::milliseconds(1000 * seconds.value_or(runtime_.query_timeout_seconds.load()));
}

std::optional<std::chrono::seconds> Session::IdleInTransactionTimeout() {
  std::optional<int64_t> seconds;
  {
    MutexLock lock(settings_mutex_);
    seconds = settings_.idle_in_transaction_session_timeout;
  }
  return std::chrono::seconds(seconds.value_or(runtime_.idle_in_transaction_session_timeout.load()));
}

void Session::Ending(std::string_view reason) { end_reason_ = std::string(reason); }

DUCKDB_V2_STATEMENT_TYPE Session::Authorize(const Piece& piece) {
  const DUCKDB_V2_STATEMENT_TYPE type = StatementType(connection(), piece.text);
  const Config& config = runtime_.config;
  // Under access control, what a store user may reach outside the database (files, URLs,
  // ATTACH, ...) is the access-control gate's to decide, by its system privileges; the
  // rest of the statement guard (secrets, sensitive paths) holds for everyone.
  CheckStatement({connection(), admin() || rbac_, config.block_unredacted_secrets, &sensitive_paths_, read_only_session()},
                 piece, type);
  if (type == DUCKDB_V2_STATEMENT_TYPE_DETACH) {
    for (const Token& token : piece.tokens) {
      if (token.Value() == kSystemCatalog) {
        throw Error(ErrorCode::kPermissionDenied,
                    std::string("Cannot DETACH ") + kSystemCatalog + ": it is the server's system catalog", "42501");
      }
    }
  }
  // What runs decides what is a write (EXPLAIN ANALYZE INSERT ... inserts).
  const DUCKDB_V2_STATEMENT_TYPE executed = ExecutedType(connection(), piece, type);
  for (const auto& managed : ManagedCatalogs()) GuardManagedCatalog(piece, executed, managed);
  // catalog_access rules (per-catalog permissions) are access control's to
  // enforce, on each plan (rules-only access control, or under RBAC, where they grant
  // nothing).
  // PIVOT without an IN list runs as a group (a temporary enum of the values, then the
  // query): it reads, and the enum is the session's own.
  const bool pivot = executed == DUCKDB_V2_STATEMENT_TYPE_MULTI && !piece.tokens.empty() &&
                     (piece.tokens[0].IsWord("PIVOT") || piece.tokens[0].IsWord("UNPIVOT"));
  if (principal_.role == "readonly" && !ReadOnlySessionMayRun(connection(), piece, executed) && !pivot) {
    throw Error(ErrorCode::kPermissionDenied,
                "User '" + principal_.name + "' has a readonly session and cannot run statements that modify state.",
                "42501");
  }
  return type;
}

std::vector<Session::ManagedCatalog> Session::ManagedCatalogs() const {
  std::vector<ManagedCatalog> out;
  if (runtime_.instrumentation != nullptr) out.push_back({runtime_.instrumentation->catalog(), "instrumentation"});
  if (runtime_.catalog_log != nullptr) out.push_back({runtime_.catalog_log->catalog(), "log"});
  return out;
}

// The instrumentation and log catalogs belong to the server: only admins may read them,
// nobody may change them, detach them, make them current or put them on the search path.
// Without the statement's catalogs (the v2 C API doesn't expose them) the check reads
// the tokens: a statement naming the catalog is checked, and as it can be neither
// current nor on the search path, an unqualified name can't reach it.
void Session::GuardManagedCatalog(const Piece& piece, DUCKDB_V2_STATEMENT_TYPE type,
                                  const ManagedCatalog& managed) const {
  const std::string& catalog = managed.name;
  const std::string what = "the " + managed.label + " catalog '" + catalog + "'";
  std::string lowered = catalog;
  std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char c) { return std::tolower(c); });
  bool named = false;
  for (const Token& token : piece.tokens) {
    const bool text = token.Is(DUCKDB_V2_TOKEN_TYPE_STRING_LITERAL);
    if (token.Value() == lowered || (text && token.Value().find(catalog) != std::string::npos)) named = true;
  }
  if (!named) return;
  if (!admin()) {
    throw Error(ErrorCode::kPermissionDenied, "Access denied: Only administrators can read " + what + ".", "42501");
  }
  if (type == DUCKDB_V2_STATEMENT_TYPE_DETACH) {
    throw Error(ErrorCode::kPermissionDenied, "Cannot DETACH " + what + ".", "42501");
  }
  const auto& t = piece.tokens;
  const bool use = !t.empty() && t[0].IsWord("USE");
  const bool search_path = !t.empty() && (t[0].IsWord("SET") || t[0].IsWord("PRAGMA")) &&
                           std::any_of(t.begin(), t.end(), [](const Token& x) { return x.Value() == "search_path"; });
  if (use || search_path || !ReadOnlyStatement(type)) {
    throw Error(ErrorCode::kPermissionDenied, "Cannot modify " + what + ": it is read-only (Access denied).",
                "42501");
  }
}

// The target as the ingest's SQL resolves it: its catalog, or with none the session's
// current one; with no catalog, a schema name can also name a catalog (DuckDB resolves
// "x"."t" as catalog x when the current catalog has no schema x).
void Session::RefuseIngestIntoManagedCatalog(const chargewire::IngestTarget& target) const {
  if (target.temporary) return;  // the session's own temporary catalog
  const auto lower = [](std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
    return text;
  };
  std::vector<std::string> named = {
      lower(target.catalog.empty() ? authz::CurrentCatalog(connection()) : target.catalog)};
  if (target.catalog.empty() && !target.schema.empty()) named.push_back(lower(target.schema));
  for (const auto& managed : ManagedCatalogs()) {
    if (std::find(named.begin(), named.end(), lower(managed.name)) == named.end()) continue;
    throw Error(
        ErrorCode::kPermissionDenied,
        "Cannot modify the " + managed.label + " catalog '" + managed.name + "': it is read-only (Access denied).",
        "42501");
  }
}

chargewire::StatementOutcome Session::RunCommand(const Piece& piece) {
  // (A session that asked for SYSTEM ADMIN and no longer acts as one runs nothing until
  // RESET ROLE, these commands included.)
  if (guard_) guard_->RefuseIfSystemAdminLost();
  if (auto setting = ParseSettingCommand(piece)) {
    ApplySetting(*this, *setting);
    if (guard_) {
      guard_->AuditAdministrativeCommand(
          std::string(setting->reset ? "RESET" : "SET") +
              (setting->scope == SettingCommand::Scope::kGlobal ? " GLOBAL" : "") + " hardcharger." + setting->name);
    }
    return {};
  }
  const std::string target = ParseKillSession(piece).value_or("");
  if (read_only_session()) throw chargewire_duckdb::ReadOnlyRefusal("KILL SESSION");
  if (!admin()) {
    throw Error(ErrorCode::kPermissionDenied, "Only admin users can execute KILL SESSION", "42501");
  }
  // A restricted administrator (an admin token with catalog_access rules) sees only its
  // own session, so it has no other session to name; killing is for the unrestricted
  // administrator.
  if (!full_admin()) {
    throw Error(ErrorCode::kPermissionDenied,
                "KILL SESSION needs an administrator without catalog_access rules", "42501");
  }
  if (target.empty()) {
    throw Error(ErrorCode::kSqlError, "KILL SESSION needs a session id: KILL SESSION '<session id>' (HARDCHARGER_CURRENT_SESSION(), hardcharger_sessions())", "42601");
  }
  std::string wanted = target;
  std::transform(wanted.begin(), wanted.end(), wanted.begin(), [](unsigned char c) { return std::tolower(c); });
  switch (runtime_.sessions.Find(wanted, *this)) {
    case SessionRegistry::Lookup::kOwnSession:
      // 55000 (object not in prerequisite state): the session exists, it just can't be the
      // one asking. (It was 42P01, undefined table, which named the wrong problem.)
      throw Error(ErrorCode::kSqlError, "A session can't kill itself; disconnect (or close the connection) instead.",
                  "55000");
    case SessionRegistry::Lookup::kNotFound:
    case SessionRegistry::Lookup::kHidden:  // (an unrestricted administrator sees every session)
      throw Error(ErrorCode::kSqlError, "Session '" + target + "' not found", "42704");
    case SessionRegistry::Lookup::kVisible:
      break;
  }
  // Everything hardcharger_cancel() does (one implementation), then the end: the session's
  // requests get session_ended (killed), and once its work has stopped it is torn down.
  CancelSessionWork(runtime_, wanted, chargewire::SessionCancelReason::kKilled);
  if (runtime_.sessions.Kill(wanted, *this) != SessionRegistry::KillResult::kKilled) {
    throw Error(ErrorCode::kSqlError, "Session '" + target + "' not found", "42704");  // it closed meanwhile
  }
  if (runtime_.server != nullptr) runtime_.server->EndSession(wanted, KilledError());
  Log(LogLevel::kInfo, "KILL SESSION", {{"target", wanted}, {"user", principal_.name}, {"session_id", id_}});
  if (guard_) guard_->AuditAdministrativeCommand("KILL SESSION", {{"target_session", wanted}});
  return {};
}

std::string Session::TrackedText::Error(std::string_view error) const {
  if (!bound) return RedactError(error, *statement);
  std::lock_guard lock(bound->mutex);
  if (bound->overflow) return "[REDACTED: error of a statement with more bound credential values than can be listed]";
  return RedactError(error, *statement, bound->values);
}

Session::TrackedText Session::TextOf(std::shared_ptr<const MaskedSql> request, std::size_t statement,
                                     std::string_view piece) {
  TrackedText text;
  // A request of several statements carries each one's reading, in order; if DuckDB's two
  // tokenizations of the request ever count its statements differently, the piece is read
  // on its own.
  if (request->statements.empty() && statement == 0) {
    text.statement = request.get();
  } else if (statement < request->statements.size() && request->statements.size() == text_pieces_) {
    text.statement = &request->statements[statement];
  } else {
    request = std::make_shared<const MaskedSql>(MaskSql(piece));
    text.statement = request.get();
  }
  text.request = std::move(request);
  return text;
}

chargewire::StatementOutcome Session::Track(StatementKind kind, const TrackedText& text, const ExecutionIds& ids,
                                         const std::function<chargewire::StatementOutcome()>& work) {
  // A profile holds the statement's text and its constants: none where a value was hidden.
  const bool credentials = text.statement->credentials || text.statement->unreadable.has_value();
  const std::string& logged = text.logged.empty() ? text.statement->text : text.logged;
  const auto started = std::chrono::steady_clock::now();
  // What a cancel's log line counts from: the submission, when the SDK said when that was.
  const auto submitted = request_submitted_ == std::chrono::steady_clock::time_point{} ? started : request_submitted_;
  Instrumentation* const instrumentation = ids.statement.empty() ? nullptr : runtime_.instrumentation;
  ExecutionRecord record;
  record.execution_id = ids.execution;
  record.statement_id = ids.statement;
  if (instrumentation) {
    record.session_id = id_;
    record.username = principal_.name;
    record.sql = logged;
    record.query_tag = StatementQueryTag();
  }
  LogFields id_fields = {{"statement_id", ids.execution}};
  if (ids.prepared) id_fields.push_back({"prepared_id", ids.statement});
  // What hardcharger_active_connections() shows, from the moment it waits in the queue.
  std::string abbreviated = logged;
  std::string statement_text = text.shown.empty() ? abbreviated : text.shown;
  AdmissionSlot slot;
  AdmissionController& queue = runtime_.admission;
  if (queue.Limit() > 0) {
    const auto mine = settings();
    // Admins skip the queue unless they asked not to; nobody else can skip it.
    const bool bypass = admin() && mine.bypass_queue.value_or(runtime_.config.admin_bypass_queue_default);
    if (bypass) runtime_.metrics.CountQueueBypass();
    if (!bypass && instrumentation != nullptr) {
      // Recorded while it waits ('queued'), so a monitor sees what is queued.
      record.enqueue_time = record.start = std::chrono::system_clock::now();
      instrumentation->ExecutionQueued(record);
    }
    if (!bypass) {
      MutexLock lock(activity_mutex_);
      activity_.queued_since_us = NowMicros();
      activity_.statement = statement_text;
    }
    struct Unqueued {
      Session& session;
      ~Unqueued() {
        MutexLock lock(session.activity_mutex_);
        session.activity_.queued_since_us = 0;
        if (session.running_ <= 0) session.activity_.statement.clear();
      }
    };
    try {
      Unqueued unqueued{*this};
      slot = queue.Acquire(!bypass, mine.max_queue_wait.value_or(queue.DefaultMaxQueueWaitSeconds()),
                           [this] { return killed_.load() || interrupted_.load(); }, std::chrono::milliseconds(100));
    } catch (const AdmissionController::Refused& refused) {
      runtime_.metrics.CountQueueRejected();
      const bool cancelled = killed_ || refused.reason == AdmissionController::Refusal::kAborted;
      if (cancelled) {
        std::string reason = cancel_reason();
        if (reason.empty() && killed_) reason = chargewire::reason::kKilled;
        if (!reason.empty()) LogCancelled(*this, id_fields, reason, submitted);
      }
      if (record.enqueue_time) {
        record.end = record.cursor_close = std::chrono::system_clock::now();
        record.status = cancelled ? "cancelled" : "error";
        record.error = cancelled ? "cancelled while queued" : refused.message;
        if (cancelled) {
          record.cancel_reason = cancel_reason();
          if (record.cancel_reason == "timeout") record.cancel_reason = "queue_timeout";
        }
        else if (refused.reason == AdmissionController::Refusal::kWaitedTooLong) {
          record.status = "timeout";
          record.cancel_reason = "queue_timeout";
        }
        instrumentation->ExecutionFinished(record);
      }
      if (killed_) throw KilledError();
      if (cancelled) {
        throw Error(ErrorCode::kStatementCancelled, "INTERRUPT Error: the statement was cancelled while queued",
                    "57014");
      }
      throw Error(ErrorCode::kRateLimited, refused.message);
    }
    runtime_.metrics.ObserveQueueWait(
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
  }

  running_++;
  {
    MutexLock lock(activity_mutex_);
    activity_.statement = std::move(statement_text);
    activity_.statement_started_us = NowMicros();
  }
  // The execution clock starts when it leaves the queue.
  if (instrumentation != nullptr) record.start = std::chrono::system_clock::now();
  std::string profile;
  if (instrumentation != nullptr) profile = PrepareProfile(record.execution_id, !credentials);
  auto execution = std::make_shared<Execution>(*this, kind, std::move(abbreviated), std::move(slot), started,
                                               submitted, std::move(record), instrumentation != nullptr, id_fields,
                                               std::move(profile));
  chargewire::StatementOutcome outcome;
  try {
    outcome = work();
  } catch (const Error& error) {
    const std::string_view error_class = ClassifyStatementError(error.what());
    const std::string logged_error = text.Error(error.what());
    execution->End(error.code() == ErrorCode::kStatementCancelled ? "cancelled" : "error", error_class, logged_error);
    LogFailed(id_fields, logged, logged_error);
    if (killed_) throw KilledError();
    if (read_only_function_refused_.exchange(false)) {
      throw chargewire_duckdb::ReadOnlyRefusal("a Hardcharger administrative function");
    }
    throw;
  }
  execution->Produced();
  if (outcome.rows) {
    // A statement can fail after its first rows: the client sees the result stream end
    // early and the statement's error in its document; the log and the record say why.
    outcome.rows = std::make_shared<TrackedReader>(
        std::move(outcome.rows), std::move(execution),
        [text](std::string_view error) { return text.Error(error); },
        [this, id_fields, logged](const std::string& error) { LogFailed(id_fields, logged, error); },
        [this](const arrow::Status& status) {
      if (killed_) throw KilledError();
      if (read_only_function_refused_.exchange(false)) {
        throw chargewire_duckdb::ReadOnlyRefusal("a Hardcharger administrative function");
      }
      if (interrupted_ && ClassifyStatementError(status.message()) == "cancelled") {
        throw Error(ErrorCode::kStatementCancelled, status.message(), "57014");
      }
      // A refusal raised while the rows are read (a function's, such as hardcharger_cancel()
      // naming someone else's session) is the permission_denied it is, not an execution error.
      if (status.message().starts_with("Permission Error: ")) {
        throw Error(ErrorCode::kPermissionDenied, status.message(), "42501");
      }
    });
  } else {
    execution->End("ok", "", "");
  }
  return outcome;
}

void Session::LogFailed(const LogFields& id_fields, std::string_view logged_sql, const std::string& logged_error) {
  LogFields fields = {{"session_id", id_}, {"user", principal_.name}};
  fields.insert(fields.end(), id_fields.begin(), id_fields.end());
  fields.insert(fields.end(), {{"kind", "sql"}, {"status", "error"}, {"error", logged_error}, {"sql", std::string(logged_sql)}});
  LogQuery(LogLevel::kInfo, "statement failed", fields);
}

chargewire::StatementOutcome Session::Execute(std::string_view sql, const json::value& parameters) {
  CheckAlive();
  SessionScope scope(this);
  BeginStatement();
  if (sql.find('\0') != std::string_view::npos) {
    throw Error(ErrorCode::kSqlError, "SQL text must not contain a NUL byte", "22021");
  }
  // The request's text is read once, here, for every sink of it (the log, instrumentation,
  // the monitoring functions, the audit record): what each may show, and the values none may.
  const auto masked = MaskedOf(sql);
  const MaskedSqlScope masking(sql, masked);
  if (!rbac_) RefuseAccessControlStatement(sql);
  const bool has_parameters = !parameters.is_null();
  // A session signed in with a temporary password runs only the statement that changes it.
  if (guard_) guard_->RefuseUntilPasswordChanged("this statement", sql);
  // What the request binds to a masked placeholder is a credential as the literal would be.
  std::shared_ptr<BoundSecrets> bound;
  if (has_parameters) {
    bound = std::make_shared<BoundSecrets>();
    CollectBound(*masked, parameters, *bound);
  }
  auto tracked = [&](std::size_t statement, std::string_view piece) {
    TrackedText text = TextOf(masked, statement, piece);
    text.bound = bound;
    return text;
  };
  // The statement's Chargewire id (q_...): its sql_statements row, and its execution's.
  const std::string statement_id = RequestStatementId();
  // An access-control statement (GRANT, CREATE USER, ...) is the guard's, text and all:
  // it runs one at a time, and the guard refuses anything riding along.
  if (rbac_ && authz::LooksLikeAccessControlStatement(sql)) {
    RefuseStoreChangeWhenReadonly(principal_, sql);
    if (runtime_.instrumentation != nullptr) {
      runtime_.instrumentation->StatementCreated(*this, statement_id, Abbreviate(sql), "statement", true, "");
    }
    if (runtime_.config.print_queries) {
      LogQuery(LogLevel::kInfo, "statement",
               {{"session_id", id_}, {"user", principal_.name}, {"role", principal_.role},
                {"statement_id", statement_id}, {"kind", "sql"}, {"is_internal", "false"}, {"sql", Abbreviate(sql)}});
    }
    // Its audit records say which statement they are about.
    struct RequestId {
      authz::SessionGuard* guard;
      ~RequestId() {
        if (guard) guard->SetRequestId({});
      }
    } request_id{guard_.get()};
    if (guard_) guard_->SetRequestId(statement_id);
    text_pieces_ = 1;
    return Track(StatementKind::kOther, tracked(0, sql), {.statement = statement_id, .execution = statement_id}, [&] {
      return Guarded(sql, has_parameters, [&] { return DuckDBSession::Execute(sql, parameters); }, parameters);
    });
  }
  const auto pieces = SplitStatements(connection(), sql);
  if (pieces.empty()) {
    return Guarded(sql, has_parameters, [&] { return DuckDBSession::Execute(sql, parameters); }, parameters);
  }
  text_pieces_ = pieces.size();

  // Check every statement of a batch before running any of them, so a refused one
  // never leaves the others half-done.
  struct Step {
    const Piece* piece;
    DUCKDB_V2_STATEMENT_TYPE type = DUCKDB_V2_STATEMENT_TYPE_INVALID;
    bool command = false;
  };
  std::vector<Step> steps;
  try {
    for (const Piece& piece : pieces) {
      Step step{&piece};
      step.command = ParseSettingCommand(piece).has_value() || ParseKillSession(piece).has_value();
      if (auto setting = ParseSettingCommand(piece)) CheckReadOnlySetting(*this, *setting);
      if (read_only_session() && ParseKillSession(piece)) {
        throw chargewire_duckdb::ReadOnlyRefusal("KILL SESSION");
      }
      if (!step.command && rbac_ && authz::LooksLikeAccessControlStatement(piece.text)) {
        // As DuckDB sees the batch: one it can't parse fails as the syntax error it is;
        // one it would take for something else (SHOW GRANTS, RESET ROLE) is refused.
        StatementType(connection(), piece.text);
        throw Error(ErrorCode::kSqlError,
                    "Hardcharger access control: access-control statements run on their own, "
                    "not in a batch with other statements",
                    "42601");
      }
      if (!step.command) step.type = Authorize(piece);
      steps.push_back(step);
    }
  } catch (const Error& error) {
    // Refused or unparseable: a failed statement all the same, for metrics and the record.
    runtime_.metrics.RecordStatement(StatementKind::kOther, "error", ClassifyStatementError(error.what()), 0);
    if (runtime_.instrumentation != nullptr) {
      runtime_.instrumentation->StatementCreated(*this, statement_id, Abbreviate(sql), "statement", false,
                                                 LoggableError(sql, error.what()));
    }
    throw;
  }
  if (runtime_.instrumentation != nullptr) {
    runtime_.instrumentation->StatementCreated(*this, statement_id, Abbreviate(sql), "statement", true, "");
  }
  if (runtime_.config.print_queries) {
    LogQuery(LogLevel::kInfo, "statement",
          {{"session_id", id_}, {"user", principal_.name}, {"role", principal_.role}, {"statement_id", statement_id},
           {"kind", "sql"}, {"is_internal", "false"}, {"sql", Abbreviate(sql)}});
  }

  // One statement: its execution has the statement's id. Several: each is numbered by
  // its place in the script (q_....1, q_....2, ...), commands included.
  if (steps.size() == 1 && !steps[0].command) {
    auto outcome = Track(ClassifyStatement(steps[0].type), tracked(0, sql), {.statement = statement_id, .execution = statement_id}, [&] {
      return Guarded(sql, has_parameters, [&] { return DuckDBSession::Execute(sql, parameters); }, parameters);
    });
    return outcome;
  }
  if (!parameters.is_null() && steps.size() > 1) {
    throw Error(ErrorCode::kSqlError, "bind parameters need a single SQL statement");
  }
  chargewire::StatementOutcome outcome;
  for (std::size_t i = 0; i < steps.size(); i++) {
    const Step& step = steps[i];
    if (step.command) {
      outcome = RunCommand(*step.piece);
    } else {
      const std::string_view text = step.piece->text;
      outcome = Track(step.type == DUCKDB_V2_STATEMENT_TYPE_TRANSACTION ? StatementKind::kOther
                                                                       : ClassifyStatement(step.type),
                      tracked(i, text), {.statement = statement_id, .execution = statement_id + "." + std::to_string(i + 1)}, [&] {
                        return Guarded(text, has_parameters,
                                       [&] { return DuckDBSession::Execute(text, parameters); });
                      });
    }
    if (i + 1 < steps.size() && outcome.rows) {
      // Every statement but the last runs to its end; its rows are not returned.
      for (;;) {
        auto next = outcome.rows->Next();
        if (!next.ok()) throw Error(ErrorCode::kExecutionError, next.status().message());
        if (*next == nullptr) break;
      }
      outcome.rows.reset();
    }
  }
  return outcome;
}

std::unique_ptr<chargewire::PreparedStatement> Session::Prepare(std::string_view sql) {
  CheckAlive();
  if (guard_) guard_->RefuseUntilPasswordChanged("preparing a statement", std::nullopt);
  SessionScope scope(this);
  read_only_function_refused_ = false;
  if (sql.find('\0') != std::string_view::npos) {
    throw Error(ErrorCode::kSqlError, "SQL text must not contain a NUL byte", "22021");
  }
  const auto masked = MaskedOf(sql);
  const MaskedSqlScope masking(sql, masked);
  const auto pieces = SplitStatements(connection(), sql);
  // The prepared statement's Chargewire id (p_...), what its record and log lines carry.
  const std::string prepared_id = RequestStatementId();
  auto record = [&](bool accepted, std::string_view error) {
    if (runtime_.instrumentation != nullptr) {
      runtime_.instrumentation->StatementCreated(*this, prepared_id, Abbreviate(sql), "prepared", accepted, error);
    }
  };
  std::unique_ptr<chargewire::PreparedStatement> prepared;
  try {
    if (!rbac_) RefuseAccessControlStatement(sql);
    const bool access_control = rbac_ && authz::LooksLikeAccessControlStatement(sql);
    if (access_control) RefuseStoreChangeWhenReadonly(principal_, sql);
    if (pieces.size() == 1 && !access_control) {
      if (ParseSettingCommand(pieces[0]) || ParseKillSession(pieces[0])) {
        throw Error(ErrorCode::kSqlError, "SET hardcharger.* and KILL SESSION can't be prepared; run them directly");
      }
      Authorize(pieces[0]);
    }
    if (runtime_.config.print_queries) {
      LogQuery(LogLevel::kInfo, "prepare",
               {{"session_id", id_}, {"user", principal_.name}, {"prepared_id", prepared_id}, {"kind", "sql"},
                {"is_internal", "false"}, {"sql", Abbreviate(sql)}});
    }
    prepared = guard_ ? guard_->Prepare(sql, [&] { return DuckDBSession::Prepare(sql); })
                      : DuckDBSession::Prepare(sql);
  } catch (const Error& error) {
    record(false, LoggableError(sql, error.what()));
    if (read_only_function_refused_.exchange(false)) {
      throw chargewire_duckdb::ReadOnlyRefusal("a Hardcharger administrative function");
    }
    throw;
  }
  record(true, "");
  return std::make_unique<LoggedPrepared>(std::move(prepared), prepared_id, masked);
}

chargewire::StatementOutcome Session::ExecutePrepared(chargewire::PreparedStatement& statement,
                                                   const chargewire::Parameters& parameters) {
  CheckAlive();
  if (guard_) guard_->RefuseUntilPasswordChanged("a prepared statement", std::nullopt);
  SessionScope scope(this);
  BeginStatement();
  auto& prepared = dynamic_cast<LoggedPrepared&>(statement);
  // The execution's log line and record name the prepared statement; the monitoring
  // functions show its text, and its error is redacted as the text's would be, with what
  // this execution binds to its masked placeholders (JSON values, or Arrow rows as they
  // are read).
  TrackedText text;
  text.request = prepared.masked;
  text.statement = prepared.masked.get();
  text.logged = "(prepared statement)";
  text.shown = prepared.masked->text;
  text.bound = std::make_shared<BoundSecrets>();
  CollectBound(*prepared.masked, parameters.json, *text.bound);
  chargewire::Parameters bound_parameters = parameters;
  if (bound_parameters.rows != nullptr) {
    bound_parameters.rows = std::make_shared<BoundRows>(parameters.rows, prepared.masked, text.bound);
  }
  // Each execution is its request's statement (q_...), of the prepared statement (p_...).
  return Track(StatementKind::kOther, text,
               {.statement = prepared.id,
                .execution = RequestStatementId(),
                .prepared = true},
               [&] {
                 if (!guard_) return DuckDBSession::ExecutePrepared(*prepared.inner, bound_parameters);
                 const bool has_parameters = parameters.rows != nullptr || !parameters.json.is_null();
                 return guard_->ExecutePrepared(*prepared.inner, has_parameters, [&](chargewire::PreparedStatement& inner) {
                   return DuckDBSession::ExecutePrepared(inner, bound_parameters);
                 }, parameters.json);
               });
}

int64_t Session::Ingest(const chargewire::IngestTarget& target, std::shared_ptr<arrow::RecordBatchReader> rows) {
  CheckAlive();
  if (guard_) guard_->RefuseUntilPasswordChanged("an ingest", std::nullopt);
  SessionScope scope(this);
  RefuseIngestIntoManagedCatalog(target);
  if (principal_.role == "readonly") {
    throw Error(ErrorCode::kPermissionDenied,
                "User '" + principal_.name + "' has a readonly session and cannot ingest data.", "42501");
  }
  const LogFields where = {{"session_id", id_},       {"user", principal_.name},  {"kind", "ingest"},
                           {"catalog", target.catalog}, {"schema", target.schema}, {"table", target.table}};
  auto with = [&](LogFields extra) {
    LogFields fields = where;
    fields.insert(fields.end(), extra.begin(), extra.end());
    return fields;
  };
  const auto started = std::chrono::steady_clock::now();
  if (runtime_.config.print_queries) {
    LogQuery(LogLevel::kInfo, "ingest", with({{"status", "attempt"}}));
  }
  BeginStatement();
  {
    MutexLock lock(activity_mutex_);
    std::string into;
    for (const std::string* part : {&target.catalog, &target.schema}) {
      if (!part->empty()) into += SqlIdentifier(*part) + ".";
    }
    activity_.statement = "(bulk ingest into " + into + SqlIdentifier(target.table) + ")";
    activity_.statement_started_us = NowMicros();
    activity_.ingesting = true;
  }
  struct Ingested {
    Session& session;
    ~Ingested() {
      MutexLock lock(session.activity_mutex_);
      session.activity_.ingesting = false;
      if (session.running_ <= 0) {
        session.activity_.statement.clear();
        session.activity_.statement_started_us = 0;
      }
    }
  } ingested_scope{*this};
  // Under access control: one INSERT or CREATE TABLE AS on this session's connection,
  // checked like any other.
  const int64_t ingested =
      guard_ ? guard_->Ingest(target, [&] { return DuckDBSession::Ingest(target, std::move(rows)); })
             : DuckDBSession::Ingest(target, std::move(rows));
  if (runtime_.config.print_queries) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
    LogQuery(LogLevel::kInfo, "ingest",
          with({{"status", "success"}, {"rows_ingested", std::to_string(ingested)},
                {"duration_ms", std::to_string(ms.count())}}));
  }
  return ingested;
}

std::shared_ptr<arrow::RecordBatchReader> Session::Metadata(chargewire::MetadataKind kind,
                                                            const chargewire::MetadataFilter& filter) {
  CheckAlive();
  if (guard_) guard_->RefuseUntilPasswordChanged("a metadata request", std::nullopt);
  SessionScope scope(this);
  if (runtime_.config.print_queries) {
    // Metadata requests run SQL of the server's own: logged only at DEBUG.
    LogQuery(LogLevel::kDebug, "metadata",
             {{"session_id", id_}, {"user", principal_.name}, {"kind", "sql"}, {"is_internal", "true"},
              {"metadata", std::to_string(static_cast<int>(kind))}});
  }
  auto rows = guard_ ? guard_->Metadata(
                          kind, filter,
                          [&](const chargewire::MetadataFilter& narrowed) { return DuckDBSession::Metadata(kind, narrowed); },
                          [&](std::shared_ptr<arrow::RecordBatchReader> tables) {
                            return TablesWithSchemas(std::move(tables));
                          })
                     : DuckDBSession::Metadata(kind, filter);
  // The server's own catalogs are invisible to non-admins in the catalog, schema and
  // table lists (their first column is the catalog).
  const bool listing = kind == chargewire::MetadataKind::kCatalogs || kind == chargewire::MetadataKind::kDbSchemas ||
                       kind == chargewire::MetadataKind::kTables;
  const auto managed = ManagedCatalogs();
  if (admin() || managed.empty() || !listing) return rows;
  std::vector<std::string> hidden;
  for (const auto& catalog : managed) hidden.push_back(catalog.name);
  return WithoutCatalogs(std::move(rows), hidden);
}

bool Session::HeldUntilPasswordChanged() const {
  return guard_ && guard_->HeldUntilPasswordChanged().must_change();
}

void Session::RefuseOptionsUntilPasswordChanged() const {
  try {
    if (guard_) guard_->RefuseUntilPasswordChanged("the session's options", std::nullopt);
  } catch (const chargewire::Error&) {
    // Audited; the session opens without them.
  }
}

void Session::OpeningIngest(const chargewire::IngestTarget& target) {
  CheckAlive();
  if (guard_) guard_->RefuseUntilPasswordChanged("an ingest", std::nullopt);
  RefuseIngestIntoManagedCatalog(target);
}

chargewire::OptionErrors Session::SetOptions(const json::object& options) {
  CheckAlive();
  if (guard_) guard_->RefuseUntilPasswordChanged("changing the session's options", std::nullopt);
  SessionScope scope(this);
  if (const auto* catalog = options.if_contains("catalog"); catalog && catalog->is_string()) {
    for (const auto& managed : ManagedCatalogs()) {
      if (catalog->as_string() != managed.name) continue;
      json::object rest = options;
      rest.erase("catalog");
      auto errors = DuckDBSession::SetOptions(rest);
      errors.emplace("catalog", Error(ErrorCode::kPermissionDenied,
                                      "the " + managed.label + " catalog can't be the session's catalog (read access "
                                      "to catalog '" + managed.name + "' is for administrators querying it by name)"));
      return errors;
    }
  }
  auto errors = DuckDBSession::SetOptions(options);
  if (const auto* tag = options.if_contains("session_tag"); tag != nullptr && !errors.contains("session_tag")) {
    MutexLock lock(activity_mutex_);
    activity_.session_tag_option = tag->is_null() ? std::string() : json::serialize(*tag);
  }
  if (guard_) {
    // A restricted user's {"catalog": "other_tenants_db"} says no more than a missing
    // catalog would: mask only an error that names a catalog it may not see, and keep
    // every other error (unknown option, bad value) as the SDK reported it.
    for (auto& [name, error] : errors) {
      const Error hidden = guard_->ForTenant(error);
      if (std::string_view(hidden.what()) != std::string_view(error.what())) {
        error = Error(ErrorCode::kInvalidOptionValue, hidden.what(), hidden.sqlstate());
      }
    }
  }
  return errors;
}

json::object Session::Options() {
  CheckAlive();
  return DuckDBSession::Options();
}

void Session::Commit() {
  CheckAlive();
  DuckDBSession::Commit();
}

void Session::Rollback() {
  CheckAlive();
  DuckDBSession::Rollback();
}

// The SDK's DuckDB session follows the transaction statements that ran and asks DuckDB
// whether an open transaction is aborted (DuckDB forgives a syntax error, not a missing
// table); the SDK reads this after every call that ran work in the session, for the
// session document (Chargewire §5.2), and the metrics read the copy kept here.
chargewire::TransactionState Session::Transaction() {
  const chargewire::TransactionState state = DuckDBSession::Transaction();
  transaction_ = state;
  return state;
}

}  // namespace hardcharger
