#include "engine.hpp"
#include "local_cluster.hpp"
#include "exchange_stage.hpp"

#include "cluster.hpp"
#include "stage_failure.hpp"
#include "cluster_ndv.hpp"
#include "cluster_runtime_filter.hpp"
#include <arrow/api.h>
#include <thread>
#include <boost/json.hpp>

#include "cluster_objects.hpp"
#include "cluster_transaction.hpp"
#include "cluster_placement.hpp"
#include "tokens.hpp"
#include "cluster_planner.hpp"
#include "cluster_runtime_filter.hpp"
#include "write_orphans.hpp"
#include "sql_text.hpp"

#include <arrow/array.h>
#include <arrow/record_batch.h>
#include <arrow/scalar.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <random>
#include <regex>
#include <map>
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
#include "exchange_net.hpp"
#include <openssl/crypto.h>
#include <openssl/rand.h>

namespace hardcharger {

namespace {
// Twelve hex digits from the system's randomness: a stage id prefix no statement shares.
std::string RandomStagePrefix() {
  std::random_device random;
  char text[13];
  std::snprintf(text, sizeof(text), "%06x%06x", random() & 0xffffff, random() & 0xffffff);
  return std::string("st-") + text;
}
}  // namespace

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

// A statement too big to race (it reads more than hardcharger.race_max_rows rows) is planned
// across the nodes, unless the placement estimates one node at under the cluster plan's cost
// divided by this: the estimate must be clear, since nothing measures it.
constexpr double kTooBigOneNodeMargin = 2.0;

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
  for (const auto& [name, value] : config.duckdb) {
    if (name != "memory_limit") options.instance_options.emplace_back(name, value);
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
                 std::shared_ptr<const MaskedSql> masked, DUCKDB_V2_STATEMENT_TYPE type)
      : inner(std::move(inner)), id(std::move(id)), masked(std::move(masked)), type(type) {}
  std::shared_ptr<arrow::Schema> ParameterSchema() override { return inner->ParameterSchema(); }
  std::shared_ptr<arrow::Schema> ResultSchema() override { return inner->ResultSchema(); }
  std::optional<bool> ReturnsRows() override { return inner->ReturnsRows(); }

  const std::unique_ptr<chargewire::PreparedStatement> inner;
  const std::string id;
  const std::shared_ptr<const MaskedSql> masked;
  const DUCKDB_V2_STATEMENT_TYPE type;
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
  Execution(Session& session, StatementKind kind, std::string sql, AdmissionSlot slot, std::shared_ptr<void> cluster_slot,
            std::chrono::steady_clock::time_point started, std::chrono::steady_clock::time_point submitted,
            ExecutionRecord record, bool recorded, LogFields ids, std::string profile)
      : session_(session),
        kind_(kind),
        sql_(std::move(sql)),
        slot_(std::move(slot)),
        cluster_slot_(std::move(cluster_slot)),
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

  std::stop_source fragment_cancellation;
  // Charged only after a worker answers 202. Replanning or retrying a stage
  // on this execution must not restart the statement's wait budget.
  AdmissionWait::Clock::duration admission_elapsed{};

  // The engine has the outcome (rows to read, or the update done).
  void Produced() {
    std::lock_guard lock(distribution_mutex_);
    record_.end = std::chrono::system_clock::now();
    if (auto* instrumentation = Instr()) instrumentation->ExecutionProgress(record_);
  }
  void Batch(int64_t rows) {
    std::lock_guard lock(distribution_mutex_);
    if (!record_.fetch_start) record_.fetch_start = std::chrono::system_clock::now();
    record_.rows += rows;
    if (auto* instrumentation = Instr()) instrumentation->ExecutionProgress(record_);
  }
  // status: ok, error or cancelled.
  void End(std::string_view status, std::string_view error_class, std::string_view error) {
    // Consumers can reach EOF before the producers return their statement IDs.
    // Keep this execution alive and allow producer callbacks to publish before we report success.
    // (A stage that feeds an exchange nothing reads any more, under a LIMIT say, is stopped.)
    if (status == "ok") JoinExchangeProducers(std::chrono::milliseconds(200));
    std::lock_guard lock(distribution_mutex_);
    if (ended_) return;
    ended_ = true;
    if (auto part = parts_.find(""); part != parts_.end() && part->second.if_contains("plan") && part->second.at("plan") == "pass_through") {
      FragmentProgress("", session_.runtime().cluster->options().node_name, {{"state", status == "ok" ? "succeeded" : status == "cancelled" ? "cancelled" : "failed"}});
    }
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
  // The statement's distribution document (SetDistribution), empty for one that ran here.
  std::string Distribution() {
    std::lock_guard lock(distribution_mutex_);
    return record_.distribution;
  }
  // Whether `statement_id` names this execution: the submitted statement's id, or the
  // execution's own (q_... or q_....N for a step of a batch).
  bool Is(std::string_view statement_id) const { return record_.statement_id == statement_id || record_.execution_id == statement_id; }
  // A distributed statement's fragments by node, as they stand (hardcharger_cluster_fragments).
  void SetDistribution(std::string json) {
    std::lock_guard lock(distribution_mutex_);
    if (!json.empty() && !internal_sql_.empty()) {
      auto document = boost::json::parse(json);
      PublishDistribution(document.as_object());
    } else {
      StoreDistribution(std::move(json));
    }
  }
  // Under distribution_mutex_. A worker update already has the document in
  // memory. Attach the coordinator SQL before serializing it, not by parsing
  // and serializing the entire set of fragments a second time.
  void PublishDistribution(boost::json::object& document) {
    if (!internal_sql_.empty()) document["internal_sql"] = internal_sql_;
    if (internal_sql_omitted_) document["internal_sql_omitted"] = internal_sql_omitted_;
    StoreDistribution(boost::json::serialize(document));
  }
  void StoreDistribution(std::string json) {
    session_.RememberDistribution(record_.statement_id, record_.execution_id, json);
    record_.distribution = std::move(json);
    if (!closed_) if (auto* instrumentation = Instr()) instrumentation->ExecutionProgress(record_);
  }
  void AdmissionProgress(const std::string& node, int slots, const AdmissionBlock& blocked) {
    std::lock_guard lock(distribution_mutex_);
    if (!before_wait_) before_wait_.emplace(record_.status, record_.distribution);
    auto document = before_wait_->second.empty() ? json::object{} : json::parse(before_wait_->second).as_object();
    if (!document.contains("fragments")) document["fragments"] = json::array{};
    json::object detail{{"node", node}, {"slots", slots}, {"resource", blocked.resource}};
    if (blocked.ahead >= 0) detail["ahead"] = blocked.ahead;
    document["admission"] = std::move(detail);
    document["state"] = "queued";
    record_.status = "queued";
    PublishDistribution(document);
  }
  void EndAdmissionWait() {
    std::lock_guard lock(distribution_mutex_);
    if (!before_wait_) return;
    auto previous = std::move(*before_wait_);
    before_wait_.reset();
    record_.status = std::move(previous.first);
    SetDistribution(std::move(previous.second));
  }
  // Coordinator statements captured at execution, not speculative planner output.
  void NoteInternalSql(const std::string& node, const std::string& kind, const InternalStatement& query, const std::string& stage) {
    std::lock_guard lock(distribution_mutex_);
    if (internal_sql_.size() < 128) {
      internal_sql_.push_back({{"node", node}, {"kind", kind}, {"stage", stage}, {"sql", LoggableSql(query.sql, kInternalSqlLimit)},
                               {"parameters", InternalParameters(query)}});
    } else {
      ++internal_sql_omitted_;
    }
    if (!record_.distribution.empty()) SetDistribution(record_.distribution);
  }
  // One stage's fragments: the document becomes every stage's together, the statement's own
  // (stage "") last, each fragment saying its stage.
  void SetDistributionPart(const std::string& stage, boost::json::object part) {
    std::lock_guard lock(distribution_mutex_);  // the exchanges' keeps write from their own threads
    parts_[stage] = std::move(part);
    PublishParts();
  }
  void PublishParts() {
    boost::json::array fragments, stages;
    std::set<std::string> nodes;
    bool running = false;
    bool read_by_result = false;  // a stage the result statement reads itself has given its rows
    std::string started_at, finished_at;
    auto add = [&](const std::string& name, const boost::json::object& document) {
      boost::json::object summary{{"stage", name}, {"state", document.at("state")}, {"nodes", document.at("nodes")}};
      if (auto label = stage_labels_.find(name); label != stage_labels_.end()) {
        for (const auto& [key, value] : label->second) summary[key] = value;
        if (auto kind = label->second.if_contains("kind"); kind && *kind == "gather" && document.at("state") != "running") read_by_result = true;
      }
      if (document.contains("started_at")) summary["started_at"] = document.at("started_at");
      if (document.contains("finished_at")) summary["finished_at"] = document.at("finished_at");
      stages.push_back(std::move(summary));
      if (document.at("state").as_string() == "running") running = true;
      if (document.contains("started_at") && (started_at.empty() || std::string(document.at("started_at").as_string()) < started_at)) {
        started_at = std::string(document.at("started_at").as_string());
      }
      if (document.contains("finished_at")) finished_at = std::string(document.at("finished_at").as_string());
      for (const auto& fragment : document.at("fragments").as_array()) {
        boost::json::object copy = fragment.as_object();
        copy["stage"] = name;
        nodes.insert(std::string(copy.at("node").as_string()));
        fragments.push_back(std::move(copy));
      }
    };
    for (const auto& [name, document] : parts_) {
      if (!name.empty()) add(name, document);
    }
    if (parts_.contains("")) add("", parts_.at(""));
    // One part: its own plan when it names one (a pass-through scan), else fragments.
    const boost::json::value plan = parts_.size() > 1 ? boost::json::value("staged")
                                    : parts_.contains("") && parts_.at("").contains("plan") ? parts_.at("").at("plan")
                                                                                              : boost::json::value("fragments");
    boost::json::object document{{"plan", plan},
                                 {"nodes", static_cast<int64_t>(nodes.size())},
                                 {"state", running                ? boost::json::value("running")
                                           : parts_.contains("") ? parts_.at("").at("state")
                                           : read_by_result      ? boost::json::value("merging")
                                                                 : boost::json::value("staging")},
                                 {"fragments", std::move(fragments)}, {"stages", std::move(stages)}};
    if (!planner_.empty()) document["planner"] = planner_;
    if (!started_at.empty()) document["started_at"] = started_at;
    if (!running && !finished_at.empty()) document["finished_at"] = finished_at;
    if (parts_.contains("")) {
      // A race's outcome (RunRace): who answered, after what head start, and how the cluster's
      // side stood then.
      for (const char* key : {"winner", "head_start_ms", "cluster_side"}) {
        if (parts_.at("").contains(key)) document[key] = parts_.at("").at(key);
      }
    }
    PublishDistribution(document);
  }
  // Progress changes only status fields, retaining captured SQL and partition metadata.
  void FragmentProgress(const std::string& stage, const std::string& node, const boost::json::object& doc) {
    std::lock_guard lock(distribution_mutex_);
    auto found = parts_.find(stage);
    if (found == parts_.end()) return;
    auto& part = found->second;
    const auto* state = doc.if_contains("state");
    const auto* progress = doc.if_contains("progress");
    const auto* fraction = progress && progress->is_object() ? progress->as_object().if_contains("fraction") : nullptr;
    bool changed = false;
    bool running = false;
    for (auto& value : part.at("fragments").as_array()) {
      auto& fragment = value.as_object();
      if (fragment.at("node").as_string() == node) {
        if (state && fragment.at("state") != *state) {
          fragment["state"] = *state;
          changed = true;
        }
        const auto* previous = fragment.if_contains("progress");
        if (fraction && (!previous || *previous != *fraction)) {
          fragment["progress"] = *fraction;
          changed = true;
        } else if (!fraction && previous) {
          fragment.erase("progress");
          changed = true;
        }
      }
      const auto status = fragment.at("state").as_string();
      if (status == "queued" || status == "running" || status == "held") running = true;
    }
    // Worker execution may finish while its Arrow batches are still in flight.
    // The stream reader publishes the normal stage's merging state at EOF. A
    // pass-through stage has no coordinator reader for the remote partitions.
    if (running && part.at("state") != "running") {
      part["state"] = "running";
      changed = true;
    } else if (!running && part.if_contains("plan") && part.at("plan") == "pass_through" &&
               part.at("state") != "merging") {
      part["state"] = "merging";
      changed = true;
    }
    // Polling and the result stream can report the same transition. A
    // duplicate must not rebuild every node's SQL and parameters on the
    // critical path of the next batch.
    if (changed) PublishParts();
  }

  // What each stage is (in the planner's words, and for the plan-based planner its kind,
  // estimate, filters and attempt), for the document's stages summary. Added to what earlier
  // plans of the execution named: a retried statement's first run stays in the document.
  void NoteStages(const std::map<std::string, boost::json::object>& labels, const std::string& planner) {
    std::lock_guard lock(distribution_mutex_);
    for (const auto& [id, label] : labels) stage_labels_[id] = label;
    if (planner == "plan") planner_ = planner;
  }
  // Work that runs beside the result on threads of its own and ends with it (a placed plan's
  // stages that feed exchanges between the nodes).
  struct Beside {
    virtual ~Beside() = default;
    // Ends it: what still runs after `grace` is stopped, and every thread joined. Its first
    // failure that was not the echo of that stop ("": none), and the node that failed.
    virtual std::pair<std::string, std::string> Settle(std::chrono::milliseconds grace) = 0;
  };
  void Reserve(json::object claim, std::shared_ptr<void> grants) {
    std::lock_guard lock(distribution_mutex_);
    admission_claim_ = std::move(claim);
    grants_ = std::move(grants);
  }
  json::object AdmissionClaim() {
    std::lock_guard lock(distribution_mutex_);
    return admission_claim_;
  }
  void RunBeside(std::shared_ptr<Beside> run) {
    std::lock_guard lock(distribution_mutex_);
    beside_.push_back(std::move(run));
  }
  // Settles all of it and forgets it. A source failure takes precedence over an abort seen by a reader.
  std::pair<std::string, std::string> SettleBeside(std::chrono::milliseconds grace) {
    std::vector<std::shared_ptr<Beside>> runs;
    std::shared_ptr<void> grants;
    {
      std::lock_guard lock(distribution_mutex_);
      runs.swap(beside_);
      grants.swap(grants_);
      admission_claim_.clear();
    }
    std::pair<std::string, std::string> failed;
    for (auto& run : runs) {
      auto error = run->Settle(grace);
      if (!error.second.empty() && (failed.second.empty() || StageFailureOf(error.second) > StageFailureOf(failed.second))) {
        failed = std::move(error);
      }
    }
    return failed;
  }
  void OnClose(std::function<void()> work) { on_close_.push_back(std::move(work)); }
  // The result was let go (read to its end, abandoned, or an update's outcome taken).
  void Close() {
    {
      std::lock_guard lock(distribution_mutex_);
      if (closed_) return;
      closed_ = true;
    }
    JoinExchangeProducers();
    for (auto it = on_close_.rbegin(); it != on_close_.rend(); ++it) {
      try {
        (*it)();
      } catch (...) {
      }
    }
    on_close_.clear();
    std::lock_guard lock(distribution_mutex_);
    record_.cursor_close = std::chrono::system_clock::now();
    if (!profile_.empty()) {
      // DuckDB writes the profile when the query ends, which it has once the result is let go.
      std::ifstream in(PathFromUtf8(profile_));
      std::stringstream contents;
      contents << in.rdbuf();
      record_.query_profile = contents.str();
      std::error_code ec;
      std::filesystem::remove(profile_, ec);
    }
    if (auto* instrumentation = Instr()) instrumentation->ExecutionFinished(record_);
  }

 private:
  void JoinExchangeProducers(std::chrono::milliseconds grace = std::chrono::milliseconds(0)) {
    SettleBeside(grace);
  }

  Instrumentation* Instr() const { return recorded_ ? session_.runtime().instrumentation : nullptr; }

  Session& session_;
  const StatementKind kind_;
  const std::string sql_;
  AdmissionSlot slot_;
  std::shared_ptr<void> cluster_slot_;
  const std::chrono::steady_clock::time_point started_;
  const std::chrono::steady_clock::time_point submitted_;
  ExecutionRecord record_;
  const bool recorded_;
  const LogFields ids_;
  const std::string profile_;
  bool ended_ = false;
  bool closed_ = false;
  std::recursive_mutex distribution_mutex_;
  std::optional<std::pair<std::string, std::string>> before_wait_;
  boost::json::array internal_sql_;
  int64_t internal_sql_omitted_ = 0;
  std::map<std::string, boost::json::object> parts_;  // the distribution document by stage
  std::map<std::string, boost::json::object> stage_labels_;
  std::string planner_;  // "plan": the document says the plan-based planner made it
  json::object admission_claim_;
  std::shared_ptr<void> grants_;
  std::vector<std::shared_ptr<Beside>> beside_;
  std::vector<std::function<void()>> on_close_;
};

// One run of a placed plan's exchanges between the nodes: the stages that feed them, each
// asked of its nodes on a thread of its own while the statement reads what the last stages
// give. The first of them to fail stops the others and tells every node, so that what waits
// there for its rows fails with the reason instead of waiting; when the run ends, however it
// ends, every node is told to let go of the statement's stages.
namespace {

#ifdef HARDCHARGER_TEST_HOOKS
// A worker with this fixture holds the named plan stage until released, failed or cancelled.
// The stage number is stable across equivalent statements. Their generated prefixes differ.
void WaitForTestStage(const std::string& node, const std::string& query_tag, std::stop_token stop,
                      bool streaming = false, ClusterRegistry* cluster = nullptr, const json::value* grant = nullptr) {
  const char* file = std::getenv("HARDCHARGER_TEST_STAGE_FILE");
  if (!file || query_tag.empty()) return;
  auto tag = json::parse(query_tag);
  const auto* stage = tag.is_object() ? tag.as_object().if_contains("test_stage") : nullptr;
  if (!stage || !stage->is_string()) return;
  const std::string id(stage->as_string());
  const std::string target = node + ":" + id;
  const std::string hold = target + (streaming ? ":stream" : ":hold");
  auto action = [&] {
    std::ifstream in(file);
    std::string line;
    while (std::getline(in, line)) {
      if (line == hold) return 1;
      if (cluster && grant && line == target + ":cancel-at-start") return 3;
      if (!streaming && line == target + ":fail") return 2;
    }
    return 0;
  };
  int current = action();
  if (current == 0) return;
  Log(LogLevel::kInfo, "test hook: worker reached stage", {{"node", node}, {"stage", id}});
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
  while (current == 1) {
    if (stop.stop_requested()) throw Error(ErrorCode::kStatementCancelled, "fragment cancelled", "57014");
    if (std::chrono::steady_clock::now() >= deadline) throw Error(ErrorCode::kExecutionError, "test stage hold expired");
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    current = action();
  }
  if (current == 2) throw Error(ErrorCode::kExecutionError, "injected stage failure on " + node);
  if (current == 3) {
    // Deliver only the reservation cancel, between Track's check and DuckDB
    // startup. The coordinator keeps reading and never closes the session early.
    const auto& claim = grant->as_object();
    const std::string path = std::string(kAdmissionPath) + "/cancel/" + std::string(claim.at("id").as_string()) + "/0";
    if (cluster->AdmissionRequest(std::string(claim.at("node").as_string()), path) != 200)
      throw Error(ErrorCode::kExecutionError, "could not inject attempt cancel");
    Log(LogLevel::kInfo, "test hook: delivered attempt cancel");
  }
}

// Hold after two batches so the coordinator has opened the stream and the worker still owns its part.
class TestStageReader : public arrow::RecordBatchReader {
 public:
  TestStageReader(std::shared_ptr<arrow::RecordBatchReader> rows, std::string node, std::string tag, std::stop_token stop)
      : rows_(std::move(rows)), node_(std::move(node)), tag_(std::move(tag)), stop_(stop) {}
  std::shared_ptr<arrow::Schema> schema() const override { return rows_->schema(); }
  arrow::Status ReadNext(std::shared_ptr<arrow::RecordBatch>* batch) override {
    if (++reads_ == 3) WaitForTestStage(node_, tag_, stop_, true);
    return rows_->ReadNext(batch);
  }
  arrow::Status Close() override { return rows_->Close(); }

 private:
  std::shared_ptr<arrow::RecordBatchReader> rows_;
  std::string node_;
  std::string tag_;
  std::stop_token stop_;
  int reads_ = 0;
};
#endif

}  // namespace

class PlanExchangeRun : public Execution::Beside {
 public:
  PlanExchangeRun(Runtime& runtime, chargewire::Principal principal, std::string session_id, PlanClaims claims,
                  std::vector<std::string> nodes, std::vector<std::string> offered, std::stop_token statement)
      : runtime_(runtime), principal_(std::move(principal)), session_id_(std::move(session_id)), claims_(std::move(claims)),
        nodes_(std::move(nodes)), offered_(std::move(offered)),
        follow_(std::in_place, std::move(statement), [this] { stop_.request_stop(); }) {}
  ~PlanExchangeRun() override { Settle(std::chrono::milliseconds(0)); }

  std::stop_token stop_token() const { return stop_.get_token(); }
  // The token a stage's sessions are opened with: the caller's, with the stage's claim.
  std::string TokenOf(int stage) const {
    chargewire::Principal as = principal_;
    as.claims[kExchangeStageClaim] = claims_.claims.at(stage);
    return runtime_.mint_token(as);
  }
  // Runs `work` (a stage on its nodes, feeding exchange `feeds`) on a thread of the run's. It
  // gives the node that failed and its error ("" both: none). Through object storage the stage
  // starts once the exchanges it `reads` are complete (a reader can't start before its
  // producers committed), and its own exchange's manifest is written when every task of it
  // succeeded.
  void Start(std::function<std::pair<std::string, std::string>()> work, uint32_t feeds, std::vector<uint32_t> reads) {
    std::lock_guard lock(mutex_);
    ++running_;
    threads_.emplace_back([this, work = std::move(work), feeds, reads = std::move(reads)] {
      std::pair<std::string, std::string> failed;
      try {
        if (WaitFor(reads)) {
          failed = work();
          if (failed.second.empty()) Produced(feeds);
        }
      } catch (const std::exception& e) {
        failed.second = e.what();
      }
      if (!failed.second.empty()) Fail(failed);
      std::lock_guard lock(mutex_);
      --running_;
      done_.notify_all();
    });
  }

  std::pair<std::string, std::string> Settle(std::chrono::milliseconds grace) override {
    std::lock_guard settling(settle_mutex_);
    {
      std::unique_lock lock(mutex_);
      if (settled_) return failed_;
      done_.wait_for(lock, grace, [this] { return running_ == 0; });
      stopping_ = true;
    }
    stop_.request_stop();
    for (auto& thread : threads_) thread.join();
    follow_.reset();
    if (runtime_.exchange) runtime_.exchange->WithdrawClaims(offered_);
    End("");
    if (runtime_.exchange) runtime_.exchange->WithdrawSpecs(claims_.statement);
    if (claims_.store) {
      // The statement's objects go when it ends, however it ended (the sweeper takes what a crash leaves).
      try {
        const auto removed = claims_.store->RemovePrefix(claims_.prefix);
        Log(LogLevel::kDebug, "exchange: a statement's objects were removed",
            {{"session_id", session_id_}, {"statement", claims_.statement}, {"objects", std::to_string(removed)}});
      } catch (const std::exception& e) {
        Log(LogLevel::kWarning, "exchange: a statement's objects could not be removed",
            {{"session_id", session_id_}, {"statement", claims_.statement}, {"error", e.what()}});
      }
    }
    std::lock_guard lock(mutex_);
    settled_ = true;
    return failed_;
  }

 private:
  // Through object storage: waits until every exchange in `reads` is complete. false: the run
  // was stopped first.
  bool WaitFor(const std::vector<uint32_t>& reads) {
    if (!claims_.store || reads.empty()) return !stop_.stop_requested();
    std::unique_lock lock(mutex_);
    while (true) {
      if (stopping_ || stop_.stop_requested()) return false;
      if (std::all_of(reads.begin(), reads.end(), [this](uint32_t n) { return produced_.count(n) > 0; })) return true;
      done_.wait_for(lock, std::chrono::milliseconds(50));
    }
  }
  // Every task of the stage that feeds exchange `number` succeeded: through object storage, the
  // manifest names each task's attempt, and the stages that read it may start.
  void Produced(uint32_t number) {
    if (!claims_.store) return;
    std::map<uint32_t, uint32_t> winners;
    const auto tasks = claims_.tasks.find(number);
    if (tasks == claims_.tasks.end()) throw std::runtime_error("exchange " + std::to_string(number) + " is not in the plan");
    for (uint32_t task = 0; task < tasks->second; ++task) winners[task] = 0;
    exchange::WriteManifest(*claims_.store, exchange::ExchangePrefix(claims_.prefix, number), winners);
    std::lock_guard lock(mutex_);
    produced_.insert(number);
    done_.notify_all();
  }
  // Through object storage: what still waits for an exchange's manifest fails at once, with `why`.
  void FailManifests(const std::string& why) {
    if (!claims_.store) return;
    std::vector<uint32_t> open;
    {
      std::lock_guard lock(mutex_);
      for (const auto& [number, tasks] : claims_.tasks)
        if (!produced_.count(number)) open.push_back(number);
    }
    for (const auto number : open) {
      try {
        exchange::WriteManifestFailure(*claims_.store, exchange::ExchangePrefix(claims_.prefix, number), why);
      } catch (const std::exception& e) {
        Log(LogLevel::kDebug, "exchange: a failed exchange's manifest could not be written",
            {{"session_id", session_id_}, {"statement", claims_.statement}, {"error", e.what()}});
      }
    }
  }

  void Fail(const std::pair<std::string, std::string>& failed) {
    {
      std::lock_guard lock(mutex_);
      if (!failed_.second.empty()) {
        // A stage that failed of its own accord is why; the first to report may only have seen it stop.
        if (StageFailureOf(failed.second) > StageFailureOf(failed_.second)) failed_ = failed;
        return;
      }
      // What fails after the run was stopped failed because of that.
      if (stopping_) return;
      failed_ = failed;
      stopping_ = true;
      done_.notify_all();
    }
    stop_.request_stop();
    const std::string why = (failed.first.empty() ? std::string() : "node " + failed.first + ": ") + failed.second;
    FailManifests(why);
    End(why);
  }
  // Every node lets go of the statement's stages: what still reads or sends there fails with `why`.
  void End(const std::string& why) {
    {
      std::lock_guard lock(mutex_);
      if (ended_) return;
      ended_ = true;
    }
    try {
      chargewire::Principal as = principal_;
      // Teardown cannot need a free data slot: all slots may still be pinned by
      // the parts this message is about to cancel.
      as.claims.erase(kAdmissionClaim);
      as.claims.erase(kOriginSessionClaim);
      as.claims[kExchangeStageClaim] = claims_.end(why);
      const auto answers = runtime_.cluster->AskAs(runtime_.mint_token(as), InternalStatement(""), true, nullptr, nodes_, 1, {},
                                                   10000, false);
      for (const auto& answer : answers) {
        if (answer.error.empty()) continue;
        // A node that is gone keeps nothing; one that did not hear lets go when its lease runs out.
        Log(LogLevel::kDebug, "exchange: a node was not told that a statement's stages ended",
            {{"session_id", session_id_}, {"statement", claims_.statement}, {"node", answer.node_name}, {"error", answer.error}});
      }
    } catch (const std::exception& e) {
      Log(LogLevel::kWarning, "exchange: the nodes were not told that a statement's stages ended",
          {{"session_id", session_id_}, {"statement", claims_.statement}, {"error", e.what()}});
    }
  }

  Runtime& runtime_;
  const chargewire::Principal principal_;
  const std::string session_id_;
  const PlanClaims claims_;
  const std::vector<std::string> nodes_;
  const std::vector<std::string> offered_;
  std::stop_source stop_;
  std::optional<std::stop_callback<std::function<void()>>> follow_;
  std::mutex settle_mutex_;
  std::mutex mutex_;
  std::condition_variable done_;
  std::vector<std::thread> threads_;
  int running_ = 0;
  bool stopping_ = false;
  bool ended_ = false;
  bool settled_ = false;
  std::set<uint32_t> produced_;  // through object storage: the exchanges whose manifest was written
  std::pair<std::string, std::string> failed_;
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
          std::vector<std::string>{
              runtime.config.tls_key, runtime.config.tls_cert, runtime.config.mtls_ca_cert, runtime.config.cluster_key,
              runtime.config.cluster_cert, runtime.config.cluster_ca_cert, runtime.config.cluster_crl_file,
              runtime.config.rbac_ranger_ca_file, runtime.config.rbac_ranger_client_cert,
              runtime.config.rbac_ranger_client_key, runtime.config.rbac_ranger_audit_ca_file,
              runtime.config.rbac_ranger_audit_client_cert, runtime.config.rbac_ranger_audit_client_key,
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
  sensitive_paths_->AddPrivateDirectory(runtime.config.rbac_ranger_cache_dir, "the Ranger policy cache");
  sensitive_paths_->AddPrivateDirectory(runtime.config.rbac_ranger_audit_spool_dir, "the Ranger audit spool");
  // A local cluster's certificates, every node's keys among them: no statement reads them.
  if (runtime_.config.local_cluster_plan) {
    sensitive_paths_->AddPrivateDirectory(runtime_.config.local_cluster_plan->pki.string(),
                                          "the local cluster's certificates");
  }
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
  // A cluster node's memory limit is the node's, not the engine's alone: the staged rows
  // and the batches between nodes are heap memory DuckDB does not count, so their budgets
  // come out of the limit here and DuckDB gets the rest (cluster_memory.hpp). Before the
  // init SQL: a memory_limit an administrator SETs there is DuckDB's own, as written.
  if (runtime.config.cluster_enabled && runtime.config.cluster_port != 0) {
    runtime_.node_memory = DivideNodeMemory(EngineMemoryLimitBytes(instance()), runtime.config.cluster_stage_memory_bytes);
    if (runtime_.node_memory.limit > 0) {
      chargewire_duckdb::RunSql(connection.get(),
                                "SET GLOBAL memory_limit = '" + std::to_string(runtime_.node_memory.engine) + "B'");
      runtime_.stages.SetMemoryLimit(runtime_.node_memory.stages);
      runtime_.stream_memory.SetBudget(runtime_.node_memory.streams);
    }
    // The stages' rows live in this instance's buffer pool from here on (cluster_rows.hpp).
    row_buffers_ = EngineRowBuffers(instance());
    runtime_.stages.SetBuffers(row_buffers_.get());
  }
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
  runtime_.engine_instance = instance();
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
  // Access control hides the server's own catalogs from everyone but the administrator (their
  // names are known from the configuration; the start of their writers comes later). Set
  // before the names below are reconciled: the server's own catalogs are nobody's objects.
  if (access_) {
    std::vector<std::string> hidden;
    if (instrumentation_) hidden.push_back(instrumentation_->catalog());
    if (catalog_log_) hidden.push_back(catalog_log_->catalog());
    access_->SetHiddenCatalogs(std::move(hidden));
  }
  if (access_) {
    // What the init SQL made (outside access control) and what was there already: on a store
    // servers share, never a name with no owner that a user could claim from another server.
    chargewire_duckdb::Connection connection;
    chargewire_duckdb::Call([&](auto* err) { return duckdb_v2_connection_create(instance(), connection.out(), err); });
    access_->ReconcileHeldNames(connection.get(), /*startup=*/true);
  }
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
  // Read back the engine's effective startup values (including any init SQL and
  // the node's memory reservation). Use a fresh connection like a new session.
  if (!runtime.config.duckdb.empty()) {
    chargewire_duckdb::Connection fresh;
    chargewire_duckdb::Call([&](auto* err) { return duckdb_v2_connection_create(instance(), fresh.out(), err); });
    for (const auto& [name, _] : runtime.config.duckdb) {
      runtime.duckdb_startup[name] =
          chargewire_duckdb::QueryText(fresh.get(), "SELECT current_setting(" + SqlLiteral(name) + ")::VARCHAR");
    }
  }
  // Both after the init SQL, which may attach their catalogs.
  if (catalog_log_) {
    catalog_log_->Start();
    runtime_.catalog_log = catalog_log_.get();
  }
  if (instrumentation_) {
    instrumentation_->Start();
    runtime_.instrumentation = instrumentation_.get();
  }
  // Init SQL may move DuckDB's secret directory; wherever it ends up is protected.
  sensitive_paths_->AddSecretDirectory(
      chargewire_duckdb::QueryText(connection.get(), "SELECT current_setting('secret_directory')"));
  // From here on the file system refuses the sensitive paths to every statement. The
  // startup above (the server's own attaches and the operator's init SQL) is the
  // operator's configuration, as it always was: an init SQL may read a mounted secret.
  sensitive_paths_->Activate();
  runtime_.set_cluster_spill_directory = [this](const std::string& path) {
    runtime_.stages.SetSpillDirectory(path, runtime_.scratch_dir + "/stages", [this](const std::string& directory) {
      ProtectPrivateDirectory(directory, "the server's staged rows");
    });
  };
  runtime_.set_cluster_spill_directory(runtime_.config.cluster_spill_directory);
}

void Backend::ProtectPrivateDirectory(const std::string& path, const std::string& category) {
  sensitive_paths_->AddPrivateDirectory(path, category);
}

Backend::~Backend() {
  runtime_.engine_instance = nullptr;
  // The background sketches' worker reads the instance: stopped before anything goes.
  try {
    chargewire_duckdb::Connection connection;
    chargewire_duckdb::Call([&](auto* err) { return duckdb_v2_connection_create(instance(), connection.out(), err); });
    StopNdvFiller(connection.get());
  } catch (...) {
  }
  // Staged rows are blocks of the instance's buffer pool: none may outlive it.
  if (row_buffers_) runtime_.stages.SetBuffers(nullptr);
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
    std::ifstream in(PathFromUtf8(config.init_sql_commands_file));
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

chargewire::BackendCapabilities Backend::Capabilities() {
  chargewire::BackendCapabilities capabilities = chargewire_duckdb::DuckDBBackend::Capabilities();
  capabilities.result_locations = runtime_.cluster != nullptr;
  return capabilities;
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

namespace {

boost::json::value StageClaimOf(const chargewire::Principal& principal) {
  const auto* claim = principal.claims.if_contains(kExchangeStageClaim);
  return claim ? *claim : boost::json::value();
}

chargewire::Principal WithoutStageClaim(chargewire::Principal principal) {
  principal.claims.erase(kExchangeStageClaim);
  return principal;
}

}  // namespace

Session::Session(Runtime& runtime, const SensitivePaths& sensitive_paths, duckdb_v2_instance_handle instance,
                 chargewire::Principal principal, std::string id, bool capped, authz::AccessControl* access)
    : DuckDBSession(instance, static_cast<std::size_t>(runtime.config.result_batch_rows)),
      runtime_(runtime),
      sensitive_paths_(sensitive_paths),
      worker_slot_(runtime.cluster ? runtime.cluster->PinForwardedSession(principal, worker_cancellation_) : nullptr),
      exchange_stage_claim_(StageClaimOf(principal)),
      principal_(WithoutStageClaim(std::move(principal))),
      // A rules-only administrator without catalog_access rules is unchecked and runs no
      // access-control statements, so it needs no guard: binding it would only add the
      // plan check's per-statement work to an unrestricted session. One whose token
      // carries rules is held to them (as GizmoSQL 1.x does, whatever the role), so it is
      // bound. An RBAC administrator keeps its guard (it runs GRANT, CREATE USER, ...).
      access_controlled_(access != nullptr && !(access->catalog_rules_only() && principal_.role == "admin" &&
                                                !IdentityOf(principal_).catalog_access)),
      rbac_(access != nullptr && !access->catalog_rules_only()),
      access_(access),
      instance_(instance),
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
  // A session opened for another session's work that acts with one role (SET ROLE there) acts
  // with that role here, checked as the same SET ROLE would be; else it opens not at all.
  if (const auto* role = principal_.claims.if_contains(kActiveRoleClaim)) {
    if (!guard_ || !role->is_string() || role->as_string().empty()) {
      throw Error(ErrorCode::kPermissionDenied, "this session is refused: it acts with a role and this node has no access control", "42501");
    }
    const std::string set_role = "SET ROLE " + SqlIdentifier(std::string(role->as_string()));
    guard_->Execute(set_role, false, []() -> chargewire::StatementOutcome {
      throw Error(ErrorCode::kInternalError, "SET ROLE was not taken as an access-control statement");
    });
    if (guard_->active_role() != std::string(role->as_string())) {
      throw Error(ErrorCode::kPermissionDenied, "this session is refused: it could not act with role " + std::string(role->as_string()), "42501");
    }
  }
  // A node's replay of a cluster object made by a user acting as System Admin acts as System
  // Admin here too, checked as that user's own SET ROLE SYSTEM ADMIN is (they must hold it now).
  if (const auto* replay = principal_.claims.if_contains(kClusterReplayClaim); replay != nullptr && replay->is_object()) {
    const auto* elevated = replay->as_object().if_contains("system_admin");
    if (elevated != nullptr && elevated->is_bool() && elevated->as_bool() && guard_) {
      guard_->Execute("SET ROLE SYSTEM ADMIN", false, []() -> chargewire::StatementOutcome {
        throw Error(ErrorCode::kInternalError, "SET ROLE was not taken as an access-control statement");
      });
      if (!guard_->system_admin()) {
        throw Error(ErrorCode::kPermissionDenied, "this session is refused: it could not act as System Admin", "42501");
      }
    }
  }
  // What this session makes for every node waits for its transaction to commit.
  if (runtime_.cluster || (rbac_ && access_)) {
    cluster_object_transaction_ = ClusterObjectTransaction::Attach(connection(), [this](auto type, std::string sql, const std::string& alias,
                                                                                     duckdb::ClientContext& context, const duckdb::AttachInfo* attach) {
      ExecutedCatalogChange change{type, std::move(sql), {}};
      if (auto mutation = catalog_mutation_.lock()) change.adoption = mutation->Bound(alias, context, attach);
      return change;
    });
  }
  // A node's session of a distributed write: the one file its signed claim names.
  OpenWriteClaim();
  // Every session, the administrator's and those of a server without access control
  // included: prepared DuckLake statements are bound again where they run (issue #93).
  authz::BindDuckLakePlanGuard(connection());
  // A stage session of the push-based exchange (its token carries the coordinator's signed stage claim):
  // registered before the session is listed anywhere, so a refused one leaves nothing behind.
  if (runtime_.exchange != nullptr) {
    try {
      runtime_.exchange->Attach(connection());
      if (!exchange_stage_claim_.is_null()) {
        chargewire::Principal stage = principal_;
        stage.claims[kExchangeStageClaim] = exchange_stage_claim_;
        exchange_stage_ = runtime_.exchange->OpenStage(stage, connection(), id_);
      }
    } catch (const Error&) {
      throw;
    } catch (const std::exception& e) {
      Log(LogLevel::kError, "exchange stage session failed to open", {{"session_id", id_}, {"error", e.what()}});
      throw Error(ErrorCode::kExecutionError, std::string("the exchange stage session could not open: ") + e.what());
    }
  }
  else if (!exchange_stage_claim_.is_null()) {
    throw Error(ErrorCode::kPermissionDenied, "this exchange stage session is refused: this node runs no exchange network", "42501");
  }
  // Each worker session belongs to one attempt. Cancel its Chargewire
  // statements so a pre-start interrupt cleared by DuckDB is retried until
  // that statement ends. Track also rejects submissions after retirement.
  if (worker_cancellation_.stop_possible()) {
    worker_interrupt_.emplace(worker_cancellation_, [this] {
      if (!CancelSessionWork(runtime_, id_, chargewire::SessionCancelReason::kCancelled).value_or(0)) {
        DuckDBSession::Interrupt();
      }
    });
  }
  runtime_.sessions.Add(this, capped);
  runtime_.metrics.CountSessionOpened();
  if (runtime_.instrumentation != nullptr) runtime_.instrumentation->SessionStarted(*this);
  LogAt(runtime_.session_log_level, LogLevel::kInfo, "session opened",
        {{"session_id", id_}, {"user", principal_.name}, {"role", principal_.role}});
}

json::value Session::WorkerAdmission() const {
  std::shared_ptr<Execution> execution;
  {
    std::lock_guard lock(execution_mutex_);
    execution = current_execution_.lock();
  }
  if (execution) {
    auto claim = execution->AdmissionClaim();
    if (!claim.empty()) return claim;
  }
  const auto* inherited = principal_.claims.if_contains(kAdmissionClaim);
  return inherited ? *inherited : json::value();
}

chargewire::Principal Session::NodePrincipal(const json::value* bound_admission) const {
  chargewire::Principal who = principal_;
  who.claims.erase(kActiveRoleClaim);
  if (guard_ && !guard_->system_admin()) {
    if (const std::string role = guard_->active_role(); !role.empty()) who.claims[kActiveRoleClaim] = role;
  }
  const json::value admission = bound_admission ? *bound_admission : WorkerAdmission();
  if (!admission.is_null()) who.claims[kAdmissionClaim] = admission;
  who.claims[kOriginSessionClaim] = OriginSessionId();
  return who;
}

std::string Session::OriginSessionId() const {
  if (const auto* origin = principal_.claims.if_contains(kOriginSessionClaim); origin != nullptr && origin->is_string()) {
    return std::string(origin->as_string());
  }
  return id_;
}

Session::~Session() {
  worker_interrupt_.reset();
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
    auto outcome = guard_ ? guard_->Execute(sql, has_parameters, run, parameters) : run();
    FenceClaimedWrite();
    return outcome;
  } catch (const Error& error) {
    FenceClaimedWrite(false);
    ExplainViewAmbiguity(sql, error);
    ExplainExtensionDependency(error);
    throw;
  } catch (...) {
    FenceClaimedWrite(false);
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
  std::shared_ptr<Execution> execution;
  {
    std::lock_guard lock(execution_mutex_);
    interrupted_ = true;
    execution = current_execution_.lock();
  }
  runtime_.admission.WakeWaiters();
  DuckDBSession::Interrupt();
  if (execution) execution->fragment_cancellation.request_stop();
}

void Session::Cancel(std::string_view reason) {
  {
    MutexLock lock(activity_mutex_);
    if (activity_.cancel_reason.empty()) activity_.cancel_reason = std::string(reason);
  }
  Interrupt();
}

std::shared_ptr<void> Session::ClusterRequestSlot() const {
  // Worker and forwarded sessions already own a slot. A direct request to this
  // listener must have one before planning or waiting in the general SQL queue.
  if (!worker_slot_ && runtime_.cluster && principal_.claims.contains(kDirectClusterSession)) {
    return runtime_.cluster->PinAuxiliarySlot();
  }
  return {};
}

void Session::BeginStatement() {
  {
    std::lock_guard lock(execution_mutex_);
    // An earlier cursor may retain its execution while this statement is queued.
    current_execution_.reset();
    interrupted_ = false;
  }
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

boost::json::object MergedSessionTags(const std::string& option, const std::string& setting) {
  boost::json::object tags;
  for (const std::string* source : {&option, &setting}) {
    if (source->empty()) continue;
    boost::system::error_code ec;
    boost::json::value parsed = boost::json::parse(*source, ec);
    if (ec) continue;
    if (!parsed.is_object()) {
      tags["session_tag"] = std::move(parsed);
      continue;
    }
    for (auto& item : parsed.as_object()) tags[item.key()] = std::move(item.value());
  }
  return tags;
}

void Session::RecordSessionTag() {
  if (runtime_.instrumentation == nullptr) return;
  MutexLock lock(session_tag_mutex_);
  const std::string option = activity().session_tag_option;
  const std::string setting = settings().session_tag;
  const auto merged = MergedSessionTags(option, setting);
  // Neither set: NULL, as a cleared SET always recorded.
  runtime_.instrumentation->SessionTagChanged(*this, option.empty() && setting.empty() ? std::string()
                                                                                       : json::serialize(merged));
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
  // A string literal names the catalog when the catalog's name stands in it as a whole name, in any
  // case ('_instrumentation.main.sessions', '"_Instrumentation"'), not as part of a longer one: a
  // setting's name such as 'hardcharger.enable_instrumentation' is not the catalog '_instrumentation'.
  const auto names_in_text = [&lowered](const std::string& value) {
    std::string text = value;
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
    const auto identifier = [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '$' || c >= 0x80; };
    for (std::size_t at = text.find(lowered); at != std::string::npos; at = text.find(lowered, at + 1)) {
      const bool starts = at == 0 || !identifier(static_cast<unsigned char>(text[at - 1]));
      const std::size_t end = at + lowered.size();
      const bool ends = end == text.size() || !identifier(static_cast<unsigned char>(text[end]));
      if (starts && ends) return true;
    }
    return false;
  };
  bool named = false;
  for (const Token& token : piece.tokens) {
    const bool text = token.Is(DUCKDB_V2_TOKEN_TYPE_STRING_LITERAL);
    if (token.Value() == lowered || (text && names_in_text(token.Value()))) named = true;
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

chargewire::StatementOutcome Session::RunClusterSetting(const ClusterSettingCommand& command) {
  if (read_only_session()) throw chargewire_duckdb::ReadOnlyRefusal("ON CLUSTER");
  if (!full_admin()) throw Error(ErrorCode::kPermissionDenied, "ON CLUSTER requires an unrestricted administrator", "42501");
  if (!command.error.empty()) throw Error(ErrorCode::kSqlError, command.error, "42601");
  if (!runtime_.cluster || !runtime_.mint_token) throw Error(ErrorCode::kSqlError, "ON CLUSTER requires a cluster");
  if (principal_.claims.contains("cluster_node")) throw Error(ErrorCode::kSqlError, "ON CLUSTER cannot be forwarded recursively");
  const auto pieces = SplitStatements(connection(), command.sql);
  if (pieces.size() != 1) throw Error(ErrorCode::kSqlError, "ON CLUSTER requires one setting command");
  const auto setting = ParseSettingCommand(pieces[0]);
  if (setting) {
    const auto& all = hardcharger::Settings();
    const auto found = std::find_if(all.begin(), all.end(), [&](const Setting& s) { return s.name == setting->name; });
    if (found == all.end() || !found->set_global) {
      throw Error(ErrorCode::kSqlError, "ON CLUSTER requires a runtime global setting: hardcharger." + setting->name);
    }
  } else {
    // Parse and authorize the underlying DuckDB SET without executing it.
    if (Authorize(pieces[0]) != DUCKDB_V2_STATEMENT_TYPE_SET) {
      throw Error(ErrorCode::kSqlError, "ON CLUSTER only supports SET/RESET GLOBAL");
    }
  }
  const auto members = runtime_.cluster->Members();
  std::vector<std::string> nodes;
  const std::string self = runtime_.cluster->options().node_name;
  std::map<std::string, std::string> live_instances;
  for (const auto& member : members) {
    if (member.source != "self" && !runtime_.cluster->Alive(member)) continue;
    const auto [at, inserted] = live_instances.emplace(member.node_name, member.instance_id);
    if (!inserted && at->second != member.instance_id) {
      throw Error(ErrorCode::kSqlError, "ON CLUSTER preflight failed; no settings changed: ambiguous live node name " + member.node_name);
    }
  }
  for (const auto& member : members) {
    // The store retains a stopped process briefly after its replacement joins. Target
    // the live instance of that stable node name, not its historical membership row.
    if (member.node_name.empty() || !live_instances.contains(member.node_name)) {
      throw Error(ErrorCode::kSqlError, "ON CLUSTER preflight failed; no settings changed: unavailable member " +
                                      (member.node_name.empty() ? member.url : member.node_name));
    }
  }
  for (const auto& [name, instance] : live_instances) if (name != self) nodes.push_back(name);
  const auto token = runtime_.mint_token(NodePrincipal());
  // Check reachability before changing anything. Values are validated by each node's
  // normal SET path; this is best effort, not an atomic distributed transaction.
  if (!nodes.empty()) {
    const auto checks = runtime_.cluster->AskAs(token, InternalStatement("SELECT 1"), false, nullptr, nodes, 1, {}, 10000, /*fragment_setup=*/false);
    for (const auto& check : checks) {
      if (!check.error.empty()) throw Error(ErrorCode::kSqlError, "ON CLUSTER preflight failed; no settings changed: " + check.node_name + ": " + check.error);
    }
  }
  std::vector<NodeAnswer> answers;
  // Apply locally without another connection: a coordinator with one admission slot
  // must not wait for its own request to release that slot.
  NodeAnswer own;
  own.node_name = self;
  try {
    if (setting) {
      ApplySetting(*this, *setting);
      if (setting->name == "distribution") distribution_option_changed_ = true;
    } else {
      Guarded(command.sql, false, [&] { return DuckDBSession::Execute(command.sql, json::value()); });
    }
  } catch (const std::exception& e) { own.error = e.what(); }
  answers.push_back(std::move(own));
  if (!nodes.empty()) {
    auto remote = runtime_.cluster->AskAs(token, InternalStatement(command.sql), false, nullptr, nodes, 1, {}, 10000, /*fragment_setup=*/false);
    answers.insert(answers.end(), std::make_move_iterator(remote.begin()), std::make_move_iterator(remote.end()));
  }
  json::object results;
  bool failed = false;
  arrow::StringBuilder names, statuses;
  for (const auto& answer : answers) {
    const bool ok = answer.error.empty();
    failed |= !ok;
    results[answer.node_name] = ok ? "applied" : "error (application not confirmed): " + answer.error;
    (void)names.Append(answer.node_name);
    (void)statuses.Append("applied");
  }
  if (failed) throw Error(ErrorCode::kSqlError, "ON CLUSTER did not succeed on every node; changes may be partial. " + json::serialize(results));
  auto name_array = names.Finish().ValueOrDie();
  auto batch = arrow::RecordBatch::Make(arrow::schema({arrow::field("node_name", arrow::utf8()), arrow::field("status", arrow::utf8())}),
                                        name_array->length(), {name_array, statuses.Finish().ValueOrDie()});
  chargewire::StatementOutcome outcome;
  outcome.rows = arrow::RecordBatchReader::Make({batch}).ValueOrDie();
  return outcome;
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
  if (auto command = ParseClusterSettingCommand(piece)) return RunClusterSetting(*command);
  if (auto setting = ParseSettingCommand(piece)) {
    ApplySetting(*this, *setting);
    if (setting->name == "distribution") distribution_option_changed_ = true;
    if (guard_) {
      guard_->AuditAdministrativeCommand(
          std::string(setting->reset ? "RESET" : "SET") +
              (setting->scope == SettingCommand::Scope::kGlobal ? " GLOBAL" : "") + " hardcharger." + setting->name);
    }
    return {};
  }
  if (auto explained = ParseExplainDistributed(piece)) return ExplainDistributed(*explained);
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
      // Not here: perhaps on another node of the cluster, which runs the same KILL as this
      // node (a node's own token says it is one, so that KILL is not forwarded again).
      if (runtime_.cluster != nullptr && !principal_.claims.contains("cluster_node")) {
        for (const auto& answer : runtime_.cluster->Ask("KILL SESSION " + SqlLiteral(wanted), false)) {
          if (answer.error.empty()) {
            Log(LogLevel::kInfo, "KILL SESSION forwarded",
                {{"target", wanted}, {"node", answer.node_name}, {"user", principal_.name}, {"session_id", id_}});
            return {};
          }
        }
      }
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
  for (chargewire::Server* server : {runtime_.server, runtime_.cluster_server}) {
    if (server != nullptr && server->EndSession(wanted, KilledError())) break;
  }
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
                                         const std::function<chargewire::StatementOutcome()>& work, const std::shared_ptr<void>& cluster_slot) {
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
  const auto* grant = principal_.claims.if_contains(kAdmissionClaim);
  // The coordinator holds the caller's statement quota. Charging its pinned
  // workers again can make the statement wait on the very slot it owns.
  const bool admitted_worker = worker_slot_ && grant && grant->is_object();
  if (admitted_worker && worker_cancellation_.stop_requested())
    throw Error(ErrorCode::kStatementCancelled, "distributed attempt cancelled before worker execution", "57014");
  if (!admitted_worker && queue.Limit() > 0) {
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
  auto execution = std::make_shared<Execution>(*this, kind, std::move(abbreviated), std::move(slot), cluster_slot, started,
                                               submitted, std::move(record), instrumentation != nullptr, id_fields,
                                               std::move(profile));
  {
    std::lock_guard lock(execution_mutex_);
    current_execution_ = execution;
    if (interrupted_) execution->fragment_cancellation.request_stop();
  }
  chargewire::StatementOutcome outcome;
  try {
#ifdef HARDCHARGER_TEST_HOOKS
    if (runtime_.cluster)
      WaitForTestStage(runtime_.cluster->options().node_name, request_query_tag_,
                       execution->fragment_cancellation.get_token(), false, runtime_.cluster,
                       admitted_worker ? grant : nullptr);
#endif
    outcome = work();
  } catch (const Error& error) {
    const std::string_view error_class = ClassifyStatementError(error.what());
    const std::string logged_error = text.Error(error.what());
    execution->End(error.code() == ErrorCode::kStatementCancelled ? "cancelled"
                   : error.code() == ErrorCode::kStatementTimeout ? "timeout"
                                                                  : "error",
                   error_class, logged_error);
    LogFailed(id_fields, logged, logged_error);
    if (killed_) throw KilledError();
    if (read_only_function_refused_.exchange(false)) {
      throw chargewire_duckdb::ReadOnlyRefusal("a Hardcharger administrative function");
    }
    throw;
  }
  execution->Produced();
  if (outcome.rows) {
#ifdef HARDCHARGER_TEST_HOOKS
    if (runtime_.cluster && std::getenv("HARDCHARGER_TEST_STAGE_FILE") && !request_query_tag_.empty()) {
      outcome.rows = std::make_shared<TestStageReader>(std::move(outcome.rows), runtime_.cluster->options().node_name,
                                                       request_query_tag_, execution->fragment_cancellation.get_token());
    }
#endif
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
#ifdef HARDCHARGER_TEST_HOOKS
  // Test builds only (HARDCHARGER_TEST_HOOKS): HARDCHARGER_TEST_HOLD_NODE="<node>:<ms>" holds each
  // statement that node is asked to run that names a table hold_fragment_*, for that long before
  // it starts (and with it, its transaction): the other nodes' parts of a statement start first.
  if (const char* hold = std::getenv("HARDCHARGER_TEST_HOLD_NODE");
      hold != nullptr && runtime_.cluster != nullptr && sql.find("hold_fragment_") != std::string_view::npos) {
    const std::string_view held(hold);
    const auto colon = held.rfind(':');
    if (colon != std::string_view::npos && held.substr(0, colon) == runtime_.cluster->options().node_name) {
      std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(std::string(held.substr(colon + 1)).c_str())));
    }
  }
#endif
  CheckAlive();
  SessionScope scope(this);
  const auto cluster_slot = ClusterRequestSlot();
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
    }, cluster_slot);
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
      step.command = ParseClusterSettingCommand(piece).has_value() || ParseSettingCommand(piece).has_value() || ParseKillSession(piece).has_value() ||
                     ParseExplainDistributed(piece).has_value();
      if (read_only_session() && (ParseClusterSettingCommand(piece) || ParseExplainDistributed(piece))) {
        throw chargewire_duckdb::ReadOnlyRefusal("distributed commands");
      }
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

  // Invalidate immediately before each step runs. Planning a CTAS, or an
  // EXPLAIN earlier in a batch, may have cached the state before this step.
  auto invalidate_state = [this](const Step& step) {
    if (step.type != DUCKDB_V2_STATEMENT_TYPE_SELECT && step.type != DUCKDB_V2_STATEMENT_TYPE_INSERT &&
        step.type != DUCKDB_V2_STATEMENT_TYPE_UPDATE && step.type != DUCKDB_V2_STATEMENT_TYPE_DELETE &&
        step.type != DUCKDB_V2_STATEMENT_TYPE_MERGE_INTO && step.type != DUCKDB_V2_STATEMENT_TYPE_EXPLAIN &&
        step.type != DUCKDB_V2_STATEMENT_TYPE_TRANSACTION) {
      ++state_epoch_;
    }
  };

  // One statement: its execution has the statement's id. Several: each is numbered by
  // its place in the script (q_....1, q_....2, ...), commands included.
  if (steps.size() == 1 && !steps[0].command) {
    // Across the cluster's nodes, when the planner can and the mode allows: the merge runs
    // here under the statement's own name, id and record; its fragments run on every node
    // as this principal (hardcharger_cluster_fragments).
    DistributedPlan distributed;
    std::optional<DistributedInsert> insert;
    std::optional<DistributedModify> modify;
    bool race = false;
    auto plan_statement = [&] {
      // The planner binds the statement as its caller, before the run that checks it. What the
      // session's guard will refuse before a statement is bound is not planned: it goes on to
      // be refused, audited and recorded where every statement is, as on one node.
      if (guard_ && runtime_.cluster != nullptr && !has_parameters && DistributionMode() != 0 && !guard_->MayBind(sql)) {
        return;
      }
      if (steps[0].type == DUCKDB_V2_STATEMENT_TYPE_SELECT && !has_parameters) {
        RaceSkip skip;
        race = RaceCandidate(sql, &skip);
        if (!skip.run_on.empty()) {
          Log(LogLevel::kDebug, "no race", {{"session_id", id_}, {"run_on", skip.run_on}, {"why", skip.why}});
        }
        // Too small for the cluster to win: this node alone, nothing planned across the nodes.
        if (!race && skip.run_on == "cluster") {
          // Too big to race: across the nodes whenever the plan has a stage there (force's
          // choice), unless one node is estimated at well under its cost; else as auto plans it.
          try {
            distributed = DistributedRewriteIn(sql, 2, kTooBigOneNodeMargin);
          } catch (const Error&) {
            distributed = DistributedRewrite(sql);
          }
        } else if (!race && skip.run_on != "one node") {
          distributed = DistributedRewrite(sql);
        }
      } else if (steps[0].type == DUCKDB_V2_STATEMENT_TYPE_INSERT && !has_parameters) {
        insert = PlanDistributedInsert(*steps[0].piece);
      } else if (steps[0].type == DUCKDB_V2_STATEMENT_TYPE_CREATE && !has_parameters) {
        insert = PlanDistributedCreate(*steps[0].piece);
      } else if ((steps[0].type == DUCKDB_V2_STATEMENT_TYPE_DELETE || steps[0].type == DUCKDB_V2_STATEMENT_TYPE_UPDATE ||
                  steps[0].type == DUCKDB_V2_STATEMENT_TYPE_MERGE_INTO) &&
                 !has_parameters) {
        modify = PlanDistributedModify(*steps[0].piece);
      } else if (steps[0].type == DUCKDB_V2_STATEMENT_TYPE_COPY && !has_parameters) {
        insert = PlanDistributedCopy(*steps[0].piece);
      }
    };
    plan_statement();
    auto catalog_change = BeginCatalogChange(steps[0].type);
    PrepareClusterDrop(steps[0].type, *steps[0].piece);
    auto outcome = Track(ClassifyStatement(steps[0].type), tracked(0, sql), {.statement = statement_id, .execution = statement_id}, [&] {
      invalidate_state(steps[0]);
      const std::string_view to_run = distributed.merge_sql.empty() ? sql : std::string_view(distributed.merge_sql);
      if (modify || insert) {
        ReleaseStagesOnClose(modify ? modify->plan : insert->plan);
        try {
          return modify ? RunDistributedModify(*modify, statement_id) : RunDistributedInsert(*insert, statement_id);
        } catch (const DistributedWriteRefused& refused) {
          // The fallback needs no cluster slots. Stop and join its producers before running locally.
          if (auto execution = current_execution_.lock()) execution->SettleBeside(std::chrono::milliseconds(0));
          Log(LogLevel::kInfo,
              "distributed " + (modify ? modify->kind : std::string("write")) + " refused by the nodes: run here",
              {{"session_id", id_}, {"user", principal_.name}, {"where", refused.where}});
          return Guarded(
              sql, has_parameters,
              [&] {
#ifdef HARDCHARGER_TEST_HOOKS
                if (auto execution = current_execution_.lock())
                  WaitForTestStage(runtime_.cluster->options().node_name, R"({"test_stage":"local-write"})",
                                   execution->fragment_cancellation.get_token());
#endif
                return DuckDBSession::Execute(sql, parameters);
              },
              parameters);
        }
      }
      ReleaseStagesOnClose(distributed);
      return Guarded(to_run, has_parameters, [&] {
        if (distributed.pass_through && result_locations_) {
          if (auto passed = RunPassThrough(distributed, statement_id)) return std::move(*passed);
        }
        if (race) {
          if (auto raced = RunRace(sql, statement_id)) return std::move(*raced);
        }
        if (!distributed.merge_sql.empty()) {
          return RunPlaced(sql, distributed, DistributionMode());  // runs the plan's stages itself
        }
        return DuckDBSession::Execute(to_run, parameters);
      }, parameters);
    }, cluster_slot);
    FinishCatalogChanges(catalog_change);
    if (!catalog_change.sweep_fence) RecordClusterObject(steps[0].type, *steps[0].piece);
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
      invalidate_state(step);
      auto catalog_change = BeginCatalogChange(step.type);
      PrepareClusterDrop(step.type, *step.piece);
      const std::string_view text = step.piece->text;
      outcome = Track(step.type == DUCKDB_V2_STATEMENT_TYPE_TRANSACTION ? StatementKind::kOther
                                                                       : ClassifyStatement(step.type),
                      tracked(i, text), {.statement = statement_id, .execution = statement_id + "." + std::to_string(i + 1)}, [&] {
                        return Guarded(text, has_parameters,
                                       [&] { return DuckDBSession::Execute(text, parameters); });
                      }, cluster_slot);
      FinishCatalogChanges(catalog_change);
      if (!catalog_change.sweep_fence) RecordClusterObject(step.type, *step.piece);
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

int Session::DistributionMode() const {
  // Remote fragments do not inherit this connection's read-only guard. Keep its SQL
  // on the guarded connection, including writes that the engine must refuse.
  if (read_only_session()) return 0;
  const auto own = settings().distribution;
  return own ? *own : runtime_.distribution.load();
}

std::string Session::SessionStateDifference() {
  // A transaction: the other sessions don't see its uncommitted rows, and the race's
  // interrupt of the one-node run would abort it.
  if (Transaction() != chargewire::TransactionState::kNone) return "a transaction is open";
  // The other sessions hold every role of the principal (the token's).
  if (!active_role().empty()) return "SET ROLE " + active_role();
  if (state_epoch_ == 0) return {};  // nothing ran that leaves state behind: as it opened
  if (state_checked_epoch_ == state_epoch_) return state_difference_;
  // Session-scoped settings that change no answer, or that the other session gets anyway
  // (the schema, and a search path of just it: USE). Every other one set in this session (TimeZone, Calendar,
  // search_path, the Arrow output options, ...) is a difference.
  static constexpr std::string_view kSettings = R"SQL(
    SELECT coalesce(nullif(concat_ws('; ',
             CASE WHEN variables > 0 THEN 'session variables' END,
             CASE WHEN temporary > 0 THEN 'temporary objects' END,
             CASE WHEN settings IS NOT NULL THEN 'session settings: ' || settings END), ''), 'fresh')
    FROM (SELECT
      (SELECT count(*) FROM duckdb_variables()) AS variables,
      (SELECT count(*) FROM duckdb_tables() WHERE temporary)
        + (SELECT count(*) FROM duckdb_views() WHERE temporary AND NOT internal)
        + (SELECT count(*) FROM duckdb_functions() WHERE database_name = 'temp' AND NOT internal)
        + (SELECT count(*) FROM duckdb_sequences() WHERE temporary)
        + (SELECT count(*) FROM duckdb_types() WHERE database_name = 'temp' AND NOT internal) AS temporary,
      (SELECT string_agg(name, ', ' ORDER BY name) FROM duckdb_settings()
        WHERE scope = 'LOCAL'
          AND name NOT IN ('schema', 'enable_progress_bar', 'enable_progress_bar_print', 'progress_bar_time',
                           'enable_profiling', 'profile_output', 'profiling_coverage', 'profiling_output',
                           'profiling_mode', 'profiling_renderer_settings', 'custom_profiling_settings',
                           'tracked_metrics', 'streaming_buffer_size', 'max_streaming_buffer_size',
                           'operator_memory_limit')
          AND NOT (name = 'search_path' AND coalesce(value, '') IN ('', current_database() || '.' || current_schema()))
          AND NOT (name = 'current_dialect' AND value IS NULL)
          AND NOT (name = 'active_grammar_extensions' AND value = '[]')
          AND NOT (name = 'arrow_output_version' AND value = '1.5')) AS settings))SQL";  // the peers' own (kPeerSessionSetup)
  std::string found;
  try {
    // As the server: a store user's grants don't reach these catalog functions, and the
    // answer is this session's own state.
    found = ServerQueryText(connection(), std::string(kSettings));
  } catch (const std::exception& e) {
    found = std::string("the session's state could not be read: ") + e.what();
  }
  if (found == "fresh") found.clear();
  else if (found.empty()) found = "the session's state could not be read";
  state_checked_epoch_ = state_epoch_;
  state_difference_ = found;
  return found;
}

bool Session::RaceCandidate(std::string_view sql, RaceSkip* skip) {
  const int64_t delay = settings().race_delay_ms.value_or(1000);
  if (delay < 0 || DistributionMode() != 1 || runtime_.cluster == nullptr || !runtime_.mint_token) return false;
  if (principal_.claims.contains("cluster_node") || runtime_.draining) return false;
  if (std::search(sql.begin(), sql.end(), std::string_view("hardcharger_cluster_").begin(),
                  std::string_view("hardcharger_cluster_").end(), [](char a, char b) {
                    return std::tolower(static_cast<unsigned char>(a)) == b;
                  }) != sql.end()) {
    return false;  // a statement of the cluster's own machinery
  }
  if (runtime_.cluster->RankAmongLive().second < 2) return false;
  const auto key = std::hash<std::string_view>{}(sql);
  {
    std::lock_guard lock(execution_mutex_);
    for (const auto& [seen, sample] : race_samples_) {
      if (seen != key) continue;
      if (!sample.local_ms) return false;  // the cluster won or declined: plan as usual
      // One node answered past the head start. If it beat a cluster side that was still
      // running, planning the repeat distributed would hand it to the measured loser, at a
      // cost nothing bounds; racing again costs at most the one-node time, and the cluster
      // still wins whenever it has become the faster one. With no such measurement (the
      // cluster's side never started, or ended level), the planner decides.
      if (delay > 0 && *sample.local_ms >= delay && !sample.outran_cluster) return false;
    }
  }
  const int64_t race_memory = settings().race_delay_ms ? 0 : runtime_.cluster->options().memory_limit_bytes.value_or(0);
  if (!BoundedSelect(connection(), sql, race_memory)) return false;
  // The cluster's side answers from a fresh session: only when that gives the same answer.
  if (!SessionStateDifference().empty()) return false;
  {
    // The plan's own estimates rule out a race neither side can lose: too few rows for the
    // cluster to win anything (one node answers, nothing is planned across the nodes), or so
    // many that one node can't win (planned across the nodes at once). In between, or with no
    // estimate, the race measures it.
    PlannerContext context;
    context.connection = connection();
    // The upper bound weighs the rows the scans read, not the rows their filters keep: one node
    // reads every row of a table whatever its filters keep (TPC-DS Q13's store_sales, 2.9 billion
    // rows read for about 100 million kept by DuckDB's guess, raced and took 35 s on one node).
    if (const auto rows = PlanScanRows(context, sql)) {
      const int64_t min_rows = settings().race_min_rows.value_or(1000000);
      const int64_t max_rows = settings().race_max_rows.value_or(kDefaultRaceMaxRows);
      const std::string about = "its scans read about " + std::to_string(static_cast<int64_t>(rows->kept)) + " rows by the plan's estimate";
      // First: however few rows the filters keep, reading this many is not one node's work.
      if (max_rows > 0 && rows->read > static_cast<double>(max_rows)) {
        const std::string read = "its scans read about " + std::to_string(static_cast<int64_t>(rows->read)) + " rows of their tables";
        if (skip) *skip = {.run_on = "cluster", .why = read + ", more than hardcharger.race_max_rows (" + std::to_string(max_rows) + ")"};
        return false;
      }
      if (rows->kept < static_cast<double>(min_rows)) {
        if (skip) *skip = {.run_on = "one node", .why = about + ", fewer than hardcharger.race_min_rows (" + std::to_string(min_rows) + ")"};
        return false;
      }
    }
  }
  return true;
}

namespace {

// The one-node run's rows with the first batch already read (the race is decided by then).
class FirstBatchRead final : public arrow::RecordBatchReader {
 public:
  FirstBatchRead(std::shared_ptr<arrow::RecordBatchReader> rows, std::shared_ptr<arrow::RecordBatch> first)
      : rows_(std::move(rows)), first_(std::move(first)), ended_(first_ == nullptr) {}
  std::shared_ptr<arrow::Schema> schema() const override { return rows_->schema(); }
  arrow::Status ReadNext(std::shared_ptr<arrow::RecordBatch>* batch) override {
    if (first_) {
      *batch = std::move(first_);
      first_ = nullptr;
      return arrow::Status::OK();
    }
    if (ended_) {
      *batch = nullptr;
      return arrow::Status::OK();
    }
    return rows_->ReadNext(batch);
  }
  arrow::Status Close() override { return rows_->Close(); }

 private:
  std::shared_ptr<arrow::RecordBatchReader> rows_;
  std::shared_ptr<arrow::RecordBatch> first_;
  bool ended_;
};

// What the cluster's side of a race may hold of its answer: a race is for statements with
// small results, and the cluster's answer is read whole before it can win. Past this it
// gives up and the one-node run answers.
constexpr int64_t kRaceAnswerLimitBytes = 64ll << 20;

}  // namespace

std::optional<chargewire::StatementOutcome> Session::RunRace(std::string_view sql, const std::string& statement_id) {
  const int64_t delay = settings().race_delay_ms.value_or(1000);
  const auto key = std::hash<std::string_view>{}(sql);
  auto remember = [&](std::optional<int64_t> local_ms, bool outran_cluster = false) {
    std::lock_guard lock(execution_mutex_);
    std::erase_if(race_samples_, [&](const auto& item) { return item.first == key; });
    race_samples_.emplace_back(key, RaceSample{.local_ms = local_ms, .outran_cluster = outran_cluster});
    if (race_samples_.size() > 16) race_samples_.pop_front();
  };
  // The one-node run is this session's own statement, on its own connection: nothing added
  // to a small statement, every session setting as it is. The cluster's run is a session of
  // its own on this node, as this principal, that plans and runs the statement distributed
  // (its own stages); it starts only when the head start is over. RaceCandidate made sure
  // that a fresh session answers as this one does.
  ClusterRegistry* const cluster = runtime_.cluster;
  const std::string self = cluster->options().node_name;
  const std::string token = runtime_.mint_token(NodePrincipal());
  std::string setup = "USE " + SqlIdentifier(chargewire_duckdb::QueryText(connection(), "SELECT current_database()")) + "." +
                      SqlIdentifier(chargewire_duckdb::QueryText(connection(), "SELECT current_schema()")) +
                      "; SET hardcharger.distribution = 'cluster'; SET hardcharger.race_delay_ms = -1";
  // This contender plans and executes the user's query in a fresh session on the
  // same server. It inherits global defaults there. Replay only explicit overrides,
  // keeping its own routing and the tags identifying internal work.
  for (const auto& setting : hardcharger::Settings()) {
    if (!setting.get_session || setting.name == "distribution" || setting.name == "race_delay_ms" ||
        setting.name == "session_tag" || setting.name == "query_tag") continue;
    if (auto value = setting.get_session(*this)) {
      setup += "; SET hardcharger." + setting.name + " = " + SqlLiteral(*value);
    }
  }
  const auto began = std::chrono::steady_clock::now();
  auto elapsed_ms = [began] {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
  };
  struct Race {
    std::mutex mutex;
    std::condition_variable changed;
    bool local_done = false;
    bool cluster_won = false;
    std::shared_ptr<RemoteRun> remote;
  };
  auto race = std::make_shared<Race>();
  std::thread referee([this, race, cluster, token, self, setup, delay, query = std::string(sql)] {
    // Whatever goes wrong here (no thread for the run, no memory) means no cluster side:
    // the one-node run answers.
    try {
      {
        std::unique_lock lock(race->mutex);
        if (race->changed.wait_for(lock, std::chrono::milliseconds(delay), [&] { return race->local_done; })) return;
        race->remote = cluster->StartAs(token, InternalStatement(query), self, setup, kRaceAnswerLimitBytes);
      }
      for (;;) {
        std::shared_ptr<RemoteRun> remote;
        {
          std::lock_guard lock(race->mutex);
          if (race->local_done) return;
          remote = race->remote;
        }
        if (!remote->WaitFor(std::chrono::milliseconds(20))) continue;
        std::lock_guard lock(race->mutex);
        if (!race->local_done && remote->answer().table) {
          race->cluster_won = true;
          DuckDBSession::Interrupt();  // the one-node run, not the statement: interrupted_ stays false
        }
        return;
      }
    } catch (const std::exception& e) {
      Log(LogLevel::kWarning, "the cluster's side of a race could not run", {{"error", e.what()}});
    } catch (...) {
      Log(LogLevel::kWarning, "the cluster's side of a race could not run");
    }
  });
  auto finish = [&] {
    {
      std::lock_guard lock(race->mutex);
      race->local_done = true;
    }
    race->changed.notify_all();
    if (referee.joinable()) referee.join();
  };
  // The statement's document: the race is the whole plan (no stage of this execution ran).
  // cluster_side: "won", or how the cluster's side stood when the one-node answer came: "running"
  // (a measured loss, so the same statement races again) or "finished" (level, refused or failed).
  auto note = [&](bool cluster_won, bool outran = false) {
    NoteFragments("", {{"plan", "race"}, {"state", "succeeded"}, {"nodes", 1}, {"winner", cluster_won ? "cluster" : "one node"},
                       {"cluster_side", cluster_won ? "won" : outran ? "running" : "finished"},
                       {"head_start_ms", delay},
                       {"fragments", boost::json::array{boost::json::object{
                                         {"node", self}, {"state", cluster_won ? "succeeded" : "cancelled"}, {"race", "cluster"},
                                         {"won", cluster_won}, {"duration_ms", elapsed_ms()}}}}});
  };
  // The cancelled (or finished) cluster run goes to the registry's thread: waiting for it to
  // stop is nobody's latency.
  auto drop_remote = [&] {
    if (race->remote) cluster->DropRun(std::move(race->remote));
  };
  auto cluster_outcome = [&]() -> std::optional<chargewire::StatementOutcome> {
    if (!race->remote || !race->remote->done() || !race->remote->answer().table) return std::nullopt;
    remember(std::nullopt);
    note(true);
    Log(LogLevel::kInfo, "race won by the cluster",
        {{"session_id", id_}, {"user", principal_.name}, {"statement_id", statement_id}, {"ms", std::to_string(elapsed_ms())}});
    chargewire::StatementOutcome outcome;
    outcome.rows = std::make_shared<arrow::TableBatchReader>(race->remote->answer().table);
    drop_remote();
    return outcome;
  };
  // The one-node run streams: the race is over at its first batch (an aggregate's or a
  // sort's comes once all the work is done; a scan's comes at once, and the scan answers).
  // Nothing is held whole here.
  chargewire::StatementOutcome local;
  std::shared_ptr<arrow::RecordBatch> first;
  try {
    local = DuckDBSession::Execute(std::string(sql), boost::json::value());
    if (local.rows) {
      const arrow::Status status = local.rows->ReadNext(&first);
      if (!status.ok()) {
        if (status.message().starts_with("INTERRUPT Error:")) {
          throw Error(ErrorCode::kStatementCancelled, status.message(), "57014");
        }
        throw Error(ErrorCode::kExecutionError, status.message());
      }
    }
  } catch (...) {
    finish();
    if (!interrupted_.load()) {
      if (auto won = cluster_outcome()) return won;
    }
    drop_remote();
    throw;
  }
  const int64_t local_ms = elapsed_ms();  // time to the first batch, before referee cleanup
  finish();
  if (race->cluster_won) {
    // It finished first after all; the one-node run is let go.
    if (auto won = cluster_outcome()) return won;
  }
  const bool started = race->remote != nullptr;
  // The cluster's side said no (its plan stays on one node): the next run plans as usual.
  const bool declined = started && race->remote->done() && !race->remote->answer().table &&
                        race->remote->answer().error.find("hardcharger.distribution is cluster") != std::string::npos;
  const bool failed = started && race->remote->done() && !race->remote->answer().table && !declined;
  if (failed) {
    Log(LogLevel::kInfo, "the cluster's side of a race failed",
        {{"session_id", id_}, {"statement_id", statement_id}, {"error", race->remote->answer().error}});
  }
  // Still working when the one-node answer came: a measured loss, not a tie or a refusal.
  const bool outran = started && !race->remote->done();
  drop_remote();
  if (!failed) remember(declined ? std::nullopt : std::optional(local_ms), outran);
  if (started && !declined) note(false, outran);
  if (started) {
    Log(LogLevel::kInfo, "race won on one node",
        {{"session_id", id_}, {"user", principal_.name}, {"statement_id", statement_id}, {"ms", std::to_string(elapsed_ms())}});
  }
  if (local.rows) local.rows = std::make_shared<FirstBatchRead>(std::move(local.rows), std::move(first));
  return local;
}

namespace {

std::string JoinNames(const std::vector<std::string>& names) {
  std::string out;
  for (std::size_t i = 0; i < names.size(); ++i) out += (i == 0 ? "" : i + 1 == names.size() ? " and " : ", ") + names[i];
  return out;
}

}  // namespace

// Whether a node's Parquet file holds columns of these types as the table does: DuckDB writes
// a HUGEINT or UHUGEINT to Parquet as a DOUBLE, which the lake refuses to register (and which
// would lose digits). A write with one is written here, over the plan's result.
static bool NodeFilesKeep(const std::vector<std::string>& types) {
  return std::none_of(types.begin(), types.end(), [](const std::string& type) {
    std::string upper = type;
    for (auto& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return upper.find("HUGEINT") != std::string::npos;
  });
}

chargewire::StatementOutcome Session::RunPlaced(std::string_view sql, DistributedPlan plan, int mode) {
  const int64_t retries = settings().stage_retries.value_or(2);
  const std::string self = runtime_.cluster ? runtime_.cluster->options().node_name : std::string();
  std::vector<std::string> lost;
  // Only the placed plan's scans carry the snapshot pins, including scans
  // inside views. Rebinding the original SQL after a lost attempt could
  // silently read a concurrent commit on the surviving node.
  auto check_local_retry = [&] {
    if (!lost.empty() && !plan.snapshots.empty()) {
      throw Error(ErrorCode::kExecutionError, "the distributed statement lost " + JoinNames(lost) +
                                                  " and cannot preserve the original lake snapshot on a local retry");
    }
  };
  for (int64_t attempt = 0;; ++attempt) {
    std::string error;
    std::exception_ptr failure;
    try {
      // The plan's own stages first (its runtime filters): a node lost under one of them
      // costs a retry like any other, and a plan made again has stages of its own, under
      // ids of its own, that nothing has run yet.
      RunStages(plan, plan.replaceable_gathers_only && plan.local_replacements, attempt < retries);
      const auto bound = BindInternal(plan.merge_sql);
      NoteInternalSql("merge", bound);
      auto outcome = DuckDBSession::Execute(bound.sql, bound.parameters);
      // The first batch is read here: until it has gone to the caller, a lost node costs a
      // retry, not the statement. (A result stage that sorts or aggregates gives its first
      // batch at the end of the work, so that is the whole statement.)
      if (outcome.rows) {
        std::shared_ptr<arrow::RecordBatch> first;
        const arrow::Status status = outcome.rows->ReadNext(&first);
        if (!status.ok()) {
          if (status.message().starts_with("INTERRUPT Error:")) {
            throw Error(ErrorCode::kStatementCancelled, status.message(), "57014");
          }
          throw Error(ErrorCode::kExecutionError, status.message());
        }
        outcome.rows = std::make_shared<FirstBatchRead>(std::move(outcome.rows), std::move(first));
      }
      return outcome;
    } catch (const AdmissionUnsupported&) {
      // Acquiring the attempt failed before starting any stage. Auto can use
      // the caller's ordinary single-node execution against a mixed cluster.
      check_local_retry();
      return Guarded(sql, false, [&] { return DuckDBSession::Execute(sql, {}); });
    } catch (const Error& e) {
      if (e.code() == ErrorCode::kStatementCancelled || e.code() == ErrorCode::kStatementTimeout) throw;
      error = e.what();
      failure = std::current_exception();
    } catch (const std::exception& e) {
      error = e.what();
      failure = std::current_exception();
    }
    // The stages that fed exchanges between the nodes end with this run. When one of them
    // failed, that is why the statement did: what read its rows only says they stopped coming.
    if (auto execution = current_execution_.lock()) {
      // A reader may be told that rows stopped coming before the stage that sent them has said why: its
      // nodes answer within moments of each other, and that answer is waited for.
      const auto kind = StageFailureOf(error);
      const auto grace = std::chrono::milliseconds(kind != StageFailureKind::kDirect && !interrupted_.load() ? 5000 : 0);
      if (const auto [node, why] = execution->SettleBeside(grace);
          !why.empty() && !interrupted_.load() && StageFailureOf(why) >= kind) {
        static constexpr std::string_view kDenied = "permission_denied: ";
        if (why.starts_with(kDenied)) {
          throw Error(ErrorCode::kPermissionDenied, (node.empty() ? std::string() : "on node " + node + ": ") + why.substr(kDenied.size()),
                      "42501");
        }
        error = "stage on node " + (node.empty() ? std::string("(not named)") : node) + " failed: " + why;
        failure = std::make_exception_ptr(Error(ErrorCode::kExecutionError, error));
      }
    }
    if (interrupted_.load() || !ClusterNodeUnreachable(error)) {
      if (lost.empty()) std::rethrow_exception(failure);
      throw Error(ErrorCode::kExecutionError, "the distributed statement lost node" + std::string(lost.size() == 1 ? " " : "s ") +
                                                  JoinNames(lost) + " and ran again without " + (lost.size() == 1 ? "it" : "them") +
                                                  "; then it failed: " + error);
    }
    const auto named = ClusterLostNodeNamedIn(error, plan.nodes, self);
    std::vector<std::string> newly;
    for (const auto& node : named)
      if (std::find(lost.begin(), lost.end(), node) == lost.end()) newly.push_back(node);
    if (newly.empty() || attempt >= retries) {
      for (const auto& node : newly) lost.push_back(node);
      throw Error(ErrorCode::kExecutionError,
                  "the distributed statement lost node" + std::string(lost.size() == 1 ? " " : "s ") +
                      (lost.empty() ? std::string("(not named)") : JoinNames(lost)) + " and gave up after " +
                      std::to_string(attempt) + " retr" + (attempt == 1 ? "y" : "ies") + " (hardcharger.stage_retries is " +
                      std::to_string(retries) + "): " + error);
    }
    for (const auto& node : newly) lost.push_back(node);
    Log(LogLevel::kWarning, "distributed statement lost a node: planned again without it",
        {{"session_id", id_}, {"user", principal_.name}, {"lost", JoinNames(lost)}, {"attempt", std::to_string(attempt + 1)},
         {"error", error}});
    // Planned again without the lost nodes, every lake at the snapshot the first run read:
    // every stage is a read at a pinned snapshot, so running it again gives the same rows.
    DistributedPlan again;
    std::string why;
    retry_without_ = lost;
    retry_snapshots_ = plan.snapshots;
    try {
      again = DistributedRewrite(sql);
    } catch (const std::exception& e) {
      why = e.what();
    }
    retry_without_.clear();
    retry_snapshots_.clear();
    if (again.merge_sql.empty()) {
      if (mode == 1) {
        check_local_retry();
        Log(LogLevel::kInfo, "distributed statement lost a node: runs on one node",
            {{"session_id", id_}, {"lost", JoinNames(lost)}, {"why", why}});
        return DuckDBSession::Execute(std::string(sql), boost::json::value());
      }
      throw Error(ErrorCode::kExecutionError, "the distributed statement lost node" + std::string(lost.size() == 1 ? " " : "s ") +
                                                  JoinNames(lost) + ", and can't be planned without " +
                                                  (lost.size() == 1 ? "it" : "them") + (why.empty() ? "" : ": " + why) + "; it failed: " + error);
    }
    for (auto& [id, label] : again.stage_labels) label.attempt = static_cast<int>(attempt) + 2;
    ReleaseStagesOnClose(again);
    plan = std::move(again);
  }
}

static void AddPlannerMember(PlannerContext& context, const ClusterMember& member) {
  const auto bytes = member.memory_limit_bytes.value_or(0);
  context.smallest_node_memory_bytes = context.nodes.empty() ? bytes : std::min(bytes, context.smallest_node_memory_bytes);
  context.bloom_memory_cap = std::min(context.bloom_memory_cap, BloomMemoryCap(bytes, member.threads.value_or(0)));
  context.nodes.push_back(member.node_name);
}

PlannerContext Session::PlannerContextHere() {
  PlannerContext context;
  context.connection = connection();
  context.unrestricted_admin = full_admin();
  context.catalog_type = [this](const std::string& catalog) {
    return chargewire_duckdb::QueryText(connection(), "SELECT type FROM duckdb_databases() WHERE database_name = " +
                                                          SqlLiteral(catalog));
  };
  if (runtime_.cluster != nullptr) {
    for (const ClusterMember& member : runtime_.cluster->Members()) {
      if ((member.source == "self" || runtime_.cluster->Alive(member)) && !member.node_name.empty()) {
        AddPlannerMember(context, member);
        if (member.source == "self") context.node_memory_bytes = member.memory_limit_bytes.value_or(0);
      }
    }
    std::sort(context.nodes.begin(), context.nodes.end());
    context.nodes.erase(std::unique(context.nodes.begin(), context.nodes.end()), context.nodes.end());
    // Planning again after a lost node (RunPlaced): without it, whatever the membership says yet.
    std::erase_if(context.nodes, [this](const std::string& node) {
      return std::find(retry_without_.begin(), retry_without_.end(), node) != retry_without_.end();
    });
    context.node = runtime_.cluster->options().node_name;
    // Stages send each other rows between the nodes when every one of them takes them.
    if (runtime_.exchange != nullptr) context.exchange_statement = runtime_.exchange->PlanStatementFor(context.nodes);
  }
  context.pinned_snapshots = retry_snapshots_;
  // Stages can be planned (EXPLAIN DISTRIBUTED) outside a cluster too; they run only in one.
  context.stage_prefix = RandomStagePrefix();
  context.stage_memory_bytes = runtime_.stages.memory_bytes();
  context.exchange_bloom = settings().exchange_bloom.value_or(true);
  context.ndv_estimates = settings().ndv_estimates.value_or(true);
  context.ndv_background = settings().ndv_background.value_or(true);
  context.exchange_bloom_max_bytes = settings().exchange_bloom_max_bytes.value_or(runtime_.exchange_bloom_max_bytes.load());
  context.declare_stage = [this](const std::string& id, std::shared_ptr<arrow::Table> shape) {
    runtime_.stages.Put(id, StageOwnerOf(NodePrincipal()), std::move(shape), true);
  };
  return context;
}

void Session::RefuseTooManyParts(DistributedPlan& plan, bool write_source) {
  if (!plan.eligible || runtime_.cluster == nullptr) return;
  std::string node;
  int parts = StagePartsOnBusiestNode(plan, runtime_.cluster->options().node_name, &node);
  if (parts <= kMaxStagePartsPerNode) return;
  if (plan.local_replacements && !plan.replacement_slots.empty()) {
    // Before dropping every spare, try covering one lost peer across all concurrent
    // readers. The cap is per gather even when admission grants this request in full.
    if (!write_source && plan.replaceable_gathers_only && !plan.merges_partial_aggregate &&
        plan.replacement_slots_per_peer > 0) {
      const auto& self = runtime_.cluster->options().node_name;
      auto& slots = plan.replacement_slots.at(self);
      const int full = slots;
      slots = plan.replacement_slots_per_peer;
      if (StagePartsOnBusiestNode(plan, self) <= kMaxStagePartsPerNode) {
        plan.one_replacement_per_gather = true;
        return;
      }
      slots = full;
    }
    // Without the slots for running lost shares here, it may fit: distributed, a lost node
    // then retries the statement (as a stage that reads an exchange always does).
    plan.local_replacements = false;
    const int without = StagePartsOnBusiestNode(plan, runtime_.cluster->options().node_name, &node);
    if (without <= kMaxStagePartsPerNode) {
      Log(LogLevel::kInfo, "distributed without local replacement slots",
          {{"session_id", id_},
           {"user", principal_.name},
           {"parts_with_replacements", std::to_string(parts)},
           {"parts", std::to_string(without)},
           {"node", node}});
      return;
    }
    parts = without;
  }
  plan.eligible = false;
  plan.reason = "the plan would run " + std::to_string(parts) + " stage parts at once on node " + node +
                ", more than the " + std::to_string(kMaxStagePartsPerNode) + " one statement may hold on a node";
  Log(LogLevel::kInfo, "not distributed", {{"session_id", id_}, {"user", principal_.name}, {"why", plan.reason}});
}

// Shapes the planning declared for stages the plan does not run (a nested plan that failed,
// and was staged as written instead): let go at once.
void Session::ReleaseOrphanStages(const DistributedPlan& plan) {
  for (const std::string& id : plan.declared) {
    const bool runs = std::any_of(plan.stages.begin(), plan.stages.end(), [&](const DistributedStage& s) { return s.id == id; });
    if (!runs) runtime_.stages.Remove(id);
  }
}

std::optional<chargewire::StatementOutcome> Session::RunPassThrough(const DistributedPlan& plan, const std::string& statement_id) {
  if (runtime_.cluster == nullptr || !runtime_.mint_token || statement_id.empty()) return std::nullopt;
  ClusterRegistry* const cluster = runtime_.cluster;
  // Partition 0 is this node's share, the fragment run here (empty when this node took
  // none: the fragment keys the share by node name); the others' shares, in the plan's
  // order, are held on them under this session's and statement's ids.
  const std::string& self = cluster->options().node_name;
  std::vector<std::string> others;
  for (const std::string& node : plan.nodes) {
    if (node != self) others.push_back(node);
  }
  try {
    AdmitPlaced(plan);
  } catch (const AdmissionUnsupported&) {
    return std::nullopt;
  }
  const std::string token = runtime_.mint_token(NodePrincipal());
  const auto started_at = std::chrono::system_clock::now();
  const auto bound = BindInternal(plan.pass_through_sql);
  std::vector<HeldStatement> held = cluster->HoldAs(token, bound, others, id_ + "/" + statement_id, 1, TrackFragments("", plan.nodes, bound));
  std::vector<std::shared_ptr<void>> holds;
  auto observers = std::make_shared<std::vector<std::shared_ptr<void>>>();
  std::string refused;
  for (const HeldStatement& one : held) {
    if (one.hold) holds.push_back(one.hold);
    if (one.progress) observers->push_back(one.progress);
    if (!one.error.empty() && refused.empty()) refused = one.node_name + ": " + one.error;
  }
  if (!refused.empty()) {
    Log(LogLevel::kInfo, "pass-through declined: the shares merge here",
        {{"session_id", id_}, {"user", principal_.name}, {"statement_id", statement_id}, {"why", refused}});
    cluster->ReleaseLater(std::move(holds));  // what the other nodes already hold
    if (auto execution = current_execution_.lock()) execution->SettleBeside(std::chrono::milliseconds(0));
    return std::nullopt;
  }
  {
    boost::json::array fragments;
    fragments.push_back({{"node", self}, {"partition", 0}, {"state", "running"}, {"sql", LoggableSql(bound.sql, kInternalSqlLimit)}, {"parameters", InternalParameters(bound)}});
    for (std::size_t i = 0; i < held.size(); ++i) {
      fragments.push_back({{"node", held[i].node_name}, {"url", held[i].url}, {"client_url", held[i].client_url},
                           {"statement_id", held[i].statement_id}, {"sql", held[i].sql}, {"parameters", held[i].parameters}, {"partition", static_cast<int64_t>(i + 1)},
                           {"state", "held"}});
    }
    auto iso = [](std::chrono::system_clock::time_point at) {
      const std::time_t seconds = std::chrono::system_clock::to_time_t(at);
      std::tm utc = UtcTime(seconds);
      char buffer[32];
      return std::string(buffer, std::strftime(buffer, sizeof buffer, "%Y-%m-%dT%H:%M:%SZ", &utc));
    };
    NoteFragments("", {{"plan", "pass_through"}, {"nodes", static_cast<int64_t>(held.size() + 1)}, {"state", "running"},
                       {"started_at", iso(started_at)}, {"fragments", std::move(fragments)}});
  }
  Log(LogLevel::kInfo, "pass-through",
      {{"session_id", id_}, {"user", principal_.name}, {"statement_id", statement_id},
       {"nodes", std::to_string(held.size() + 1)}, {"source", plan.source}});
  chargewire::StatementOutcome outcome;
  try {
    outcome = DuckDBSession::Execute(bound.sql, bound.parameters);
  } catch (...) {
    cluster->ReleaseLater(std::move(holds));
    throw;
  }
  for (const HeldStatement& one : held) outcome.remote_partitions.push_back(one.client_url);
  // The shares go with the statement: when the client has let its result go (deleted,
  // expired, the session closed), the nodes' sessions close, from the registry's thread,
  // and the shares with them.
  outcome.on_release = [cluster, holds, observers, execution = current_execution_.lock()]() mutable {
    // A status callback can hold the execution briefly. Join it before releasing the
    // execution or its session; only the peer session cleanup may be deferred.
    observers->clear();
    execution.reset();
    cluster->ReleaseLater(std::move(holds));
  };
  return outcome;
}

static std::map<std::string, int> PlacedSlots(const DistributedPlan& plan, const std::string& self, bool replacements) {
  auto parts = StagePartsPerNode(plan, self, replacements);
  // Even a placement that sends all parts elsewhere has a local execution or result.
  auto& local = parts[self];
  local = std::max(1, local);
  return parts;
}

void Session::AdmitPlaced(const DistributedPlan& plan, bool replace_missing, bool can_retry) {
  if (!runtime_.cluster) throw Error(ErrorCode::kInternalError, "placed statement requires a cluster");
  if (const auto* grant = principal_.claims.if_contains(kAdmissionClaim); grant && grant->is_object()) {
    throw Error(ErrorCode::kExecutionError, "a reserved worker session cannot coordinate a nested plan");
  }
  const auto owner = current_execution_.lock();
  if (!owner) throw Error(ErrorCode::kInternalError, "placed statement requires an active execution");
  const auto& self = runtime_.cluster->options().node_name;
  // A partitioned result uses no gather readers. Keep the previous base-only
  // reservation for pass-through plans that exceed the all-peer part limit.
  const bool reserve_replacements = plan.local_replacements && (!plan.one_replacement_per_gather || replace_missing);
  auto parts = PlacedSlots(plan, self, reserve_replacements);
  const auto local = parts.at(self);
  for (const auto& [node, count] : parts) {
    if (count > kMaxStagePartsPerNode) throw Error(ErrorCode::kExecutionError, "placed statement exceeds the part limit on node " + node);
  }
  auto id = RandomUuid();
  GatherRecovery recovery;
  // On pressure, a final aggregate can replay before producing its first row.
  // A streaming gather can already have returned other peers' rows. Keep
  // enough local sessions to replace one lost share per concurrent reader.
  // A plan already capped at one spare per gather used to keep none. Preserve
  // its ability to run at base cost, even on its last attempt. Writes and
  // exchanges never take this reduction.
  const bool base_only = plan.merges_partial_aggregate || plan.one_replacement_per_gather;
  if (replace_missing && (can_retry || plan.one_replacement_per_gather) && !plan.replacement_slots.empty()) {
    const int base = PlacedSlots(plan, self, false).at(self);
    if (base_only) {
      recovery.required_slots = base;
    } else if (plan.replacement_slots_per_peer > 0) {
      recovery.required_slots = base + plan.replacement_slots_per_peer;
    }
  }
  std::shared_ptr<void> grants;
  AdmissionWait wait;
  wait.limit = std::chrono::seconds(
      settings().distribution_admission_timeout.value_or(runtime_.distribution_admission_timeout.load()));
  wait.elapsed = owner->admission_elapsed;
  wait.report = [&](const std::string& node, int slots, const AdmissionBlock& blocked) {
    {
      MutexLock lock(activity_mutex_);
      if (!activity_.queued_since_us) activity_.queued_since_us = NowMicros();
    }
    owner->AdmissionProgress(node, slots, blocked);
  };
  auto finish_wait = [&] {
    owner->admission_elapsed = wait.elapsed;
    {
      MutexLock lock(activity_mutex_);
      activity_.queued_since_us = 0;
    }
    owner->EndAdmissionWait();
  };
  try {
    grants = runtime_.cluster->Admit(id, parts, owner->fragment_cancellation.get_token(),
                                     replace_missing ? &recovery : nullptr, &wait);
  } catch (const AdmissionUnsupported& e) {
    finish_wait();
    if (DistributionMode() != 1) throw Error(ErrorCode::kExecutionError, e.what());
    throw;
  } catch (...) {
    finish_wait();
    throw;
  }
  finish_wait();
  json::object claim{{"node", runtime_.cluster->options().node_name}, {"id", std::move(id)}};
  if (!recovery.unavailable.empty()) claim["unavailable"] = json::value_from(recovery.unavailable);
  if (!recovery.reserved) {
    Log(LogLevel::kInfo,
        base_only ? "admitted without local replacement slots" : "admitted with one replacement per gather",
        {{"session_id", id_},
         {"requested", std::to_string(local)},
         {"granted", std::to_string(recovery.required_slots)}});
  }
  if (!reserve_replacements || (!recovery.reserved && base_only)) {
    claim["replacements"] = false;
  } else if (!recovery.reserved || plan.one_replacement_per_gather) {
    claim["one_replacement_per_gather"] = true;
  }
  owner->Reserve(std::move(claim), std::move(grants));
}

void Session::RunStages(const DistributedPlan& plan, bool replace_missing, bool can_retry) {
  AdmitPlaced(plan, replace_missing, can_retry);  // includes plans with only a gathered result and no feeding stage
  if (plan.stages.empty()) return;
  // The planner emits dependencies before consumers. Start each exchange at its place
  // in that order; materialized stages after it can then consume its streaming shares.
  // The execution owns the threads and joins them even if a later stage fails.
  const auto owner = current_execution_.lock();
  if (!owner) throw Error(ErrorCode::kInternalError, "stages require an active execution");
  const std::string token = runtime_.mint_token ? runtime_.mint_token(NodePrincipal()) : std::string();
  // The plan-based planner's exchanges between the nodes: a session of its own on every node
  // for each stage that reads or feeds one, opened with a claim only this node signs. The
  // stages the result gathers get theirs when hardcharger_cluster_fragments runs them.
  std::shared_ptr<PlanExchangeRun> exchanges;
  if (!plan.exchange_stages.empty()) {
    if (token.empty() || runtime_.exchange == nullptr || runtime_.cluster == nullptr) {
      throw Error(ErrorCode::kSqlError, "an exchange between nodes takes a cluster", "42501");
    }
    auto claims = runtime_.exchange->SignPlan(principal_.name, plan.exchange_statement, plan.nodes, plan.exchange_stages);
    std::vector<std::string> offered;
    for (const auto& [stage, label] : plan.gathered_exchange_readers) {
      runtime_.exchange->OfferClaim(label, principal_.name, OriginSessionId(), claims.claims.at(stage));
      offered.push_back(label);
    }
    exchanges = std::make_shared<PlanExchangeRun>(runtime_, NodePrincipal(), id_, std::move(claims), plan.nodes, std::move(offered),
                                                  ExecutionCancellation());
    owner->RunBeside(exchanges);
  }
  // The feed stages' ends, for the stages that test a runtime filter one of them builds in its sink; and those
  // filters, each merged once, by whichever of its probes gets there first.
  std::map<int, std::shared_ptr<FeedEnd>> feed_ends;
  std::map<std::string, std::shared_ptr<SinkFilterMerge>> sink_merges;
  for (const DistributedStage& stage : plan.stages) {
    if (stage.feed) {
      if (!exchanges) throw Error(ErrorCode::kInternalError, "a stage feeds an exchange the plan does not describe");
      auto bound = BindInternal(stage.fragment_sql);
      bound.cancellation = exchanges->stop_token();
      NoteInternalSql("stage", bound, stage.id);
      auto ended = std::make_shared<FeedEnd>();
      feed_ends[stage.plan_stage] = ended;
      std::vector<SinkFilterWait> waits;
      for (const auto& filter : stage.sink_filters) {
        auto end = feed_ends.find(filter.stage);
        if (end == feed_ends.end()) throw Error(ErrorCode::kInternalError, "a stage tests a runtime filter of a stage that does not run before it");
        auto& merge = sink_merges[filter.id];
        if (!merge) merge = std::make_shared<SinkFilterMerge>();
        waits.push_back({filter, end->second, merge,
                         BindInternal("SELECT f FROM hardcharger_cluster_stage(" + SqlLiteral(filter.part_id) + ", NULL)")});
      }
      std::vector<uint32_t> reads;
      for (const PlanStage& described : plan.exchange_stages)
        if (described.id == stage.plan_stage)
          for (const PlanExchange& in : described.in) reads.push_back(in.number);
      exchanges->Start([this, stage, bound = std::move(bound), stage_token = exchanges->TokenOf(stage.plan_stage), execution = owner.get(),
                        ended, waits = std::move(waits), token, stop = exchanges->stop_token()] {
        std::pair<std::string, std::string> failed;
        try {
          failed = AwaitSinkFilters(waits, token, stage.nodes, stop);
          if (failed.second.empty()) failed = RunFeedingStage(stage, bound, stage_token, *execution);
        } catch (const std::exception& e) {
          failed = {"", e.what()};
        }
        ended->Set(failed.second.empty());
        return failed;
      }, static_cast<uint32_t>(stage.plan_stage), std::move(reads));
      continue;
    }
    const auto began = std::chrono::steady_clock::now();
    const auto began_at = std::chrono::system_clock::now();
    std::shared_ptr<arrow::Table> table;
    std::optional<std::pair<int64_t, int64_t>> streamed;  // rows, bytes of a stage kept as it was read
    {
      const auto bound = BindInternal(stage.sql);
      NoteInternalSql("stage", bound, stage.id);
      auto outcome = Guarded(stage.sql, false, [&] { return DuckDBSession::Execute(bound.sql, bound.parameters); });
      if (outcome.rows) {
        // Batch by batch into the store, which keeps them in memory while the budget
        // allows and in a file past it: never the whole stage on the heap first.
        try {
          streamed = runtime_.stages.PutStream(stage.id, StageOwnerOf(NodePrincipal()), outcome.rows);
        } catch (const Error&) {
          throw;
        } catch (const std::exception& e) {
          throw Error(ErrorCode::kExecutionError, "stage " + stage.id + " (" + stage.what + "): " + e.what());
        }
        outcome.rows.reset();
      } else {
        table = arrow::Table::MakeEmpty(arrow::schema({})).ValueOrDie();
      }
    }
    if (!streamed) runtime_.stages.Put(stage.id, StageOwnerOf(NodePrincipal()), table, false);
    for (const DistributedStage& earlier : plan.stages) {
      if (&earlier == &stage) break;
      runtime_.stages.Touch(earlier.id);  // still needed by what follows
    }
    Log(LogLevel::kInfo, "stage",
        {{"session_id", id_}, {"user", principal_.name}, {"stage", stage.id}, {"what", stage.what},
         {"distributed", stage.distributed ? "true" : "false"},
         {"rows", std::to_string(streamed ? streamed->first : table->num_rows())},
         {"bytes", std::to_string(streamed ? streamed->second : ClusterStages::Bytes(table))},
         {"duration_ms", std::to_string(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count())}});
    // A plan-based stage of the asking node alone (a runtime filter built from rows only it
    // has): in the document as a fragment of this node, so the stage shows on the timeline
    // (a stage on the nodes shows through hardcharger_cluster_fragments).
    if (auto label = plan.stage_labels.find(stage.id); label != plan.stage_labels.end() && !label->second.on_nodes && runtime_.cluster) {
      auto iso = [](std::chrono::system_clock::time_point time) {
        const std::string literal = SqlTimestamp(time);
        const auto close = literal.find('\'', 1);
        return close == std::string::npos ? literal : literal.substr(1, close - 1);
      };
      NoteFragments(stage.id, {{"plan", "fragments"}, {"nodes", 1}, {"state", "merging"}, {"started_at", iso(began_at)},
                               {"finished_at", iso(std::chrono::system_clock::now())},
                               {"fragments", json::array{json::object{
                                                 {"node", runtime_.cluster->options().node_name}, {"state", "succeeded"},
                                                 {"rows", streamed ? streamed->first : table->num_rows()},
                                                 {"arrow_bytes", streamed ? streamed->second : ClusterStages::Bytes(table)},
                                                 {"duration_ms", static_cast<int64_t>(std::chrono::duration<double, std::milli>(
                                                                                          std::chrono::steady_clock::now() - began)
                                                                                          .count())}}}}});
    }
  }
}

// Before a feed stage that tests runtime filters built in the sinks of earlier feed stages: waits for each of
// those stages to end on every node, then merges the nodes' filters (each kept on its node under its part id)
// into one row kept here under the filter's id, where the probe reads it, once per filter. A node whose filter
// cannot be read (it sent no rows, or is gone) makes the filter pass every row: a filter only ever drops rows
// that cannot join, never decides the answer. The node that failed and its error when the stage must not start
// (a stage it waits for failed, or the statement stops).
std::pair<std::string, std::string> Session::AwaitSinkFilters(const std::vector<SinkFilterWait>& waits, const std::string& token,
                                                              const std::vector<std::string>& nodes, std::stop_token stop) {
  for (const auto& wait : waits) {
    if (!wait.ended->Wait(stop)) return {"", "cancelled: the stage that builds its runtime filter did not end"};
  }
  for (const auto& wait : waits) {
    std::call_once(wait.merge->once, [&] {
      std::vector<std::optional<std::string>> parts;
      bool readable = true;
      for (const NodeAnswer& answer : runtime_.cluster->AskAs(token, wait.fetch, true, nullptr, nodes)) {
        if (!answer.error.empty() || !answer.table || answer.table->num_rows() != 1 || answer.table->num_columns() != 1) {
          readable = false;
          Log(LogLevel::kWarning, "stage: a node's runtime filter could not be read; the filter passes every row",
              {{"session_id", id_}, {"filter", wait.filter.id}, {"node", answer.node_name}, {"error", answer.error}});
          break;
        }
        const auto scalar = answer.table->column(0)->GetScalar(0).ValueOrDie();
        if (!scalar->is_valid) {
          parts.emplace_back(std::nullopt);
        } else if (auto* binary = dynamic_cast<const arrow::BaseBinaryScalar*>(scalar.get())) {
          parts.emplace_back(std::string(binary->view()));
        } else if (auto* view = dynamic_cast<const arrow::BinaryViewScalar*>(scalar.get())) {
          parts.emplace_back(std::string(view->view()));
        } else {
          readable = false;
          break;
        }
      }
      const auto merged = readable ? MergeRuntimeFilterBlobs(parts) : std::optional<std::string>(RuntimeFilterBlob(nullptr, 0));
      arrow::BinaryBuilder column;
      (void)(merged ? column.Append(*merged) : column.AppendNull());
      auto schema = arrow::schema({arrow::field("f", arrow::binary())});
      runtime_.stages.Put(wait.filter.id, StageOwnerOf(NodePrincipal()), arrow::Table::Make(schema, {column.Finish().ValueOrDie()}), false);
    });
  }
  return {};
}

// A stage that feeds an exchange between the nodes: its statement on every node of the
// stage at once (on this node alone when it is a stage of the asking node), each in a stage
// session whose rows go to the nodes the exchange names and none of which come back here.
// The node that failed and its error ("" both: none); a node that could not be reached is
// named in the error, which costs the statement a retry without it (RunPlaced).
std::pair<std::string, std::string> Session::RunFeedingStage(const DistributedStage& stage, const InternalStatement& query,
                                                             const std::string& token, Execution& execution) {
  const auto began = std::chrono::steady_clock::now();
  const auto started_at = std::chrono::system_clock::now();
  auto IsoTime = [](std::chrono::system_clock::time_point time) {
    const std::string literal = SqlTimestamp(time);
    const auto close = literal.find('\'', 1);
    return close == std::string::npos ? literal : literal.substr(1, close - 1);
  };
  auto describe = [&](const std::vector<NodeAnswer>& answers, bool finished) {
    boost::json::array fragments;
    for (const auto& answer : answers) {
      boost::json::object fragment{{"node", answer.node_name}, {"url", answer.url}};
      if (!answer.statement_id.empty()) fragment["statement_id"] = answer.statement_id;
      if (!answer.sql.empty()) fragment["sql"] = answer.sql;
      if (!answer.parameters.empty()) fragment["parameters"] = answer.parameters;
      if (!finished) {
        fragment["state"] = "running";
      } else {
        fragment["state"] = answer.error.empty() ? "succeeded" : "failed";
        fragment["duration_ms"] = static_cast<int64_t>(answer.duration_ms);
        if (!answer.error.empty()) fragment["error"] = answer.error;
      }
      fragments.push_back(std::move(fragment));
    }
    boost::json::object document{{"plan", "fragments"}, {"nodes", static_cast<int64_t>(answers.size())},
                                 {"state", finished ? "merging" : "running"},
                                 {"started_at", IsoTime(started_at)}, {"fragments", std::move(fragments)}};
    if (finished) document["finished_at"] = IsoTime(std::chrono::system_clock::now());
    execution.SetDistributionPart(stage.id, std::move(document));
  };
  const std::vector<std::string> on = stage.on_nodes ? stage.nodes : std::vector<std::string>{runtime_.cluster->options().node_name};
  std::vector<NodeAnswer> answers = runtime_.cluster->AskAs(
      token, query, true, [&](const std::vector<NodeAnswer>& about_to) { describe(about_to, false); }, on, 1,
      [&](const std::string& node, const boost::json::object& progress) { execution.FragmentProgress(stage.id, node, progress); },
      0, true, stage.id);
  describe(answers, true);
  std::pair<std::string, std::string> failed;
  if (const auto* cause = FeedingStageFailure(answers)) failed = {cause->node_name, cause->error};
  LogFields fields{{"session_id", id_}, {"user", principal_.name}, {"stage", stage.id}, {"what", stage.what},
                   {"exchange", "true"}, {"nodes", std::to_string(answers.size())},
                   {"duration_ms", std::to_string(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count())}};
  if (!failed.second.empty()) fields.emplace_back("error", "node " + failed.first + ": " + failed.second);
  Log(failed.second.empty() ? LogLevel::kInfo : LogLevel::kWarning, failed.second.empty() ? "stage" : "stage: a stage that feeds an exchange failed", fields);
  return failed;
}

void Session::ReleaseStagesOnClose(const DistributedPlan& plan) {
  if (!plan.stage_labels.empty()) {
    if (auto execution = current_execution_.lock()) {
      std::map<std::string, boost::json::object> labels;
      for (const auto& [id, label] : plan.stage_labels) {
        boost::json::object entry{{"what", label.what}, {"kind", label.kind}};
        if (label.rows >= 0) entry["estimated_rows"] = static_cast<int64_t>(label.rows);
        if (!label.filters.empty()) entry["filters"] = boost::json::value_from(label.filters);
        if (label.attempt > 1) entry["attempt"] = label.attempt;
        if (!label.on_nodes) entry["on_nodes"] = false;
        labels[id] = std::move(entry);
      }
      execution->NoteStages(labels, plan.planner);
    }
  }
  if (plan.stages.empty()) return;
  if (auto execution = current_execution_.lock()) {
    std::map<std::string, boost::json::object> names;
    for (const DistributedStage& stage : plan.stages) {
      if (!plan.stage_labels.contains(stage.id)) names[stage.id] = {{"what", stage.what}};
    }
    execution->NoteStages(names, plan.planner);
  }
  std::vector<std::string> ids;
  for (const DistributedStage& stage : plan.stages) {
    ids.push_back(stage.id);
    for (const auto& filter : stage.sink_filters) ids.push_back(filter.id);  // merged here when its probe started
  }
  OnExecutionClose([runtime = &runtime_, ids = std::move(ids)] {
    for (const std::string& id : ids) runtime->stages.Remove(id);
  });
}

// The merge statement to run instead of `sql`, or empty: no cluster, distribution off, one
// live node (unless forced), or a statement the planner does not take (forced: an error
// naming why, which is what tests and people assert on).
DistributedPlan Session::DistributedRewrite(std::string_view sql) {
  if (DistributionMode() != 3) return DistributedRewriteIn(sql, DistributionMode());
  // The cluster or nothing (the race's cluster side): the plan with a stage on the nodes
  // whenever there is one. The race measures whether it pays, which its estimates can't tell.
  DistributedPlan plan;
  try {
    plan = DistributedRewriteIn(sql, 2);
  } catch (const Error& e) {
    // A statement the caller may not run is refused as on one node, in every mode.
    if (e.code() == ErrorCode::kPermissionDenied) throw;
    plan = {};
  }
  if (plan.merge_sql.empty()) {
    throw Error(ErrorCode::kSqlError, "hardcharger.distribution is cluster, and this statement stays on one node", "0A000");
  }
  return plan;
}

DistributedPlan Session::DistributedRewriteIn(std::string_view sql, int mode, double one_node_margin) {
  if (runtime_.cluster == nullptr || mode == 0 || principal_.claims.contains("cluster_node")) return {};
  // A statement that already takes this node's share (a fragment, or someone's own
  // by-hand distribution) is never split again.
  if (std::search(sql.begin(), sql.end(), std::string_view("hardcharger_cluster_rank").begin(),
                  std::string_view("hardcharger_cluster_rank").end(), [](char a, char b) {
                    return std::tolower(static_cast<unsigned char>(a)) == b;
                  }) != sql.end()) {
    return {};
  }
  // A draining node runs what its sessions still send on its own: the others count it
  // out, so its rank and theirs would not agree on who takes which share.
  if (runtime_.draining) return {};
  const auto [rank, size] = runtime_.cluster->RankAmongLive();
  if (size < 2 && mode != 2) return {};
  if (const std::string why = SessionStateDifference(); !why.empty()) {
    if (mode == 2) {
      throw Error(ErrorCode::kSqlError, "hardcharger.distribution is force, and this statement can't be distributed: " + why, "0A000");
    }
    Log(LogLevel::kInfo, "not distributed", {{"session_id", id_}, {"user", principal_.name}, {"why", why}});
    return {};
  }
  auto context = PlannerContextHere();
  context.one_node_margin = one_node_margin;
  // On retry the context already excludes lost workers and pins the original
  // snapshots. Recheck costs on the survivors before declining distribution.
  context.reconsider_local = mode == 1 && !settings().ndv_estimates;
  // Too big to race: planned once its distinct-count sketches are in (taken now, over the nodes,
  // if missing). Its choice of one node or many rests on them, and taking them costs seconds of
  // a statement that reads billions of rows: TPC-DS Q67 at SF1000 on fresh nodes, planned on
  // DuckDB's guess of its groups, took 630 s across the nodes; sketched first (3 s), one node.
  if (one_node_margin > 0) context.ndv_background = false;
  DistributedPlan plan = PlanByPlacement(context, sql, mode == 2);
  ReleaseOrphanStages(plan);
  RefuseTooManyParts(plan);
  auto declined = [&] {
    // Its stages were declared (their shapes) for the planning: let go now.
    for (const DistributedStage& stage : plan.stages) runtime_.stages.Remove(stage.id);
    return DistributedPlan{};
  };
  if (!plan.eligible) {
    if (mode == 2 && one_node_margin <= 0) {
      declined();
      throw Error(ErrorCode::kSqlError, "hardcharger.distribution is force, and this statement can't be distributed: " + plan.reason, "0A000");
    }
    return declined();
  }
  // Worth it? A source of one file (or none) can't be shared out unless by its rows, and a
  // small one is faster here than across the network: auto leaves those to one node; force
  // doesn't.
  if (mode != 2 && plan.NothingToShareOut()) return declined();
  if (mode != 2 && !plan.not_worth.empty()) {
    Log(LogLevel::kInfo, "not distributed", {{"session_id", id_}, {"user", principal_.name}, {"why", plan.not_worth}});
    return declined();
  }
  int distributed_stages = 0;
  for (const DistributedStage& stage : plan.stages) distributed_stages += stage.distributed ? 1 : 0;
  Log(LogLevel::kInfo, "distributed",
      {{"session_id", id_}, {"user", principal_.name}, {"source", plan.source}, {"nodes", std::to_string(context.nodes.size())},
       {"aggregates", std::to_string(plan.aggregates)}, {"groups", std::to_string(plan.groups)},
       {"stages", std::to_string(plan.stages.size())}, {"distributed_stages", std::to_string(distributed_stages)},
       {"parts_on_busiest_node", std::to_string(StagePartsOnBusiestNode(plan, runtime_.cluster->options().node_name))}});
  return plan;
}

// DELETE FROM <lake table> [AS alias] WHERE ..., or UPDATE <lake table> [AS alias] SET ...
// WHERE ...: the WHERE (and an UPDATE's new values) are evaluated across the nodes, each on
// its share of the table's files at the statement's snapshot, as `SELECT rowid [, values]`;
// the rows come to this node as a stage, and this node deletes or updates by row id. A
// USING or FROM clause, RETURNING, a tuple assignment, DEFAULT, or no WHERE at all (the
// whole table: one node does that best) is not one.
std::optional<Session::DistributedModify> Session::PlanDistributedModify(const Piece& piece, std::string* why, bool explain) {
  const int mode = DistributionMode();
  if (!explain && (runtime_.cluster == nullptr || mode == 0 || principal_.claims.contains("cluster_node"))) return std::nullopt;
  const auto& t = piece.tokens;
  if (t.empty()) return std::nullopt;
  const bool is_delete = t[0].IsWord("DELETE");
  const bool is_update = t[0].IsWord("UPDATE");
  const bool is_merge = t[0].IsWord("MERGE");
  if (!is_delete && !is_update && !is_merge) return std::nullopt;
  const std::string kind = is_delete ? "DELETE" : is_update ? "UPDATE" : "MERGE";
  auto refuse = [&](const std::string& reason) -> std::optional<DistributedModify> {
    if (why) *why = reason;
    if (!explain && mode == 2) {
      throw Error(ErrorCode::kSqlError, "hardcharger.distribution is force, and this " + kind + " can't be distributed: " + reason, "0A000");
    }
    return std::nullopt;
  };
  if (!explain) {
    const auto [rank, size] = runtime_.cluster->RankAmongLive();
    if (size < 2 && mode != 2) return std::nullopt;
  }
  if (const std::string why_state = SessionStateDifference(); !why_state.empty()) return refuse(why_state);
  if (const auto boundary = CallerWriteBoundary(piece.text); !boundary) {
    return std::nullopt;  // refused to the caller: as written, here, with the one-node refusal
  } else if (!boundary->empty()) {
    return refuse("for this caller, " + *boundary);
  }
  auto offset = [&](const Token& token) { return static_cast<std::size_t>(token.text.data() - piece.text.data()); };
  auto end_of = [&](const Token& token) { return offset(token) + token.text.size(); };
  std::size_t i = 1;
  if (is_delete) {
    if (i >= t.size() || !t[i].IsWord("FROM")) return refuse("not DELETE FROM");
    ++i;
  }
  if (is_merge) {
    if (i >= t.size() || !t[i].IsWord("INTO")) return refuse("not MERGE INTO");
    ++i;
  }
  // The target's name, as written.
  std::vector<std::string> parts;
  const std::size_t name_begin = i;
  std::size_t name_end = i;
  auto is_clause_word = [](const Token& token) {
    return token.IsWord("SET") || token.IsWord("WHERE") || token.IsWord("AS") || token.IsWord("USING") ||
           token.IsWord("FROM") || token.IsWord("RETURNING") || token.IsWord("ON") || token.IsWord("WHEN");
  };
  while (i < t.size() && (t[i].Is(DUCKDB_V2_TOKEN_TYPE_IDENTIFIER) || t[i].Is(DUCKDB_V2_TOKEN_TYPE_KEYWORD)) &&
         !is_clause_word(t[i])) {
    parts.push_back(t[i].Value());
    name_end = i + 1;
    if (i + 1 < t.size() && t[i + 1].text == ".") {
      i += 2;
      continue;
    }
    ++i;
    break;
  }
  if (parts.empty() || parts.size() > 3 || name_begin >= t.size()) return refuse("the target's name");
  const std::string target_text(piece.text.substr(offset(t[name_begin]), end_of(t[name_end - 1]) - offset(t[name_begin])));
  // An alias: AS x, or a bare identifier.
  std::string alias_text;
  if (i < t.size() && t[i].IsWord("AS")) {
    if (i + 1 >= t.size() || !t[i + 1].Is(DUCKDB_V2_TOKEN_TYPE_IDENTIFIER)) return refuse("the alias");
    alias_text = std::string(t[i + 1].text);
    i += 2;
  } else if (i < t.size() && t[i].Is(DUCKDB_V2_TOKEN_TYPE_IDENTIFIER) && !is_clause_word(t[i])) {
    alias_text = std::string(t[i].text);
    ++i;
  }
  for (std::size_t j = i; j < t.size(); ++j) {
    if (t[j].IsWord("RETURNING")) return refuse("RETURNING");
  }
  // A MERGE: USING <source> [AS s] ON <condition> WHEN ... (the clauses stay as written).
  std::string source_text, source_alias, merge_on_text, merge_rest_text;
  bool merge_inserts = false;  // a WHEN NOT MATCHED [BY TARGET] ... INSERT: unmatched source rows are needed too
  if (is_merge) {
    if (i >= t.size() || !t[i].IsWord("USING")) return refuse("not MERGE INTO ... USING");
    ++i;
    // The source: up to ON at the top level.
    int depth = 0;
    const std::size_t source_begin = i;
    std::size_t on_at = t.size();
    for (std::size_t j = i; j < t.size(); ++j) {
      if (t[j].text == "(") ++depth;
      if (t[j].text == ")") --depth;
      if (depth == 0 && t[j].IsWord("ON")) {
        on_at = j;
        break;
      }
      if (depth == 0 && t[j].IsWord("USING") && j > source_begin) return refuse("a join by USING (columns): write it as ON");
    }
    if (on_at == t.size() || on_at == source_begin) return refuse("the source or its ON condition");
    source_text = std::string(piece.text.substr(offset(t[source_begin]), end_of(t[on_at - 1]) - offset(t[source_begin])));
    // The source's name for the clauses: its alias, or a table's own name.
    if (on_at - source_begin >= 2 && t[on_at - 2].IsWord("AS") && t[on_at - 1].Is(DUCKDB_V2_TOKEN_TYPE_IDENTIFIER)) {
      source_alias = std::string(t[on_at - 1].text);
    } else if (t[on_at - 1].Is(DUCKDB_V2_TOKEN_TYPE_IDENTIFIER) && (on_at - source_begin == 1 || t[on_at - 2].text == "." ||
                                                                    t[on_at - 2].text == ")")) {
      source_alias = std::string(t[on_at - 1].text);
    }
    if (source_alias.empty()) return refuse("the source needs a name: a table, or a subquery with an alias");
    if (t[source_begin].text == "(" && t[on_at - 1].text == ")") return refuse("the source needs a name: a table, or a subquery with an alias");
    // The condition: up to the first WHEN at the top level.
    depth = 0;
    std::size_t when_at = t.size();
    for (std::size_t j = on_at + 1; j < t.size(); ++j) {
      if (t[j].text == "(") ++depth;
      if (t[j].text == ")") --depth;
      if (depth == 0 && t[j].IsWord("WHEN")) {
        when_at = j;
        break;
      }
    }
    if (when_at == t.size() || when_at == on_at + 1) return refuse("the ON condition or the WHEN clauses");
    merge_on_text = std::string(piece.text.substr(offset(t[on_at + 1]), end_of(t[when_at - 1]) - offset(t[on_at + 1])));
    merge_rest_text = std::string(piece.text.substr(offset(t[when_at])));
    for (std::size_t j = when_at; j + 2 < t.size(); ++j) {
      if (t[j].IsWord("NOT") && t[j + 1].IsWord("MATCHED") && !(t[j + 2].IsWord("BY") && j + 3 < t.size() && t[j + 3].IsWord("SOURCE"))) {
        merge_inserts = true;
      }
    }
    i = t.size();
  }
  // An UPDATE's assignments: column = expression, split at top-level commas, up to WHERE
  // (or FROM, which is not taken).
  std::vector<std::pair<std::string, std::string>> assignments;
  if (is_update) {
    if (i >= t.size() || !t[i].IsWord("SET")) return refuse("not UPDATE ... SET");
    ++i;
    int depth = 0;
    std::size_t item_begin = i;
    auto take = [&](std::size_t from, std::size_t to) -> bool {  // tokens [from, to)
      if (to - from < 3 || !t[from].Is(DUCKDB_V2_TOKEN_TYPE_IDENTIFIER) || t[from + 1].text != "=") return false;
      if (t[from + 2].IsWord("DEFAULT") && to - from == 3) return false;
      const std::string column = t[from].Value();
      const std::string expression(piece.text.substr(offset(t[from + 2]), end_of(t[to - 1]) - offset(t[from + 2])));
      assignments.emplace_back(column, expression);
      return true;
    };
    for (; i < t.size(); ++i) {
      if (t[i].text == "(") ++depth;
      if (t[i].text == ")") --depth;
      if (depth > 0) continue;
      if (t[i].text == ",") {
        if (!take(item_begin, i)) return refuse("an assignment that is not column = expression");
        item_begin = i + 1;
        continue;
      }
      if (t[i].IsWord("WHERE") || t[i].IsWord("FROM")) break;
    }
    if (!take(item_begin, i)) return refuse("an assignment that is not column = expression (a tuple, or DEFAULT)");
    if (i < t.size() && t[i].IsWord("FROM")) return refuse("UPDATE ... FROM");
  } else if (i < t.size() && t[i].IsWord("USING")) {
    return refuse("DELETE ... USING");
  }
  std::string where_text;
  if (!is_merge) {
    if (i >= t.size() || !t[i].IsWord("WHERE")) return refuse("no WHERE: the whole table changes, which one node does best");
    if (i + 1 >= t.size()) return refuse("an empty WHERE");
    where_text = std::string(piece.text.substr(offset(t[i + 1])));
  }

  DistributedModify modify;
  modify.kind = kind;
  // The table DuckDB's binder takes the name for, here (lake.t, main.t under USE, any case).
  const BoundTarget bound = BindWriteTarget(piece);
  if (bound.refused) {
    if (why) *why = bound.reason;
    return std::nullopt;  // DuckDB refuses it: as written, here, with its own error
  }
  if (!bound.target) return refuse(bound.reason);
  modify.catalog = bound.target->catalog;
  modify.schema = bound.target->schema;
  modify.table = bound.target->table;
  const std::string catalog_kind = chargewire_duckdb::QueryText(
      connection(), "SELECT type FROM duckdb_databases() WHERE database_name = " + SqlLiteral(modify.catalog));
  if (catalog_kind != "ducklake") return refuse("the target is not a DuckLake table (the nodes read its files, this node writes its delete files)");
  // The rows' SELECT: row ids, and an UPDATE's new values, from the target as written
  // (alias and all, so the WHERE and the values bind as they did). A MERGE's rows are the
  // matched pairs: the target row's id with the source row's columns.
  const std::string target_ref = alias_text.empty() ? std::string(t[name_end - 1].text) : alias_text;
  std::string select;
  if (is_merge) {
    // The source's columns by name (the planner takes no `*`), as the source names them.
    std::string columns;
    try {
      auto shape = chargewire_duckdb::QueryArrow(connection(), "SELECT * FROM " + source_text + " LIMIT 0");
      for (const auto& field : shape->schema()->fields()) {
        if (field->name() == "__hc_rowid") return refuse("the source has a column named __hc_rowid");
        columns += ", " + source_alias + "." + SqlIdentifier(field->name()) + " AS " + SqlIdentifier(field->name());
      }
    } catch (const std::exception& e) {
      return refuse(std::string("the source: ") + e.what());
    }
    if (columns.empty()) return refuse("the source has no columns");
    select = "SELECT " + target_ref + ".rowid AS __hc_rowid" + columns + " FROM " + target_text +
             (alias_text.empty() ? "" : " AS " + alias_text) + " JOIN " + source_text + " ON " + merge_on_text;
  } else {
    select = "SELECT rowid AS __hc_rowid";
    for (std::size_t a = 0; a < assignments.size(); ++a) {
      select += ", (" + assignments[a].second + ") AS __hc_set_" + std::to_string(a + 1);
    }
    select += " FROM " + target_text + (alias_text.empty() ? "" : " AS " + alias_text) + " WHERE " + where_text;
  }
  modify.rows_sql = select;
  // The transaction the change commits in, begun before the rows are found: the snapshot the
  // nodes find them at is this transaction's, so a writer that commits in between conflicts
  // at this one's commit (DuckLake's check), as it would against a one-node statement.
  if (!explain) modify.transaction = std::make_shared<WriteTransaction>(connection());
  PlannerContext context = PlannerContextHere();
  context.applied_by_row_id = !is_merge;
  modify.plan = PlanWriteSource(context, select, mode);
  ReleaseOrphanStages(modify.plan);
  auto drop_stages = [&] {
    for (const DistributedStage& stage : modify.plan.stages) runtime_.stages.Remove(stage.id);  // declared for the planning only
  };
  if (!modify.plan.eligible) {
    drop_stages();
    return refuse(modify.plan.reason);
  }
  if (!explain && mode != 2 && modify.plan.NothingToShareOut()) {
    drop_stages();
    return std::nullopt;
  }
  // The rows come to this node as one more stage, after whatever the WHERE needed first.
  DistributedStage rows;
  rows.id = context.stage_prefix + "-rows";
  rows.what = is_delete ? "the rows to delete" : is_update ? "the rows to update" : "the matched rows";
  rows.distributed = true;
  rows.fragment_sql = modify.plan.fragment_sql;
  rows.files = modify.plan.files;
  rows.nodes = modify.plan.nodes;
  // The plan's result stage is the rows, whatever it took to find them (it reads its own
  // stages).
  rows.sql = modify.plan.merge_sql;
  if (!modify.plan.rows_fragment_sql.empty()) {
    // What each node gives, under the rows' names (for EXPLAIN DISTRIBUTED).
    std::string named;
    for (std::size_t c = 0; c < modify.plan.result_names.size(); ++c) {
      named += (c ? ", c" : "c") + std::to_string(c) + " AS " + SqlIdentifier(modify.plan.result_names[c]);
    }
    modify.plan.fragment_sql = "SELECT " + named + " FROM (" + modify.plan.rows_fragment_sql + ") AS __hc_rows";
    rows.fragment_sql = modify.plan.fragment_sql;
  }
  modify.stage_id = rows.id;
  modify.plan.stages.push_back(rows);
  modify.plan.declared.push_back(rows.id);
  // What this node runs: the change by row id, over the stage.
  const std::string self = runtime_.cluster ? runtime_.cluster->options().node_name : std::string();
  const std::string stage_read = "hardcharger_cluster_stage(" + SqlLiteral(rows.id) + ", " + SqlLiteral(self) + ")";
  if (is_merge) {
    // The MERGE as written, over the matched pairs joined back by row id; with an INSERT
    // clause, the source rows that matched nothing come along with no row id, so they
    // match nothing here either. Target rows in no pair are "not matched by source".
    std::string using_source = "SELECT * FROM " + stage_read;
    if (merge_inserts) {
      using_source += " UNION ALL SELECT NULL::BIGINT AS __hc_rowid, * FROM (SELECT * FROM " + source_text +
                      " EXCEPT ALL SELECT * EXCLUDE (__hc_rowid) FROM " + stage_read + ") AS __hc_unmatched";
    }
    modify.statement_sql = "MERGE INTO " + target_text + (alias_text.empty() ? "" : " AS " + alias_text) + " USING (" + using_source +
                           ") AS " + source_alias + " ON " + target_ref + ".rowid = " + source_alias + ".__hc_rowid " + merge_rest_text;
  } else if (is_delete) {
    modify.statement_sql = "DELETE FROM " + target_text + (alias_text.empty() ? "" : " AS " + alias_text) + " WHERE " + target_ref +
                           ".rowid IN (SELECT __hc_rowid FROM " + stage_read + ")";
  } else {
    std::string sets;
    for (std::size_t a = 0; a < assignments.size(); ++a) {
      sets += (a ? ", " : "") + SqlIdentifier(assignments[a].first) + " = __hc_rows.__hc_set_" + std::to_string(a + 1);
    }
    modify.statement_sql = "UPDATE " + target_text + (alias_text.empty() ? "" : " AS " + alias_text) + " SET " + sets +
                           " FROM (SELECT * FROM " + stage_read + ") AS __hc_rows WHERE " + target_ref + ".rowid = __hc_rows.__hc_rowid";
  }
  return modify;
}

chargewire::StatementOutcome Session::RunDistributedModify(const DistributedModify& modify, const std::string& statement_id) {
  if (!runtime_.mint_token) throw Error(ErrorCode::kSqlError, "this server is in no cluster", "42501");
  const auto began = std::chrono::steady_clock::now();
  chargewire::StatementOutcome outcome;
  try {
    // The rows across the nodes (and what the WHERE needed first), kept here.
    try {
      RunStages(modify.plan);
    } catch (const AdmissionUnsupported& e) {
      throw DistributedWriteRefused{e.what()};
    } catch (const Error& e) {
      // Every node refusing the read for want of a privilege is not a failure of the
      // statement: under auto it runs here instead, as a plain statement would have.
      if (DistributionMode() != 2 && std::string_view(e.what()).find("permission_denied") != std::string_view::npos) {
        throw DistributedWriteRefused{e.what()};
      }
      throw;
    }
    const auto bound = BindInternal(modify.statement_sql);
    NoteInternalSql("write", bound);
    outcome = Guarded(modify.statement_sql, false, [&] { return DuckDBSession::Execute(bound.sql, bound.parameters); });
    if (outcome.rows) outcome.rows.reset();  // a change answers no rows; let go before the commit
    if (modify.transaction) modify.transaction->Commit();
  } catch (...) {
    if (modify.transaction) modify.transaction->Rollback();
    throw;
  }
  Log(LogLevel::kInfo, "distributed " + modify.kind,
      {{"session_id", id_}, {"user", principal_.name}, {"statement_id", statement_id},
       {"table", modify.catalog + "." + modify.schema + "." + modify.table},
       {"nodes", std::to_string(modify.plan.nodes.size())},
       {"rows", outcome.rows_affected ? std::to_string(*outcome.rows_affected) : std::string("?")},
       {"duration_ms", std::to_string(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count())}});
  return outcome;
}

// INSERT INTO [catalog.][schema.]table SELECT ...: the target a lake table, the SELECT one
// the planner can split into final rows. Anything else (a column list, VALUES, BY NAME,
// ON CONFLICT, RETURNING, a local table) runs as an ordinary statement; under force, with
// the reason.
std::optional<Session::DistributedInsert> Session::PlanDistributedInsert(const Piece& piece, std::string* why, bool explain) {
  const int mode = DistributionMode();
  if (!explain) {
    if (runtime_.cluster == nullptr || mode == 0 || principal_.claims.contains("cluster_node")) return std::nullopt;
    const auto [rank, size] = runtime_.cluster->RankAmongLive();
    if (size < 2 && mode != 2) return std::nullopt;
  }
  auto refuse = [&](const std::string& reason) -> std::optional<DistributedInsert> {
    if (why) *why = reason;
    if (!explain && mode == 2) {
      throw Error(ErrorCode::kSqlError, "hardcharger.distribution is force, and this INSERT can't be distributed: " + reason, "0A000");
    }
    return std::nullopt;
  };
  if (const std::string why_state = SessionStateDifference(); !why_state.empty()) return refuse(why_state);
  if (const auto boundary = CallerWriteBoundary(piece.text); !boundary) {
    if (why) *why = "refused to the caller: it runs on this node, which refuses it";
    return std::nullopt;  // refused to the caller: as written, here, with the one-node refusal
  } else if (!boundary->empty()) {
    return refuse("for this caller, " + *boundary);
  }
  const auto& t = piece.tokens;
  if (t.size() < 4 || !t[0].IsWord("INSERT") || !t[1].IsWord("INTO")) return refuse("not INSERT INTO ... SELECT");
  std::size_t i = 2;
  std::vector<std::string> parts;
  while (i < t.size() && (t[i].Is(DUCKDB_V2_TOKEN_TYPE_IDENTIFIER) || t[i].Is(DUCKDB_V2_TOKEN_TYPE_KEYWORD)) && !t[i].IsWord("SELECT")) {
    parts.push_back(t[i].Value());
    if (i + 1 < t.size() && t[i + 1].text == ".") {
      i += 2;
      continue;
    }
    ++i;
    break;
  }
  if (parts.empty() || parts.size() > 3) return refuse("the target's name");
  // A column list, or BY NAME / BY POSITION.
  std::vector<std::string> listed;
  bool by_name = false;
  if (i < t.size()) {
    if (t[i].text == "(") {
      for (++i; i < t.size() && t[i].text != ")"; ++i) {
        if (t[i].text == ",") continue;
        if (!t[i].Is(DUCKDB_V2_TOKEN_TYPE_IDENTIFIER) && !t[i].Is(DUCKDB_V2_TOKEN_TYPE_KEYWORD)) return refuse("the column list");
        listed.push_back(t[i].Value());
      }
      if (i >= t.size() || listed.empty()) return refuse("the column list");
      ++i;
    } else if (i + 1 < t.size() && t[i].IsWord("BY") && (t[i + 1].IsWord("NAME") || t[i + 1].IsWord("POSITION"))) {
      by_name = t[i + 1].IsWord("NAME");
      i += 2;
    }
  }
  if (i >= t.size() || !t[i].IsWord("SELECT")) {
    return refuse("only INSERT INTO table [(columns) | BY NAME] SELECT ... (no VALUES)");
  }
  for (std::size_t j = i; j < t.size(); ++j) {
    if (t[j].IsWord("RETURNING") || t[j].IsWord("CONFLICT")) return refuse("RETURNING or ON CONFLICT");
  }
  DistributedInsert insert;
  // The table DuckDB's binder takes the name for, here (lake.t, main.t under USE, any case).
  const BoundTarget bound = BindWriteTarget(piece);
  if (bound.refused) {
    if (why) *why = bound.reason;
    return std::nullopt;  // DuckDB refuses it: as written, here, with its own error
  }
  if (!bound.target) return refuse(bound.reason);
  insert.catalog = bound.target->catalog;
  insert.schema = bound.target->schema;
  insert.table = bound.target->table;
  const std::string kind = chargewire_duckdb::QueryText(
      connection(), "SELECT type FROM duckdb_databases() WHERE database_name = " + SqlLiteral(insert.catalog));
  if (kind != "ducklake") return refuse("the target is not a DuckLake table (every node writes into the lake)");
  insert.data_path = ServerQueryText(  // the server's to know: the caller may not read the lake's metadata
      connection(), "SELECT value FROM " + SqlIdentifier("__ducklake_metadata_" + insert.catalog) +
                        ".ducklake_metadata WHERE key = 'data_path'");
  if (insert.data_path.empty()) return refuse("the lake's data path is unknown");
  PlannerContext context = PlannerContextHere();
  context.require_rows = true;
  std::vector<std::string> defaults;
  auto columns = chargewire_duckdb::QueryArrow(
      connection(), "SELECT column_name, data_type, column_default FROM duckdb_columns() WHERE database_name = " + SqlLiteral(insert.catalog) +
                        " AND schema_name = " + SqlLiteral(insert.schema) + " AND table_name = " + SqlLiteral(insert.table) +
                        " ORDER BY column_index");
  while (true) {
    std::shared_ptr<arrow::RecordBatch> batch;
    if (!columns->ReadNext(&batch).ok() || !batch) break;
    for (int64_t r = 0; r < batch->num_rows(); ++r) {
      context.output_names.push_back(std::string(std::static_pointer_cast<arrow::StringScalar>(batch->column(0)->GetScalar(r).ValueOrDie())->view()));
      insert.column_types.push_back(std::string(std::static_pointer_cast<arrow::StringScalar>(batch->column(1)->GetScalar(r).ValueOrDie())->view()));
      auto value = batch->column(2)->GetScalar(r).ValueOrDie();
      defaults.push_back(value->is_valid ? std::string(std::static_pointer_cast<arrow::StringScalar>(value)->view()) : std::string());
    }
  }
  insert.column_names = context.output_names;
  if (context.output_names.empty()) return refuse("table " + insert.table + " not found in " + insert.catalog + "." + insert.schema);
  const std::size_t select_at = static_cast<std::size_t>(t[i].text.data() - piece.text.data());
  const std::string select(piece.text.substr(select_at));
  context.written_result = NodeFilesKeep(insert.column_types);
  insert.plan = PlanWriteSource(context, select, mode, true);
  ReleaseOrphanStages(insert.plan);
  auto drop_stages = [&] {
    for (const DistributedStage& stage : insert.plan.stages) runtime_.stages.Remove(stage.id);  // declared for the planning only
  };
  if (!insert.plan.eligible) {
    drop_stages();
    return refuse(insert.plan.reason);
  }
  if (mode != 2 && insert.plan.NothingToShareOut()) {
    drop_stages();
    if (why) *why = "its source is one file or none, which one node reads";
    return std::nullopt;
  }
  if (insert.plan.rows_fragment_sql.empty() || !NodeFilesKeep(insert.column_types)) {
    // The final rows exist only here: the INSERT as written, over the plan's result.
    insert.statement_sql = std::string(piece.text.substr(0, select_at)) + "SELECT * FROM (" + insert.plan.merge_sql + ") AS __hc_rows";
    return insert;
  }
  // Every node writes its own rows: the target's columns, each from the SELECT's column the
  // INSERT gives it (by position, by the column list, or by name), else its default.
  const std::vector<std::string>& sources = insert.plan.result_names;
  const std::vector<std::string>& targets = insert.column_names;
  auto same = [](const std::string& a, const std::string& b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
             return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
           });
  };
  auto target_of = [&](const std::string& name) -> int {
    for (std::size_t j = 0; j < targets.size(); ++j) {
      if (same(targets[j], name)) return static_cast<int>(j);
    }
    return -1;
  };
  std::vector<int> source_of(targets.size(), -1);
  if (by_name || !listed.empty()) {
    const std::vector<std::string>& names = by_name ? sources : listed;
    if (!by_name && listed.size() != sources.size()) return refuse("the column list and the SELECT have different numbers of columns");
    for (std::size_t s = 0; s < names.size(); ++s) {
      const int j = target_of(names[s]);
      if (j < 0) return refuse("column " + names[s] + " is not in the table");
      if (source_of[static_cast<std::size_t>(j)] >= 0) return refuse("column " + names[s] + " is given twice");
      source_of[static_cast<std::size_t>(j)] = static_cast<int>(s);
    }
  } else {
    if (sources.size() != targets.size()) return refuse("the SELECT and the table have different numbers of columns");
    for (std::size_t j = 0; j < targets.size(); ++j) source_of[j] = static_cast<int>(j);
  }
  std::string list;
  for (std::size_t j = 0; j < targets.size(); ++j) {
    const std::string value = source_of[j] >= 0 ? "c" + std::to_string(source_of[j]) : defaults[j].empty() ? std::string("NULL") : "(" + defaults[j] + ")";
    list += (j ? ", " : "") + std::string("CAST(") + value + " AS " + insert.column_types[j] + ") AS " + SqlIdentifier(targets[j]);
  }
  insert.rows_sql = "SELECT " + list + " FROM (" + insert.plan.rows_fragment_sql + ") AS __hc_rows";
  for (std::size_t j = 0; j < targets.size(); ++j) insert.file_columns.emplace_back(targets[j], insert.column_types[j]);
  return insert;
}

std::optional<Session::DistributedInsert> Session::PlanDistributedCreate(const Piece& piece, std::string* why, bool explain) {
  const int mode = DistributionMode();
  if (!explain && (runtime_.cluster == nullptr || mode == 0 || principal_.claims.contains("cluster_node"))) return std::nullopt;
  const auto& t = piece.tokens;
  // CREATE [OR REPLACE] TABLE [IF NOT EXISTS] name AS SELECT ...; anything else is not a CTAS.
  std::size_t i = 1;
  if (t.size() < 5 || !t[0].IsWord("CREATE")) return std::nullopt;
  bool replace = false;
  if (i + 1 < t.size() && t[i].IsWord("OR") && t[i + 1].IsWord("REPLACE")) { replace = true; i += 2; }
  if (i >= t.size() || !t[i].IsWord("TABLE")) return std::nullopt;
  i += 1;
  bool if_not_exists = false;
  if (i + 2 < t.size() && t[i].IsWord("IF") && t[i + 1].IsWord("NOT") && t[i + 2].IsWord("EXISTS")) { if_not_exists = true; i += 3; }
  std::vector<std::string> parts;
  std::size_t name_begin = i;
  while (i < t.size() && (t[i].Is(DUCKDB_V2_TOKEN_TYPE_IDENTIFIER) || t[i].Is(DUCKDB_V2_TOKEN_TYPE_KEYWORD)) && !t[i].IsWord("AS")) {
    // As written: the table is made under the name's own case, quoted or not.
    parts.push_back(t[i].text.starts_with('"') ? Unquote(t[i].text) : std::string(t[i].text));
    if (i + 1 < t.size() && t[i + 1].text == ".") { i += 2; continue; }
    ++i;
    break;
  }
  if (parts.empty() || parts.size() > 3 || i + 1 >= t.size() || !t[i].IsWord("AS") || !t[i + 1].IsWord("SELECT")) return std::nullopt;
  const std::size_t select_at = i + 1;
  if (!explain) {
    const auto [rank, size] = runtime_.cluster->RankAmongLive();
    if (size < 2 && mode != 2) return std::nullopt;
  }
  auto refuse = [&](const std::string& reason) -> std::optional<DistributedInsert> {
    if (why) *why = reason;
    if (!explain && mode == 2) {
      throw Error(ErrorCode::kSqlError, "hardcharger.distribution is force, and this CREATE TABLE AS can't be distributed: " + reason, "0A000");
    }
    return std::nullopt;
  };
  if (const std::string why_state = SessionStateDifference(); !why_state.empty()) return refuse(why_state);
  if (const auto boundary = CallerWriteBoundary(piece.text); !boundary) {
    if (why) *why = "refused to the caller: it runs on this node, which refuses it";
    return std::nullopt;  // refused to the caller: as written, here, with the one-node refusal
  } else if (!boundary->empty()) {
    return refuse("for this caller, " + *boundary);
  }
  DistributedInsert insert;
  // The catalog and schema DuckDB's binder takes the name for, here (lake.t, main.t under USE).
  const BoundTarget bound = BindWriteTarget(piece);
  if (bound.refused) {
    if (why) *why = bound.reason;
    return std::nullopt;  // DuckDB refuses it: as written, here, with its own error
  }
  if (!bound.target) return refuse(bound.reason);
  insert.catalog = bound.target->catalog;
  insert.schema = bound.target->schema;
  insert.table = bound.target->table;
  // A table OR REPLACE replaces keeps the name it has (as one node's CREATE OR REPLACE does).
  NameAsCataloged(insert.catalog, insert.schema, &insert.table);
  const std::string kind = chargewire_duckdb::QueryText(
      connection(), "SELECT type FROM duckdb_databases() WHERE database_name = " + SqlLiteral(insert.catalog));
  if (kind != "ducklake") return refuse("the table is not in a DuckLake (every node writes into the lake)");
  insert.data_path = ServerQueryText(  // the server's to know: the caller may not read the lake's metadata
      connection(), "SELECT value FROM " + SqlIdentifier("__ducklake_metadata_" + insert.catalog) +
                        ".ducklake_metadata WHERE key = 'data_path'");
  if (insert.data_path.empty()) return refuse("the lake's data path is unknown");
  const std::string select(piece.text.substr(static_cast<std::size_t>(t[select_at].text.data() - piece.text.data())));
  PlannerContext context = PlannerContextHere();
  context.require_rows = true;
  // The SELECT's own column names are the table's.
  std::vector<std::string> types;
  try {
    DescribeColumns(select, context.output_names, types);
  } catch (const std::exception& e) {
    return refuse(std::string("the SELECT's columns: ") + e.what());
  }
  if (context.output_names.empty()) return refuse("the SELECT has no columns");
  insert.kind = "CREATE TABLE AS";
  context.written_result = NodeFilesKeep(types);
  insert.plan = PlanWriteSource(context, select, mode, true);
  ReleaseOrphanStages(insert.plan);
  auto drop_stages = [&] {
    for (const DistributedStage& stage : insert.plan.stages) runtime_.stages.Remove(stage.id);  // declared for the planning only
  };
  if (!insert.plan.eligible) {
    drop_stages();
    return refuse(insert.plan.reason);
  }
  if (mode != 2 && insert.plan.NothingToShareOut()) {
    drop_stages();
    if (why) *why = "its source is one file or none, which one node reads";
    return std::nullopt;
  }
  // A SELECT that may read the table being replaced (CREATE OR REPLACE t AS SELECT ... FROM t)
  // would read it empty once the table is made: any token naming it keeps the statement
  // on one node.
  std::string table_lower = insert.table;
  std::transform(table_lower.begin(), table_lower.end(), table_lower.begin(), [](unsigned char c) { return std::tolower(c); });
  for (std::size_t k = i; k < t.size(); ++k) {
    // Quoted or not, in any case (a token's value is in lower case).
    if ((t[k].Is(DUCKDB_V2_TOKEN_TYPE_IDENTIFIER) || t[k].Is(DUCKDB_V2_TOKEN_TYPE_KEYWORD)) && t[k].Value() == table_lower) {
      drop_stages();
      return refuse("the SELECT names " + insert.table + ", the table being made");
    }
  }
  const std::string name_text(piece.text.substr(static_cast<std::size_t>(t[name_begin].text.data() - piece.text.data()),
                                                static_cast<std::size_t>(t[i].text.data() - t[name_begin].text.data())));
  const std::string create = std::string("CREATE ") + (replace ? "OR REPLACE " : "") + "TABLE " + (if_not_exists ? "IF NOT EXISTS " : "") + name_text;
  // The plan's rows (c0, c1, ...) as the SELECT's columns, in the types one node gives them.
  if (types.size() != context.output_names.size()) return refuse("the SELECT's column types");
  std::string list, positions;
  for (std::size_t c = 0; c < types.size(); ++c) {
    list += (c ? ", " : "") + std::string("CAST(c") + std::to_string(c) + " AS " + types[c] + ") AS " + SqlIdentifier(context.output_names[c]);
    positions += (c ? ", c" : "c") + std::to_string(c);
  }
  if (insert.plan.rows_fragment_sql.empty() || !NodeFilesKeep(types)) {
    // The final rows exist only here (or a node's Parquet file could not hold them as they
    // are): the CREATE as one statement over the plan's result.
    insert.statement_sql = create + " AS SELECT " + list + " FROM (" + insert.plan.merge_sql + ") AS __hc_rows(" + positions + ")";
    return insert;
  }
  insert.rows_sql = "SELECT " + list + " FROM (" + insert.plan.rows_fragment_sql + ") AS __hc_rows";
  for (std::size_t c = 0; c < types.size(); ++c) insert.file_columns.emplace_back(context.output_names[c], types[c]);
  // The table, empty, with the SELECT's shape: CREATE ... AS the SELECT with no rows; made in
  // the transaction that registers the nodes' files, once they are written.
  insert.create_sql = create + " AS SELECT * FROM (" + select + ") AS __hc_shape LIMIT 0";
  return insert;
}

// COPY (SELECT ...) TO ...: the SELECT is planned across the nodes and the COPY runs here as
// written, over the plan's result: the file (or the files of a PARTITION_BY or
// PER_THREAD_OUTPUT) is this node's to write, where the statement says, as on one node.
std::optional<Session::DistributedInsert> Session::PlanDistributedCopy(const Piece& piece, std::string* why, bool explain) {
  const int mode = DistributionMode();
  if (!explain && (runtime_.cluster == nullptr || mode == 0 || principal_.claims.contains("cluster_node"))) return std::nullopt;
  const auto& t = piece.tokens;
  if (t.size() < 5 || !t[0].IsWord("COPY") || t[1].text != "(") return std::nullopt;
  int depth = 0;
  std::size_t close = 0;
  for (std::size_t j = 1; j < t.size(); ++j) {
    if (t[j].text == "(") ++depth;
    if (t[j].text == ")" && --depth == 0) {
      close = j;
      break;
    }
  }
  if (close < 3 || close + 1 >= t.size() || !t[close + 1].IsWord("TO")) return std::nullopt;
  if (!explain) {
    const auto [rank, size] = runtime_.cluster->RankAmongLive();
    if (size < 2 && mode != 2) return std::nullopt;
  }
  auto refuse = [&](const std::string& reason) -> std::optional<DistributedInsert> {
    if (why) *why = reason;
    if (!explain && mode == 2) {
      throw Error(ErrorCode::kSqlError, "hardcharger.distribution is force, and this COPY can't be distributed: " + reason, "0A000");
    }
    return std::nullopt;
  };
  if (const std::string why_state = SessionStateDifference(); !why_state.empty()) return refuse(why_state);
  if (const auto boundary = CallerWriteBoundary(piece.text); !boundary) {
    if (why) *why = "refused to the caller: it runs on this node, which refuses it";
    return std::nullopt;  // refused to the caller: as written, here, with the one-node refusal
  } else if (!boundary->empty()) {
    return refuse("for this caller, " + *boundary);
  }
  auto offset = [&](const Token& token) { return static_cast<std::size_t>(token.text.data() - piece.text.data()); };
  const std::string select(piece.text.substr(offset(t[2]), offset(t[close]) - offset(t[2])));
  std::vector<std::string> names, types;
  try {
    DescribeColumns(select, names, types);
  } catch (const std::exception& e) {
    return refuse(std::string("the SELECT's columns: ") + e.what());
  }
  if (names.empty() || names.size() != types.size()) return refuse("the SELECT's columns");
  DistributedInsert copy;
  copy.kind = "COPY";
  copy.plan = PlanWriteSource(PlannerContextHere(), select, mode, true);
  ReleaseOrphanStages(copy.plan);
  if (!copy.plan.eligible) return refuse(copy.plan.reason);
  if (mode != 2 && copy.plan.NothingToShareOut()) {
    if (why) *why = "its source is one file or none, which one node reads";
    return std::nullopt;
  }
  std::string list, positions;
  for (std::size_t c = 0; c < names.size(); ++c) {
    list += (c ? ", " : "") + std::string("CAST(c") + std::to_string(c) + " AS " + types[c] + ") AS " + SqlIdentifier(names[c]);
    positions += (c ? ", c" : "c") + std::to_string(c);
  }
  copy.statement_sql = "COPY (SELECT " + list + " FROM (" + copy.plan.merge_sql + ") AS __hc_rows(" + positions + ")) " +
                       std::string(piece.text.substr(offset(t[close + 1])));
  return copy;
}

Session::BoundTarget Session::BindWriteTarget(const Piece& piece) {
  BoundTarget out;
  try {
    out.target = plan::BoundWriteTarget(connection(), std::string(piece.text));
  } catch (const plan::BindRefused& e) {
    out.refused = true;
    out.reason = std::string("it runs on this node, which refuses it: ") + e.what();
  } catch (const std::exception& e) {
    out.reason = std::string("the target's name: ") + e.what();
  }
  return out;
}

void Session::NameAsCataloged(std::string& catalog, std::string& schema, std::string* table) {
  // Compared as DuckDB compares names; more than one match (names that differ only in case,
  // which DuckDB does not allow) leaves the name as it is.
  auto found = [&](const std::string& column, const std::string& from, const std::string& where, const std::string& name) {
    const std::string sql = "SELECT CASE WHEN count(*) = 1 THEN any_value(" + column + ") END FROM " + from + " WHERE " + where +
                            (where.empty() ? "" : " AND ") + "lower(" + column + ") = lower(" + SqlLiteral(name) + ")";
    const std::string cataloged = chargewire_duckdb::QueryText(connection(), sql);
    return cataloged.empty() ? name : cataloged;
  };
  catalog = found("database_name", "duckdb_databases()", "", catalog);
  schema = found("schema_name", "duckdb_schemas()", "database_name = " + SqlLiteral(catalog), schema);
  if (table) {
    *table = found("table_name", "duckdb_tables()", "database_name = " + SqlLiteral(catalog) + " AND schema_name = " + SqlLiteral(schema), *table);
  }
}

void Session::DescribeColumns(const std::string& select, std::vector<std::string>& names, std::vector<std::string>& types) {
  auto columns = chargewire_duckdb::QueryArrow(connection(), "DESCRIBE " + select);
  while (true) {
    std::shared_ptr<arrow::RecordBatch> batch;
    if (!columns->ReadNext(&batch).ok() || !batch) break;
    const int name = batch->schema()->GetFieldIndex("column_name");
    const int type = batch->schema()->GetFieldIndex("column_type");
    for (int64_t r = 0; r < batch->num_rows(); ++r) {
      names.push_back(std::string(std::static_pointer_cast<arrow::StringScalar>(batch->column(name)->GetScalar(r).ValueOrDie())->view()));
      if (type >= 0) types.push_back(std::string(std::static_pointer_cast<arrow::StringScalar>(batch->column(type)->GetScalar(r).ValueOrDie())->view()));
    }
  }
}

DistributedPlan Session::PlanWriteSource(PlannerContext context, const std::string& select, int mode, bool exchanges) {
  // Any caller's: the whole write was checked as the caller first (CallerWriteBoundary), and
  // the source is planned, and its stages run, as the caller.
  // An UPDATE, DELETE or MERGE reads the rows of its plan's first stage: its stages send each
  // other no rows between the nodes. An INSERT, CTAS or COPY reads the result (or each node
  // its rows stage, in a session of that stage), so its stages may.
  if (!exchanges) context.exchange_statement.clear();
  DistributedPlan plan = PlanByPlacement(context, select, mode == 2);
  RefuseTooManyParts(plan, /*write_source=*/true);
  return plan;
}

std::optional<std::string> Session::CallerWriteBoundary(std::string_view statement) {
  if (full_admin()) return std::string();
  PlannerContext context;
  context.connection = connection();
  return WriteBoundary(context, statement);
}

Session::WriteTransaction::WriteTransaction(duckdb_v2_connection_handle connection) : connection_(connection) {
  chargewire_duckdb::RunSql(connection_, "BEGIN TRANSACTION");
}

Session::WriteTransaction::~WriteTransaction() { Rollback(); }

void Session::WriteTransaction::Rollback() {
  if (!std::exchange(open_, false)) return;
  try {
    chargewire_duckdb::RunSql(connection_, "ROLLBACK");
  } catch (...) {
    // Already over (a failed statement's transaction ends with it).
  }
}

void Session::WriteTransaction::Commit() {
  if (!std::exchange(open_, false)) throw Error(ErrorCode::kInternalError, "the write's transaction is not open");
  try {
    chargewire_duckdb::RunSql(connection_, "COMMIT");
  } catch (const std::exception& e) {
    try {
      chargewire_duckdb::RunSql(connection_, "ROLLBACK");
    } catch (...) {
    }
    const std::string what = e.what();
    // A writer that committed into the table since this one's snapshot: the client may retry.
    throw Error(ErrorCode::kExecutionError, what, what.find("onflict") != std::string::npos ? "40001" : "");
  }
}

namespace {

// A distributed write's claim (in the token of the node's session): the one file a node may write
// for a statement, signed with the cluster's secret key over the principal and the payload
// {"id", "path", "node", "statement", "lake", "table", "expires"}. Node side: Session::OpenWriteClaim.
constexpr const char* kWriteClaim = "hardcharger_write_claim";

std::string HexOf(const std::string& bytes) {
  static const char* digits = "0123456789abcdef";
  std::string out;
  for (unsigned char c : bytes) {
    out.push_back(digits[c >> 4]);
    out.push_back(digits[c & 15]);
  }
  return out;
}

std::string WriteClaimMac(const std::string& key, const std::string& principal, const std::string& payload) {
  return HexOf(exchange::HmacSha256(key, "hc-write-claim\n" + principal + "\n" + payload));
}

int64_t UnixNow() {
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

}  // namespace

void Session::OpenWriteClaim() {
  const auto found = principal_.claims.find(kWriteClaim);
  if (found == principal_.claims.end()) return;
  auto refuse = [](const std::string& why) {
    return Error(ErrorCode::kPermissionDenied, "this distributed write session is refused: " + why, "42501");
  };
#ifdef HARDCHARGER_TEST_HOOKS
  if (std::getenv("HARDCHARGER_TEST_REFUSE_WRITE")) throw refuse("test hook: worker refused the write");
#endif
  if (runtime_.cluster == nullptr) throw refuse("this server is in no cluster");
  std::string id, path, node, statement, lake, table_key;
  int64_t expires = 0;
  try {
    const json::object& claim = found->value().as_object();
    const std::string payload = json::value_to<std::string>(claim.at("p"));
    const std::string mac = json::value_to<std::string>(claim.at("mac"));
    const std::string expected = WriteClaimMac(runtime_.cluster->options().secret_key, principal_.name, payload);
    if (mac.size() != expected.size() || CRYPTO_memcmp(mac.data(), expected.data(), expected.size()) != 0) {
      throw std::runtime_error("its claim does not verify");
    }
    const json::object fields = json::parse(payload).as_object();
    id = json::value_to<std::string>(fields.at("id"));
    path = json::value_to<std::string>(fields.at("path"));
    node = json::value_to<std::string>(fields.at("node"));
    statement = json::value_to<std::string>(fields.at("statement"));
    lake = json::value_to<std::string>(fields.at("lake"));
    table_key = json::value_to<std::string>(fields.at("table"));
    expires = fields.at("expires").to_number<int64_t>();
  } catch (const std::exception& e) {
    throw refuse(e.what());
  }
  if (id.size() < 16 || path.empty()) throw refuse("its claim names no file");
  if (node != runtime_.cluster->options().node_name) throw refuse("its claim is for node " + node);
  const int64_t now = UnixNow();
  if (now >= expires) throw refuse("its claim has expired");
  if (!IsDistributedWriteFile(path)) throw refuse("its claim names no distributed write's file");
  // The file is the one this node writes for the statement under the lake's data path, as this
  // node knows that path, in exactly that spelling (the storage guard allows that string only).
  std::string data_path;
  try {
    const std::string kind = ServerQueryText(
        connection(), "SELECT type FROM duckdb_databases() WHERE database_name = " + SqlLiteral(lake));
    if (kind == "ducklake") {
      data_path = ServerQueryText(connection(), "SELECT value FROM " + SqlIdentifier("__ducklake_metadata_" + lake) +
                                                    ".ducklake_metadata WHERE key = 'data_path'");
    }
  } catch (const std::exception&) {
    data_path.clear();
  }
  if (data_path.empty()) throw refuse("its claim names no DuckLake attached here");
  const std::string expected = DistributedWriteFile(data_path, table_key, statement, node);
  if (expected.empty() || path != expected) throw refuse("its claim names no distributed write's file");
  {
    std::lock_guard lock(runtime_.write_claims_mutex);
    std::erase_if(runtime_.write_claims_used, [now](const auto& item) { return item.second <= now; });
    if (!runtime_.write_claims_used.emplace(id, expires).second) {
      throw refuse("its claim was used already");
    }
  }
  if (guard_) AllowClaimedWriteOn(connection(), path, expires);
  claimed_write_path_ = path;
  claimed_write_expires_ = expires;
}

void Session::FenceClaimedWrite(bool raise) {
  if (claimed_write_path_.empty()) return;
#ifdef HARDCHARGER_TEST_HOOKS
  // Test builds only: HARDCHARGER_TEST_FINISH_WRITE_LATE="<node>:<ms>" has that node finish its
  // file of a distributed write that long after it wrote it.
  if (const char* late = std::getenv("HARDCHARGER_TEST_FINISH_WRITE_LATE"); late != nullptr && runtime_.cluster != nullptr) {
    const std::string_view held(late);
    const auto colon = held.rfind(':');
    if (colon != std::string_view::npos && held.substr(0, colon) == runtime_.cluster->options().node_name) {
      std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(std::string(held.substr(colon + 1)).c_str())));
    }
  }
#endif
  if (UnixNow() < claimed_write_expires_) return;
  // Its write can no longer register it (it fails what takes over half the lease, and its claim
  // lasts that long): the file is no write's, and its journal entry may be gone. Never answered
  // as written.
  bool gone = false;
  try {
    gone = RemoveLakeFile(connection(), claimed_write_path_);
  } catch (const std::exception&) {
  }
  if (!raise) return;  // the statement failed already, and says why
  throw Error(ErrorCode::kExecutionError,
              std::string("distributed write: this node finished its file after its claim expired; the file ") +
                  (gone ? "was removed" : "could not be removed and is left to the sweep"));
}

chargewire::StatementOutcome Session::RunDistributedInsert(const DistributedInsert& insert, const std::string& statement_id) {
  if (!runtime_.mint_token) throw Error(ErrorCode::kSqlError, "this server is in no cluster", "42501");
  // What the SELECT needs first (a WITH clause, a subquery), kept here for the nodes to read.
  try {
    RunStages(insert.plan);
  } catch (const AdmissionUnsupported& e) {
    throw DistributedWriteRefused{e.what()};
  }
  if (!insert.statement_sql.empty()) {
    // The write as written, here, over the plan's result: one statement, one transaction.
    const auto bound = BindInternal(insert.statement_sql);
    NoteInternalSql("write", bound);
    return Guarded(insert.statement_sql, false, [&] { return DuckDBSession::Execute(bound.sql, bound.parameters); });
  }
  const std::vector<std::string>& nodes = insert.plan.nodes;
  if (nodes.empty()) throw Error(ErrorCode::kSqlError, "the write's files could not be planned", "0A000");
  // Every node writes its share as one Parquet file under the lake's data path, in a directory and
  // with a name of the server's own making (DistributedWriteFile), whatever the table is called.
  const std::string table_key = DistributedWriteTableKey(insert.schema, insert.table);
  std::vector<std::string> files;
  for (const auto& node : nodes) {
    files.push_back(DistributedWriteFile(insert.data_path, table_key, statement_id, node));
    if (files.back().empty()) throw Error(ErrorCode::kInternalError, "the write's files could not be named");
  }
  if (files.front().find("://") == std::string::npos) {
    // COPY makes no directory (an object store has none to make).
    std::error_code ec;
    std::filesystem::create_directories(PathFromUtf8(files.front()).parent_path(), ec);
  }
  // Files of a write that never commits are swept once older than the lease (write_orphans.hpp):
  // this write registers its files only while it is younger than half of it.
  const auto writing_since = std::chrono::steady_clock::now();
  const auto lease = std::chrono::seconds(runtime_.config.cluster_write_orphan_lease_seconds);
  // The nodes' files are taken back on any failure before the commit, wherever they are.
  auto remove_files = [&](bool keep) {
    std::string left_behind;
    for (const auto& file : files) {
      bool gone = false;
      if (!keep) {
        try {
          gone = RemoveLakeFile(connection(), file);
        } catch (const std::exception&) {
        }
      }
      if (!gone) left_behind += (left_behind.empty() ? "" : ", ") + file;
    }
    return left_behind;
  };
  std::vector<NodeAnswer> answers(nodes.size());
  std::vector<std::thread> workers;
  // An INSERT's rows are cast to the target's column types, as a plain INSERT casts them,
  // so what the nodes write is what the table holds.
  std::string rows_sql = insert.rows_sql.empty() ? insert.plan.fragment_sql : insert.rows_sql;
  if (insert.rows_sql.empty() && !insert.column_types.empty() && insert.column_types.size() == insert.column_names.size()) {
    std::string casts;
    for (std::size_t c = 0; c < insert.column_names.size(); ++c) {
      casts += (c ? ", " : "") + std::string("CAST(") + SqlIdentifier(insert.column_names[c]) + " AS " + insert.column_types[c] + ") AS " +
               SqlIdentifier(insert.column_names[c]);
    }
    rows_sql = "SELECT " + casts + " FROM (" + insert.plan.fragment_sql + ") AS __hc_rows";
  }
  // A caller who is not a full administrator holds no right to the lake's storage: on the
  // plan-based planner, which checked the caller's write as a whole first (CallerWriteBoundary:
  // the grants on the target, no policy or owner's rights in what it reads), each node gets a
  // claim on its one file, signed here; the node writes that file and nothing else. (Today's
  // planner gives none: a node refuses the write, which then runs here.)
  const bool claimed = !full_admin();
  // Rows that come through an exchange between the nodes are read in a session of the stage
  // that reads them: its claim was offered when RunStages started the plan's stages.
  std::optional<boost::json::object> stage_claim;
  if (!insert.plan.rows_exchange_reader.empty()) {
    stage_claim = runtime_.exchange ? runtime_.exchange->ClaimOf(insert.plan.rows_exchange_reader, principal_.name, OriginSessionId()) : std::nullopt;
    if (!stage_claim) throw Error(ErrorCode::kInternalError, "the write's rows stage has no exchange claim");
  }
  std::vector<std::string> tokens;
  for (std::size_t n = 0; n < nodes.size(); ++n) {
    chargewire::Principal who = NodePrincipal();
    if (stage_claim) who.claims[kExchangeStageClaim] = *stage_claim;
    // Every node's session carries its claim, an administrator's write's too: it bounds when the
    // node may finish its file (Session::FenceClaimedWrite), whoever writes.
    {
      std::string id(16, '\0');
      RAND_bytes(reinterpret_cast<unsigned char*>(id.data()), static_cast<int>(id.size()));
      const auto expires = UnixNow() + std::max<int64_t>(1, lease.count() / 2);
      const std::string payload = json::serialize(json::object{
          {"id", HexOf(id)}, {"path", files[n]}, {"node", nodes[n]}, {"statement", statement_id}, {"lake", insert.catalog},
          {"table", table_key}, {"expires", expires}});
      who.claims[kWriteClaim] =
          json::object{{"p", payload}, {"mac", WriteClaimMac(runtime_.cluster->options().secret_key, who.name, payload)}};
    }
    tokens.push_back(runtime_.mint_token(who));
  }
  // Test builds only (HARDCHARGER_TEST_HOOKS): the node named by HARDCHARGER_TEST_FAULT_WRITE_NODE
  // misbehaves when the table's name says how: fault_rows_* reports one row more than it wrote,
  // fault_schema_* writes an extra column.
  [[maybe_unused]] std::string faulty;
  [[maybe_unused]] bool fault_rows = false;
#ifdef HARDCHARGER_TEST_HOOKS
  if (const char* named = std::getenv("HARDCHARGER_TEST_FAULT_WRITE_NODE"); named != nullptr) {
    fault_rows = insert.table.starts_with("fault_rows_");
    if (fault_rows || insert.table.starts_with("fault_schema_")) faulty = named;
  }
#endif
  // Journaled before any node writes (write_orphans.hpp): the sweep takes only files a journal
  // entry names for this very lake, should this node die before it commits or takes them back.
  // A cluster without a store keeps no journal: such files are then never swept.
  bool journaled = false;
  try {
    const std::string lake = WriteLakeIdentity(connection(), insert.catalog);
    if (!lake.empty()) journaled = runtime_.cluster->JournalWrite(statement_id, lake, files);
  } catch (const std::exception& e) {
    const std::string why = std::string("its files could not be journaled: ") + RedactCredentials(e.what());
    if (DistributionMode() != 2) throw DistributedWriteRefused{why};  // auto: runs here, as a plain statement
    throw Error(ErrorCode::kExecutionError, "distributed write: " + why + "; nothing was written to the lake");
  }
  auto forget = [&] {
    if (!journaled) return;
    try {
      runtime_.cluster->ForgetWrite(statement_id);
    } catch (const std::exception& e) {
      Log(LogLevel::kWarning, "distributed write: its journal entry stays", {{"session_id", id_}, {"error", RedactCredentials(e.what())}});
    }
  };
  // A failed write keeps its entries, dated from when it failed: the sweeper forgets an entry whose file
  // is not there only twice the lease after that (a node may still be writing one, however long the
  // write itself ran). Kept as journaled when the store doesn't answer (forgotten sooner: the old bound).
  auto settle = [&] {
    if (!journaled) return;
    try {
      runtime_.cluster->SettleWrite(statement_id);
    } catch (const std::exception& e) {
      Log(LogLevel::kWarning, "distributed write: its journal entry keeps its first date",
          {{"session_id", id_}, {"error", RedactCredentials(e.what())}});
    }
  };
  for (std::size_t n = 0; n < nodes.size(); ++n) {
    const std::string rows = !faulty.empty() && !fault_rows && nodes[n] == faulty
                                 ? "SELECT *, 1 AS hc_fault_extra FROM (" + rows_sql + ") AS hc_fault"
                                 : rows_sql;
    const auto bound = BindInternal("COPY (" + rows + ") TO " + SqlLiteral(files[n]) + " (FORMAT parquet)");
    workers.emplace_back([&, n, bound] {
      auto got = runtime_.cluster->AskAs(tokens[n], bound, true, nullptr, {nodes[n]});
      answers[n] = got.empty() ? NamedAnswer(nodes[n], "", "no answer") : got.front();
      if (fault_rows && nodes[n] == faulty && answers[n].rows_affected) *answers[n].rows_affected += 1;
    });
  }
  for (auto& worker : workers) worker.join();
  boost::json::array fragments;
  int64_t rows = 0;
  std::string failed;
  for (std::size_t n = 0; n < nodes.size(); ++n) {
    const NodeAnswer& answer = answers[n];
    boost::json::object fragment{{"node", nodes[n]}, {"file", files[n]},
                                 {"state", answer.error.empty() ? "succeeded" : "failed"},
                                 {"duration_ms", static_cast<int64_t>(answer.duration_ms)}};
    if (!answer.sql.empty()) fragment["sql"] = answer.sql;
    if (!answer.parameters.empty()) fragment["parameters"] = answer.parameters;
    if (!answer.statement_id.empty()) fragment["statement_id"] = answer.statement_id;
    if (answer.rows_affected) fragment["rows"] = *answer.rows_affected;
    if (!answer.error.empty()) fragment["error"] = answer.error;
    fragments.push_back(std::move(fragment));
    if (!answer.error.empty() && failed.empty()) failed = "node " + nodes[n] + ": " + answer.error;
    rows += answer.rows_affected.value_or(0);
  }
  boost::json::object document{{"plan", "write"}, {"nodes", static_cast<int64_t>(nodes.size())},
                               {"state", failed.empty() ? "registering" : "failed"}, {"fragments", fragments}};
  NoteDistribution(boost::json::serialize(document));
  if (!failed.empty()) {
    // Nothing is registered; what was written is taken back (a file this node can't remove
    // now is the sweeper's once the lease is over).
    // Its journal entries stay (a node may still be writing a file the removal did not find):
    // the sweeper forgets them once their files are gone past twice the lease.
    // Dated anew before any file goes: a sweep that read the entries' first date and finds a file
    // gone forgets its entry only if it is still that old (WriteJournal::forget).
    settle();
    const std::string left_behind = remove_files(false);
    if (!left_behind.empty()) {
      Log(LogLevel::kWarning, "distributed write failed: files left unregistered until the sweep",
          {{"session_id", id_}, {"user", principal_.name}, {"files", left_behind}});
    }
    // Every node refusing the write for want of a storage privilege is not a failure of
    // the statement: under auto it runs here instead, as a plain statement would have.
    const bool refused_everywhere = std::all_of(answers.begin(), answers.end(), [](const NodeAnswer& a) {
      return !a.error.empty() && a.error.find("permission_denied") != std::string::npos;
    });
    if (refused_everywhere && DistributionMode() != 2) throw DistributedWriteRefused{failed};
    throw Error(ErrorCode::kExecutionError, "distributed " + std::string(insert.create_sql.empty() ? "INSERT" : "CREATE TABLE AS") +
                                                " failed on " + failed + "; nothing was written to the lake");
  }
  // One transaction, one snapshot: the table (a CTAS: made empty now that the rows are
  // written) and every node's file registered into it, as this session (its rights). A
  // failure before the commit leaves the lake as it was (for OR REPLACE, the old table) and
  // the files are taken back; a failed commit may leave them unregistered, which the sweep
  // removes once they are older than the lease (a commit that failed may still have taken
  // them: only files no snapshot references are swept).
  bool committing = false;
  try {
    if (std::chrono::steady_clock::now() - writing_since > lease / 2) {
      throw Error(ErrorCode::kExecutionError,
                  "distributed " + std::string(insert.create_sql.empty() ? "INSERT" : "CREATE TABLE AS") +
                      " took longer than half of cluster_write_orphan_lease_seconds (" + std::to_string(lease.count()) +
                      " s) to write its files, after which they may be swept; nothing was written to the lake");
    }
    // Before anything is registered: every node's file is there, holds the rows its node said
    // it wrote, and has the target's columns (a node wrote what it was asked, and only that).
    if (claimed && insert.file_columns.empty()) {
      throw Error(ErrorCode::kExecutionError, "distributed write: the nodes' files can't be checked; nothing was written to the lake");
    }
    if (!insert.file_columns.empty()) {
      std::string expected;
      for (const auto& [name, type] : insert.file_columns) expected += (expected.empty() ? "" : ", ") + name + " " + type;
      // As the server, every file at once.
      const std::vector<WrittenFile> written = ReadWrittenFiles(connection(), files);
      for (std::size_t n = 0; n < files.size(); ++n) {
        const std::string& rows_there = written[n].rows;
        const std::string& shape = written[n].columns;
        if (!written[n].error.empty()) {
          throw Error(ErrorCode::kExecutionError, "distributed write: node " + nodes[n] + "'s file can't be read: " + written[n].error +
                                                      "; nothing was written to the lake");
        }
        if (!answers[n].rows_affected || rows_there != std::to_string(*answers[n].rows_affected)) {
          throw Error(ErrorCode::kExecutionError, "distributed write: node " + nodes[n] + "'s file holds " + rows_there +
                                                      " rows, not the rows it wrote; nothing was written to the lake");
        }
        if (shape != expected) {
          throw Error(ErrorCode::kExecutionError, "distributed write: node " + nodes[n] + "'s file has the columns (" + shape +
                                                      "), not the table's (" + expected + "); nothing was written to the lake");
        }
      }
    }
    WriteTransaction transaction(connection());
    if (!insert.create_sql.empty()) {
      NoteInternalSql("create", insert.create_sql);
      auto created = Guarded(insert.create_sql, false, [&] { return DuckDBSession::Execute(insert.create_sql, json::value()); });
      created.rows.reset();
    }
    std::string list = "[";
    for (std::size_t n = 0; n < files.size(); ++n) list += (n ? ", " : "") + SqlLiteral(files[n]);
    list += "]";
    const std::string call = "CALL ducklake_add_data_files(" + SqlLiteral(insert.catalog) + ", " + SqlLiteral(insert.table) + ", " +
                             list + ", schema => " + SqlLiteral(insert.schema) + ")";
    // The CALL answers rows (the files it took); a result left unread runs nothing.
    const auto bound = BindInternal(call);
    NoteInternalSql("register files", bound);
    if (claimed) {
      // The caller's right to write the table was checked on the statement and each node's
      // file above; registering files by path is the server's (its rights, in this transaction).
      ServerRights server(connection());
      chargewire_duckdb::QueryText(connection(), call);
    } else {
      auto registered = Guarded(call, false, [&] { return DuckDBSession::Execute(bound.sql, bound.parameters); });
      if (registered.rows) {
        for (;;) {
          auto next = registered.rows->Next();
          if (!next.ok()) throw Error(ErrorCode::kExecutionError, "registering the files: " + next.status().message());
          if (*next == nullptr) break;
        }
        registered.rows.reset();
      }
    }
    committing = true;
    transaction.Commit();
  } catch (...) {
    const std::string left_behind = remove_files(committing);
    settle();
    if (!left_behind.empty()) {
      Log(LogLevel::kWarning, "distributed write failed: files left unregistered until the sweep",
          {{"session_id", id_}, {"user", principal_.name}, {"files", left_behind}});
    }
    throw;
  }
  forget();  // committed: its files are the lake's
  document["state"] = "succeeded";
  NoteDistribution(boost::json::serialize(document));
  Log(LogLevel::kInfo, "distributed INSERT",
      {{"session_id", id_}, {"user", principal_.name}, {"table", insert.catalog + "." + insert.schema + "." + insert.table},
       {"nodes", std::to_string(nodes.size())}, {"rows", std::to_string(rows)}});
  chargewire::StatementOutcome outcome;
  outcome.rows_affected = rows;
  return outcome;
}

chargewire::StatementOutcome Session::ExplainDistributed(const std::string& sql) {
  if (read_only_session()) throw chargewire_duckdb::ReadOnlyRefusal("EXPLAIN DISTRIBUTED");
  // Bound below as its caller to be planned: checked first as the statement itself would be.
  if (guard_) guard_->CheckBeforePlanning(sql);
  DistributedPlan plan;
  std::optional<DistributedModify> modify;
  std::string modify_why;
  RaceSkip skip;
  bool races = false, planned_with_margin = false;
  const std::vector<Piece> pieces = SplitStatements(connection(), sql);
  const bool is_modify = !pieces.empty() && !pieces[0].tokens.empty() &&
                         (pieces[0].tokens[0].IsWord("DELETE") || pieces[0].tokens[0].IsWord("UPDATE") ||
                          pieces[0].tokens[0].IsWord("MERGE"));
  const bool is_write = !pieces.empty() && !pieces[0].tokens.empty() &&
                        (pieces[0].tokens[0].IsWord("INSERT") || pieces[0].tokens[0].IsWord("CREATE") || pieces[0].tokens[0].IsWord("COPY"));
  std::optional<DistributedInsert> write;
  if (is_write) {
    // Planned as the write will be planned when it runs, in this session's mode.
    std::string why;
    const Token& first = pieces[0].tokens[0];
    write = first.IsWord("INSERT") ? PlanDistributedInsert(pieces[0], &why, /*explain=*/true)
            : first.IsWord("COPY") ? PlanDistributedCopy(pieces[0], &why, /*explain=*/true)
                                   : PlanDistributedCreate(pieces[0], &why, /*explain=*/true);
    if (write) {
      plan = write->plan;
    } else {
      plan.reason = !why.empty() ? why : first.IsWord("CREATE") ? "not a CREATE TABLE AS SELECT" : "not a write the nodes can share";
    }
  } else if (is_modify) {
    modify = PlanDistributedModify(pieces[0], &modify_why, /*explain=*/true);
    if (modify) {
      plan = modify->plan;
    } else {
      plan.reason = modify_why.empty() ? "not a DELETE, UPDATE or MERGE the nodes can share" : modify_why;
    }
  } else {
    // The engine's own decision for this text (RaceCandidate), not a guess from the plan.
    races = RaceCandidate(sql, &skip);
    const std::string why = SessionStateDifference();
    if (why.empty()) {
      if (!races && skip.run_on == "cluster") {
        // Too big to race: planned as it will run, across the nodes whenever the plan has a
        // stage there (force's choice) unless one node is estimated at well under its cost,
        // else as auto plans it.
        try {
          auto context = PlannerContextHere();
          context.one_node_margin = kTooBigOneNodeMargin;
          context.ndv_background = false;  // as it will run (DistributedRewriteIn)
          plan = PlanByPlacement(context, sql, true);
          RefuseTooManyParts(plan);
          // Execution keeps this decision even when the planner declines.
          // Only a planning error falls back to the ordinary auto path.
          planned_with_margin = true;
        } catch (const Error&) {
          plan = {};
        }
      }
      if (!planned_with_margin) {
        auto context = PlannerContextHere();
        context.reconsider_local = !races && skip.run_on != "one node" && DistributionMode() == 1 &&
                                   !settings().ndv_estimates;
        plan = PlanByPlacement(context, sql, DistributionMode() == 2);
        RefuseTooManyParts(plan);
      }
    } else plan.reason = why;
  }
  for (const std::string& id : plan.declared) runtime_.stages.Remove(id);  // declared for the planning only
  const auto [rank, size] = runtime_.cluster ? runtime_.cluster->RankAmongLive() : std::pair<int64_t, int64_t>{0, 1};
  arrow::StringBuilder key, value;
  auto row = [&](const char* k, const std::string& v) { (void)key.Append(k); (void)(v.empty() ? value.AppendNull() : value.Append(v)); };
  row("eligible", plan.eligible ? "true" : "false");
  row("reason", plan.reason);
  row("local_replacements", plan.local_replacements ? "true" : "false");
  row("planner", plan.planner);
  row("placement", plan.placement);
  row("mode", DistributionMode() == 0 ? "off" : DistributionMode() == 2 ? "force" : DistributionMode() == 3 ? "cluster" : "auto");
  row("live_nodes", std::to_string(size));
  const bool worth = DistributionMode() == 2 || planned_with_margin || (!plan.NothingToShareOut() && plan.not_worth.empty());
  // A statement the race rule keeps on one node without a race (too few rows for the nodes
  // to win) is not distributed, whatever plan there is for it.
  row("would_distribute", plan.eligible && DistributionMode() != 0 && (size >= 2 || DistributionMode() == 2) && worth &&
                              skip.run_on != "one node" ? "true" : "false");
  // Sketches still being taken behind the plan: what it says above holds for a run now, and
  // may not for one after they are in (each column has its line in `placement`).
  row("estimates", plan.sketching == 0 ? std::string()
                                       : "provisional: " + std::to_string(plan.sketching) +
                                             (plan.sketching == 1 ? " column is" : " columns are") +
                                             " still being sketched in the background, and the plan may change once " +
                                             (plan.sketching == 1 ? "it is" : "they are") + " in");
  row("not_worth", plan.not_worth);
  row("source", plan.source);
  row("files", plan.files >= 0 ? std::to_string(plan.files) : "");
  {
    std::string nodes;
    for (const auto& node : plan.nodes) nodes += (nodes.empty() ? "" : ", ") + node;
    row("nodes", nodes);
    std::string shares;
    for (const auto& [node, files] : plan.assignments) {
      // A few units by name (a big file's row ranges among them), else how many files.
      std::string named;
      for (const auto& unit : files) named += (named.empty() ? "" : ", ") + unit;
      const bool ranges = named.find(" [rows ") != std::string::npos;
      shares += (shares.empty() ? "" : "; ") + node + ": " +
                (ranges && files.size() <= 4 ? named : std::to_string(files.size()) + " file" + (files.size() == 1 ? "" : "s"));
    }
    row("shares", shares);
  }
  {
    // A slot admits a statement on a node. Its DuckDB scheduler can run many threads
    // on one statement and shares those threads with every other statement there.
    json::object workers;
    if (plan.eligible && runtime_.cluster) {
      const auto& self = runtime_.cluster->options().node_name;
      auto base = PlacedSlots(plan, self, false);
      for (const auto& [node, total] : PlacedSlots(plan, self, true)) {
        workers[node] = json::object{{"base_slots", base[node]}, {"replacement_slots", total - base[node]}};
      }
      // Per-node engine settings have the same visibility as hardcharger_cluster_members().
      if (full_admin()) {
        for (auto& worker : workers) worker.value().as_object()["engine_threads"] = nullptr;
        for (const auto& member : runtime_.cluster->Members()) {
          if (!member.threads || (member.source != "self" && !runtime_.cluster->Alive(member))) continue;
          if (auto* worker = workers.if_contains(member.node_name))
            worker->as_object()["engine_threads"] = *member.threads;
        }
      }
    }
    row("worker_capacity", workers.empty() ? "" : json::serialize(workers));
  }
  {
    const int64_t race = settings().race_delay_ms.value_or(1000);
    const char* run_on = "on one node";
    if (planned_with_margin && plan.eligible) {
      run_on = "across the cluster, unless one node is estimated at under half its cost";
    } else if (!planned_with_margin && skip.run_on == "cluster") {
      run_on = "in auto mode after a cluster planning error";
    }
    row("race", races                 ? "one node first; the cluster joins after " + std::to_string(race) + " ms"
                : skip.run_on.empty() ? std::string("no")
                                      : "no: " + skip.why + "; runs " + run_on);
  }
  row("estimated_split_source_bytes", plan.source_bytes > 0 ? std::to_string(plan.source_bytes) : "");
  row("aggregates", plan.eligible ? std::to_string(plan.aggregates) : "");
  row("groups", plan.eligible ? std::to_string(plan.groups) : "");
  row("pass_through", !plan.eligible ? "" : plan.pass_through ? "true" : "false: " + plan.pass_through_reason);
  if (modify) {
    row("kind", modify->kind);
    row("rows_sql", modify->rows_sql);
    row("statement_sql", modify->statement_sql);
  }
  if (write) {
    row("kind", write->kind);
    // Who writes the rows: the nodes, each its own file, registered by one commit here; or
    // this node, the write as written over the plan's result.
    row("written_by", !write->statement_sql.empty() || write->kind == "COPY"
                          ? "this node, over the plan's result"
                          : "every node, the rows its last stage gives, into a file of its own; one commit here registers them");
    row("rows_sql", write->rows_sql);
    row("statement_sql", write->statement_sql);
  }
  row("fragment_sql", plan.fragment_sql);
  row("merge_sql", modify || write ? "" : plan.merge_sql);
  row("stages", std::to_string(plan.stages.size()));
  for (std::size_t i = 0; i < plan.stages.size(); ++i) {
    const DistributedStage& stage = plan.stages[i];
    const std::string prefix = "stage_" + std::to_string(i + 1);
    std::string nodes;
    for (const auto& node : stage.nodes) nodes += (nodes.empty() ? "" : ", ") + node;
    row(prefix.c_str(), stage.what + ": " +
                            (stage.feed          ? "sent between the nodes, from " + (stage.on_nodes ? nodes : std::string("this node"))
                             : stage.distributed ? "distributed" + (nodes.empty() ? std::string() : " over " + nodes)
                                                 : "on this node (" + stage.reason + ")"));
    const std::string sql_key = prefix + "_sql";
    row(sql_key.c_str(), stage.sql);
  }
  auto keys = key.Finish().ValueOrDie();
  auto batch = arrow::RecordBatch::Make(
      arrow::schema({arrow::field("item", arrow::utf8()), arrow::field("value", arrow::utf8())}), keys->length(),
      {keys, value.Finish().ValueOrDie()});
  chargewire::StatementOutcome outcome;
  outcome.rows = arrow::RecordBatchReader::Make({batch}).ValueOrDie();
  return outcome;
}

// A statement that succeeded and made a cluster object (cluster_objects.hpp) is recorded
// for every other node to make. Not for a node's own statements (it is replaying), and a
// store that refuses never fails the statement: it ran here, and the drift report shows
// the gap.
//
// What is recorded is what another node needs to do the same thing with the same rights,
// and nothing more: the statement with the object's name written as it resolved here
// (catalog.schema.name; an ENUM's query replaced by the labels it gave), the session's
// catalog, schema and search path (where the rest of the statement's names resolve), and
// who ran it, with the role it acted with. Each node replays it as that user
// (ClusterRegistry::ApplyRecord), so its own access checks apply there too.
namespace {

// The catalog listing that finds a view, macro or type by [catalog, schema, name] (as JSON).
std::string ClusterObjectListing(const std::string& kind) {
  if (kind == "view") {
    return "SELECT to_json([database_name, schema_name, view_name])::VARCHAR FROM duckdb_views() WHERE NOT temporary";
  }
  if (kind == "macro") {
    return "SELECT to_json([database_name, schema_name, function_name])::VARCHAR FROM duckdb_functions() "
           "WHERE function_type IN ('macro', 'table_macro')";
  }
  return "SELECT to_json([database_name, schema_name, type_name])::VARCHAR FROM duckdb_types() WHERE true";
}

std::string ClusterObjectNameColumn(const std::string& kind) {
  return kind == "view" ? "view_name" : kind == "macro" ? "function_name" : "type_name";
}

}  // namespace

ClusterObjectContext Session::ClusterObjectContextHere() {
  ClusterObjectContext context;
  context.catalog_type = [this](const std::string& catalog) {
    return chargewire_duckdb::QueryText(connection(), "SELECT type FROM duckdb_databases() WHERE database_name = " +
                                                          SqlLiteral(catalog));
  };
  context.current_catalog = [this] { return chargewire_duckdb::QueryText(connection(), "SELECT current_catalog()"); };
  return context;
}

// Where a DROP of a view, macro or type will land, looked up before it runs (afterwards the
// object is gone): DuckDB finds a one-part name along the session's schema and search path, a
// two-part name as catalog.name when such a catalog is attached (else schema.name), a
// three-part name where it says. The record then carries the name as it resolved here, as a
// CREATE's does, so every node drops that object and no other.
void Session::PrepareClusterDrop(DUCKDB_V2_STATEMENT_TYPE type, const Piece& piece) {
  cluster_drop_target_.reset();
  cluster_drop_temporary_ = false;
  if (type != DUCKDB_V2_STATEMENT_TYPE_DROP || runtime_.cluster == nullptr || principal_.claims.contains("cluster_node") ||
      principal_.claims.contains(kClusterReplayClaim)) {
    return;
  }
  try {
    const ClusterObjectContext context = ClusterObjectContextHere();
    const auto object = ClassifyClusterObject(type, piece, context);
    if (!object || object->creates || object->parts.empty()) return;
    const auto& parts = object->parts;
    const std::string listing = ClusterObjectListing(object->kind);
    // A session's temporary object is found first (a one-part name), or named as temp: such
    // a DROP drops nothing any other node has, and is not recorded.
    auto lower = [](std::string text) {
      for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      return text;
    };
    if (lower(parts.front()) == "temp" && parts.size() > 1) {
      cluster_drop_temporary_ = true;
      return;
    }
    if (parts.size() == 1) {
      const std::string temporary = chargewire_duckdb::QueryText(
          connection(), "SELECT count(*)::VARCHAR FROM (" +
                            std::string(object->kind == "view"
                                            ? "SELECT database_name, view_name AS n FROM duckdb_views()"
                                            : object->kind == "macro"
                                                  ? "SELECT database_name, function_name AS n FROM duckdb_functions() "
                                                    "WHERE function_type IN ('macro', 'table_macro')"
                                                  : "SELECT database_name, type_name AS n FROM duckdb_types()") +
                            ") WHERE database_name = 'temp' AND lower(n) = lower(" + SqlLiteral(parts[0]) + ")");
      if (!temporary.empty() && temporary != "0") {
        cluster_drop_temporary_ = true;
        return;
      }
    }
    const std::string catalog = chargewire_duckdb::QueryText(connection(), "SELECT current_catalog()");
    const std::string schema = chargewire_duckdb::QueryText(connection(), "SELECT current_schema()");
    std::vector<std::array<std::string, 3>> candidates;
    if (parts.size() == 3) candidates.push_back({parts[0], parts[1], parts[2]});
    if (parts.size() == 2) {
      if (!context.catalog_type(parts[0]).empty()) {
        candidates.push_back({parts[0], "main", parts[1]});
      } else {
        candidates.push_back({catalog, parts[0], parts[1]});
      }
    }
    if (parts.size() == 1) {
      candidates.push_back({catalog, schema, parts[0]});
      // The search path's entries ("catalog.schema" or "schema"), in order.
      const std::string path = chargewire_duckdb::QueryText(connection(), "SELECT current_setting('search_path')");
      std::size_t at = 0;
      while (at <= path.size()) {
        const std::size_t comma = path.find(',', at);
        std::string entry = path.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
        at = comma == std::string::npos ? path.size() + 1 : comma + 1;
        entry.erase(0, entry.find_first_not_of(" \t\""));
        if (const auto end = entry.find_last_not_of(" \t\""); end != std::string::npos) entry.erase(end + 1);
        if (entry.empty()) continue;
        const std::size_t dot = entry.find('.');
        if (dot == std::string::npos) {
          candidates.push_back({catalog, entry, parts[0]});
        } else {
          candidates.push_back({entry.substr(0, dot), entry.substr(dot + 1), parts[0]});
        }
      }
    }
    for (const auto& [c, s, n] : candidates) {
      const std::string found = chargewire_duckdb::QueryText(
          connection(), listing + " AND lower(database_name) = lower(" + SqlLiteral(c) + ") AND lower(schema_name) = lower(" +
                            SqlLiteral(s) + ") AND lower(" + ClusterObjectNameColumn(object->kind) + ") = lower(" +
                            SqlLiteral(n) + ") LIMIT 1");
      if (found.empty()) continue;
      const json::value parsed = json::parse(found);
      if (!parsed.is_array() || parsed.as_array().size() != 3) continue;
      const auto& where = parsed.as_array();
      cluster_drop_target_ = std::array<std::string, 3>{std::string(where[0].as_string()), std::string(where[1].as_string()),
                                                       std::string(where[2].as_string())};
      return;
    }
  } catch (const std::exception& e) {
    Log(LogLevel::kInfo, "where a DROP lands could not be looked up before it ran: it is recorded as written",
        {{"session_id", id_}, {"error", RedactCredentials(e.what())}});
  }
}

Session::CatalogExecution Session::BeginCatalogChange(DUCKDB_V2_STATEMENT_TYPE type, bool multiple) {
  if (!cluster_object_transaction_ ||
      (type != DUCKDB_V2_STATEMENT_TYPE_ATTACH && type != DUCKDB_V2_STATEMENT_TYPE_DETACH)) return {};
  CatalogExecution execution;
  if (rbac_ && access_) {
    execution.mutation = access_->PrepareCatalogMutation(multiple);
    catalog_mutation_ = execution.mutation;
  }
  execution.sweep_fence = std::make_shared<WriteSweepCatalogs::Change>(runtime_.write_sweep_catalogs);
  cluster_object_transaction_->ArmCatalogChange(execution.sweep_fence, ClusterObjectTransaction::InTransaction(connection()));
  return execution;
}

void Session::RecordCommittedClusterObjects() {
  if (!cluster_object_transaction_) return;
  for (auto& adoption : cluster_object_transaction_->TakeCommittedAttaches()) {
    AdoptCommittedCatalog(adoption);
    adoption.reset();  // a later attachment can replace this physical catalog under the same alias
  }
  if (!runtime_.cluster) return;
  for (auto& object : cluster_object_transaction_->TakeCommitted()) {
    try {
      runtime_.cluster->RecordObject(object.kind, object.name, object.record, object.created_by);
    } catch (const std::exception& e) {
      Log(LogLevel::kWarning, "cluster object not recorded: the other nodes will not have it",
          {{"session_id", id_}, {"user", principal_.name}, {"error", RedactCredentials(e.what())}});
    }
  }
}

void Session::FinishCatalogChanges(CatalogExecution& execution) {
  // A batch may have bound several aliases. Release its pre-bind admission before
  // any ownership scan. Each successful change keeps its own bound alias guard.
  execution.mutation.reset();
  if (!cluster_object_transaction_) return;
  for (auto& change : cluster_object_transaction_->TakeCompleted()) {
    if (change.adoption && change.type == DUCKDB_V2_STATEMENT_TYPE_DETACH) {
      if (ClusterObjectTransaction::InTransaction(connection())) {
        cluster_object_transaction_->HoldDetachedCatalog(std::move(change.adoption));
      }
    } else if (change.adoption) {
      change.adoption->Attached(connection());
      if (ClusterObjectTransaction::InTransaction(connection())) {
        cluster_object_transaction_->AdoptOnCommit(std::move(change.adoption));
      } else {
        AdoptCommittedCatalog(change.adoption);
      }
    }
    auto pieces = SplitStatements(connection(), change.sql);
    if (pieces.size() == 1) RecordClusterObject(change.type, pieces.front());
  }
}

void Session::AdoptCommittedCatalog(const std::shared_ptr<authz::CatalogAdoption>& adoption) {
  chargewire_duckdb::Connection server;
  chargewire_duckdb::Call([&](auto* err) { return duckdb_v2_connection_create(instance_, server.out(), err); });
  adoption->Commit(server.get());
}

void Session::RecordClusterObject(DUCKDB_V2_STATEMENT_TYPE type, const Piece& piece) {
  if (runtime_.cluster == nullptr || principal_.claims.contains("cluster_node") ||
      principal_.claims.contains(kClusterReplayClaim)) {
    return;
  }
  RecordCommittedClusterObjects();  // what committed before this statement goes first
  switch (type) {
    case DUCKDB_V2_STATEMENT_TYPE_CREATE:
    case DUCKDB_V2_STATEMENT_TYPE_CREATE_FUNC:
    case DUCKDB_V2_STATEMENT_TYPE_DROP:
    case DUCKDB_V2_STATEMENT_TYPE_ATTACH:
    case DUCKDB_V2_STATEMENT_TYPE_DETACH:
    case DUCKDB_V2_STATEMENT_TYPE_LOAD:
    case DUCKDB_V2_STATEMENT_TYPE_EXTENSION:
      break;
    default:
      return;
  }
  // Where a DROP landed, as PrepareClusterDrop looked it up before it ran (this statement's).
  const auto drop_target = std::exchange(cluster_drop_target_, std::nullopt);
  if (std::exchange(cluster_drop_temporary_, false) && type == DUCKDB_V2_STATEMENT_TYPE_DROP) return;
  try {
    const ClusterObjectContext context = ClusterObjectContextHere();
    const auto object = ClassifyClusterObject(type, piece, context);
    if (!object) return;
    // Where the names of a view, macro or type statement resolved. (A secret, a catalog or an
    // extension names nothing a session's schema decides; and a CREATE SECRET's own result is
    // still open on the connection here.)
    const bool named = !object->parts.empty();
    const std::string catalog = named ? chargewire_duckdb::QueryText(connection(), "SELECT current_catalog()") : "";
    const std::string schema = named ? chargewire_duckdb::QueryText(connection(), "SELECT current_schema()") : "";
    const std::string search_path =
        named ? chargewire_duckdb::QueryText(connection(), "SELECT current_setting('search_path')") : "";
    std::string sql = object->sql;
    json::value target;  // [catalog, schema, name] of a view, macro or type this statement made
    if (object->creates && !object->parts.empty()) {
      // Where the name landed: DuckDB makes an unqualified name in the current schema, and
      // binds a two-part name as catalog.name when such a catalog is attached, else as
      // schema.name (as the classification reads it).
      const auto& parts = object->parts;
      std::vector<std::array<std::string, 3>> candidates;
      if (parts.size() == 1) candidates.push_back({catalog, schema, parts[0]});
      if (parts.size() == 2) {
        if (!context.catalog_type(parts[0]).empty()) {
          candidates.push_back({parts[0], "main", parts[1]});
        } else {
          candidates.push_back({catalog, parts[0], parts[1]});
        }
      }
      if (parts.size() == 3) candidates.push_back({parts[0], parts[1], parts[2]});
      const std::string listing = ClusterObjectListing(object->kind);
      for (const auto& [c, s, n] : candidates) {
        const std::string found = chargewire_duckdb::QueryText(
            connection(), listing + " AND lower(database_name) = lower(" + SqlLiteral(c) + ") AND lower(schema_name) = lower(" +
                              SqlLiteral(s) + ") AND lower(" +
                              (object->kind == "view" ? "view_name" : object->kind == "macro" ? "function_name" : "type_name") +
                              ") = lower(" + SqlLiteral(n) + ") LIMIT 1");
        if (found.empty()) continue;
        target = json::parse(found);
        break;
      }
      if (!target.is_array() || target.as_array().size() != 3) {
        throw std::runtime_error("the " + object->kind + " " + object->name + " is not in the catalog after it was made");
      }
      const auto& where = target.as_array();
      const std::string where_catalog(where[0].as_string()), where_schema(where[1].as_string()), where_name(where[2].as_string());
      // Made in a catalog every node shares (a lake, written catalog.name): nothing to record.
      std::string where_type = context.catalog_type(where_catalog);
      for (auto& c : where_type) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (where_type != "duckdb") return;
      std::optional<std::vector<std::string>> labels;
      if (object->enum_query_begin != std::string::npos) {
        const std::string listed = chargewire_duckdb::QueryText(
            connection(), "SELECT to_json(labels)::VARCHAR FROM duckdb_types() WHERE database_name = " + SqlLiteral(where_catalog) +
                              " AND schema_name = " + SqlLiteral(where_schema) + " AND type_name = " + SqlLiteral(where_name));
        const json::value parsed = json::parse(listed.empty() ? "[]" : listed);
        labels.emplace();
        for (const auto& label : parsed.as_array()) labels->emplace_back(label.as_string());
      }
      sql = QualifiedClusterSql(*object, where_catalog, where_schema, where_name, labels);
    } else if (!object->creates && !object->parts.empty() && drop_target) {
      // A DROP: the object it dropped, as it resolved before it ran (a DROP that found nothing
      // there is recorded as written; every node then resolves it as its user would).
      const auto& [where_catalog, where_schema, where_name] = *drop_target;
      std::string where_type = context.catalog_type(where_catalog);
      for (auto& c : where_type) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (where_type != "duckdb") return;
      target = json::array{json::string(where_catalog), json::string(where_schema), json::string(where_name)};
      sql = QualifiedClusterSql(*object, where_catalog, where_schema, where_name, std::nullopt);
    }
    // Who ran it: the claims access control reads (catalog rules, a scoped token, an identity
    // provider's groups) and the role it acted with; never a password fingerprint or an expiry.
    json::object claims;
    for (const char* claim : {"catalog_access", "scope_id", "idp"}) {
      if (const auto* value = principal_.claims.if_contains(claim)) claims[claim] = *value;
    }
    const bool system_admin = guard_ && guard_->system_admin();
    if (guard_ && !system_admin) {
      if (const std::string role = guard_->active_role(); !role.empty()) claims[kActiveRoleClaim] = role;
    }
    const json::object record{
        {"v", 2},
        {"sql", sql},
        {"target", target},
        {"op", object->creates ? "create" : "drop"},
        {"catalog", catalog},
        {"schema", schema},
        {"search_path", search_path},
        {"user", json::object{{"name", principal_.name}, {"role", principal_.role}, {"auth_method", principal_.auth_method},
                              {"claims", std::move(claims)}}},
        {"system_admin", system_admin}};
    // Made inside an open transaction: recorded when it commits, never when it rolls back.
    if (cluster_object_transaction_ && ClusterObjectTransaction::InTransaction(connection())) {
      cluster_object_transaction_->Hold({object->kind, object->name, json::serialize(record), principal_.name});
      return;
    }
    runtime_.cluster->RecordObject(object->kind, object->name, json::serialize(record), principal_.name);
  } catch (const std::exception& e) {
    Log(LogLevel::kWarning, "cluster object not recorded: the other nodes will not have it",
        {{"session_id", id_}, {"user", principal_.name}, {"error", RedactCredentials(e.what())}});
  }
}

void Session::NoteDistribution(const std::string& json) const {
  if (auto execution = current_execution_.lock()) execution->SetDistribution(json);
}

namespace {
NodeProgress TrackFragmentProgress(std::weak_ptr<Execution> execution, std::string stage,
                                   const std::vector<std::string>& nodes, const InternalStatement& query) {
  boost::json::array fragments;
  const auto sql = LoggableSql(query.sql, kInternalSqlLimit);
  const auto parameters = InternalParameters(query);
  for (const auto& node : nodes)
    fragments.push_back(
        boost::json::object{{"node", node}, {"state", "queued"}, {"sql", sql}, {"parameters", parameters}});
  if (auto current = execution.lock()) current->SetDistributionPart(stage,
      {{"plan", "fragments"}, {"nodes", static_cast<int64_t>(nodes.size())},
       {"state", "running"}, {"fragments", std::move(fragments)}});
  return [execution, stage](const std::string& node, const boost::json::object& doc) {
    if (auto current = execution.lock()) current->FragmentProgress(stage, node, doc);
  };
}
}  // namespace

NodeProgress Session::TrackFragments(const std::string& stage, const std::vector<std::string>& nodes,
                                    const InternalStatement& query) const {
  auto selected = nodes;
  if (selected.empty() && runtime_.cluster) {
    for (const auto& member : runtime_.cluster->Members()) {
      if ((member.source == "self" || runtime_.cluster->Alive(member)) && !member.url.empty()) selected.push_back(member.node_name);
    }
  }
  return TrackFragmentProgress(current_execution_, stage, selected, query);
}

void Session::NoteFragments(const std::string& stage, boost::json::object document) const {
  if (auto execution = current_execution_.lock()) execution->SetDistributionPart(stage, std::move(document));
}

std::stop_token Session::ExecutionCancellation() const {
  std::lock_guard lock(execution_mutex_);
  if (auto execution = current_execution_.lock()) return execution->fragment_cancellation.get_token();
  return {};
}

InternalStatement Session::BindInternal(std::string_view sql) const {
  auto bound = BindInternalSql(connection(), sql);
  bound.cancellation = ExecutionCancellation();
  const int configured = runtime_.capture_query_profile.load();
  bound.profile_mode = settings().capture_query_profile.value_or(configured > 0 ? configured : -1);
  return bound;
}

void Session::NoteInternalSql(const std::string& kind, const InternalStatement& query, const std::string& stage) const {
  if (!runtime_.cluster) return;
  if (auto execution = current_execution_.lock())
    execution->NoteInternalSql(runtime_.cluster->options().node_name, kind, query, stage);
}

void Session::RememberDistribution(const std::string& statement_id, const std::string& execution_id, const std::string& json) {
  std::lock_guard lock(execution_mutex_);
  // The last few statements' documents, by every id they are known under: a client reads
  // the document after the result is gone, and the execution with it.
  for (const std::string& id : {statement_id, execution_id}) {
    if (id.empty()) continue;
    auto found = std::find_if(recent_distributions_.begin(), recent_distributions_.end(),
                              [&](const auto& entry) { return entry.first == id; });
    if (found != recent_distributions_.end()) {
      found->second = json;
    } else {
      recent_distributions_.emplace_back(id, json);
    }
  }
  while (recent_distributions_.size() > 64) recent_distributions_.pop_front();
}

boost::json::object Session::StatementDetails(std::string_view statement_id) {
  std::string distribution;
  {
    std::lock_guard lock(execution_mutex_);
    auto found = std::find_if(recent_distributions_.begin(), recent_distributions_.end(),
                              [&](const auto& entry) { return entry.first == statement_id; });
    if (found == recent_distributions_.end()) return {};
    distribution = found->second;
  }
  if (distribution.empty()) return {};
  boost::system::error_code ec;
  boost::json::value parsed = boost::json::parse(distribution, ec);
  if (ec || !parsed.is_object()) return {};
  return {{"distribution", std::move(parsed)}};
}

void Session::OnExecutionClose(std::function<void()> work) const {
  if (auto execution = current_execution_.lock()) {
    execution->OnClose(std::move(work));
  } else {
    work();
  }
}

std::unique_ptr<chargewire::PreparedStatement> Session::Prepare(std::string_view sql) {
  CheckAlive();
  const auto cluster_slot = ClusterRequestSlot();
  if (guard_) guard_->RefuseUntilPasswordChanged("preparing a statement", std::nullopt);
  SessionScope scope(this);
  state_epoch_++;  // what it prepares may set session state when it runs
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
  auto type = DUCKDB_V2_STATEMENT_TYPE_INVALID;
  try {
    if (!rbac_) RefuseAccessControlStatement(sql);
    const bool access_control = rbac_ && authz::LooksLikeAccessControlStatement(sql);
    if (access_control) RefuseStoreChangeWhenReadonly(principal_, sql);
    if (pieces.size() == 1 && !access_control) {
      if (ParseClusterSettingCommand(pieces[0]) || ParseSettingCommand(pieces[0]) || ParseKillSession(pieces[0])) {
        throw Error(ErrorCode::kSqlError, "ON CLUSTER, SET hardcharger.* and KILL SESSION can't be prepared; run them directly");
      }
      type = Authorize(pieces[0]);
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
  return std::make_unique<LoggedPrepared>(std::move(prepared), prepared_id, masked, type);
}

chargewire::StatementOutcome Session::ExecutePrepared(chargewire::PreparedStatement& statement,
                                                   const chargewire::Parameters& parameters) {
  CheckAlive();
  if (guard_) guard_->RefuseUntilPasswordChanged("a prepared statement", std::nullopt);
  SessionScope scope(this);
  state_epoch_++;  // it may be a SET, a SET VARIABLE or a CREATE TEMP
  const auto cluster_slot = ClusterRequestSlot();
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
  auto catalog_change = BeginCatalogChange(prepared.type, parameters.rows != nullptr);
  chargewire::StatementOutcome outcome;
  try {
    outcome = Track(StatementKind::kOther, text,
               {.statement = prepared.id,
                .execution = RequestStatementId(),
                .prepared = true},
               [&] {
                 if (!guard_) return DuckDBSession::ExecutePrepared(*prepared.inner, bound_parameters);
                 const bool has_parameters = parameters.rows != nullptr || !parameters.json.is_null();
                 return guard_->ExecutePrepared(*prepared.inner, has_parameters, [&](chargewire::PreparedStatement& inner) {
                   return DuckDBSession::ExecutePrepared(inner, bound_parameters);
                 }, parameters.json);
               }, cluster_slot);
  } catch (...) {
    // An Arrow parameter batch can finish earlier executions before a later row fails.
    FinishCatalogChanges(catalog_change);
    RecordCommittedClusterObjects();
    throw;
  }
  FinishCatalogChanges(catalog_change);
  RecordCommittedClusterObjects();
  return outcome;
}

int64_t Session::Ingest(const chargewire::IngestTarget& target, std::shared_ptr<arrow::RecordBatchReader> rows) {
  CheckAlive();
  if (guard_) guard_->RefuseUntilPasswordChanged("an ingest", std::nullopt);
  SessionScope scope(this);
  state_epoch_++;  // its target may be a temporary table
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
  const auto cluster_slot = ClusterRequestSlot();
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
  state_epoch_++;  // the options are DuckDB settings of this session
  if (const auto* catalog = options.if_contains("catalog"); catalog && catalog->is_string()) {
    for (const auto& managed : ManagedCatalogs()) {
      if (catalog->as_string() != managed.name) continue;
      json::object rest = options;
      rest.erase("catalog");
      auto errors = DuckDBSession::SetOptions(rest);
      AcceptSessionTagOption(rest, errors);
      errors.emplace("catalog", Error(ErrorCode::kPermissionDenied,
                                      "the " + managed.label + " catalog can't be the session's catalog (read access "
                                      "to catalog '" + managed.name + "' is for administrators querying it by name)"));
      return errors;
    }
  }
  auto errors = DuckDBSession::SetOptions(options);
  AcceptSessionTagOption(options, errors);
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

void Session::AcceptSessionTagOption(const json::object& options, const chargewire::OptionErrors& errors) {
  const auto* tag = options.if_contains("session_tag");
  if (tag == nullptr || errors.contains("session_tag")) return;
  {
    MutexLock lock(activity_mutex_);
    activity_.session_tag_option = tag->is_null() ? std::string() : json::serialize(*tag);
  }
  // Recorded as SET hardcharger.session_tag is (issue #111). At creation this is queued
  // before anything the session runs, so its first statement's row already has the tag.
  RecordSessionTag();
}

bool Session::TakeOptionsChanged() {
  // Hardcharger SET/RESET commands bypass DuckDBSession::Execute and its dirty flag.
  const bool duckdb_changed = DuckDBSession::TakeOptionsChanged();
  return std::exchange(distribution_option_changed_, false) || duckdb_changed;
}

json::object Session::Options() {
  CheckAlive();
  auto options = DuckDBSession::Options();
  // Read-only effective mode for clients with a per-session execution control. Omitted
  // outside a cluster; SET/RESET SESSION hardcharger.distribution remains the setter.
  if (runtime_.cluster != nullptr) {
    const int mode = DistributionMode();
    options["hardcharger_distribution"] = mode == 0 ? "off" : mode == 1 ? "auto" : mode == 3 ? "cluster" : "force";
  }
  return options;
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
  RecordCommittedClusterObjects();
  return state;
}

namespace test_hooks {

void BeforeSessionEnder() {
#ifdef HARDCHARGER_TEST_HOOKS
  // Test builds only: HARDCHARGER_TEST_SESSION_ENDER_DELAY_MS holds each session end that access
  // control asks of the servers that long, once the log says so.
  if (const char* delay = std::getenv("HARDCHARGER_TEST_SESSION_ENDER_DELAY_MS"); delay != nullptr) {
    Log(LogLevel::kInfo, "test hook: holding a session end", {{"delay_ms", delay}});
    std::this_thread::sleep_for(std::chrono::milliseconds(std::atoll(delay)));
  }
#endif
}

void TagStage([[maybe_unused]] std::string& query_tag, [[maybe_unused]] const std::string& stage) {
#ifdef HARDCHARGER_TEST_HOOKS
  if (!stage.empty() && std::getenv("HARDCHARGER_TEST_STAGE_FILE")) {
    auto tag = json::parse(query_tag);
    tag.as_object()["test_stage"] = stage.substr(stage.rfind('-') + 1);
    query_tag = json::serialize(tag);
  }
#endif
}

void AfterReady() {
#ifdef HARDCHARGER_TEST_HOOKS
  // Test builds only: with HARDCHARGER_TEST_FAIL_START_ON_FILE set, the start fails once that
  // file exists, after the server has answered clients (a start that fails late).
  if (const char* file = std::getenv("HARDCHARGER_TEST_FAIL_START_ON_FILE"); file != nullptr) {
    while (!std::filesystem::exists(file)) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    throw std::runtime_error("test hook: the start failed after the server answered");
  }
#endif
}

}  // namespace test_hooks

}  // namespace hardcharger
