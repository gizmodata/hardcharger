// Hardcharger's engine: Chargewire's DuckDB backend, with Hardcharger's statement path
// around it (guards, the hardcharger.* settings, KILL SESSION, the statement queue,
// metrics and statement logging) and the server's SQL functions.
#pragma once

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "parse_guard.hpp"
#include "authz/authz.hpp"
#include "catalog_log.hpp"
#include "config.hpp"
#include "duckdb_backend.hpp"
#include "duckdb_session.hpp"
#include "guards.hpp"
#include "health.hpp"
#include "instrumentation.hpp"
#include "logging.hpp"
#include "runtime.hpp"
#include "sql_text.hpp"
#include "thread_annotations.hpp"

namespace hardcharger {

struct BoundSecrets;     // engine.cc
struct MaskedSql;        // redact.hpp
struct MaskedStatement;  // redact.hpp

// The catalog with the server's own read-only views (hardcharger_index_info, ...).
inline constexpr const char* kSystemCatalog = "_hardcharger_system";

// A failure of the init SQL, with a message made loggable where it was built: the reason
// with every credential value replaced, and the statement that failed as the log shows
// statements. (A second reading of it as text that is not a statement would only take a
// comparison of two credential-named columns for a key and its value.)
class InitSqlError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// For a LOAD that failed because the extension needs another one that isn't installed
// (iceberg needs avro): what to run, said first; nullopt for any other error.
std::optional<std::string> ExtensionDependencyHint(std::string_view message);

class Backend : public chargewire_duckdb::DuckDBBackend {
 public:
  // Opens the database, attaches the system catalog and runs the init SQL; throws (and
  // the server doesn't start) if any of it fails. With `access`, every session is under
  // access control.
  Backend(Runtime& runtime, std::shared_ptr<authz::AccessControl> access = nullptr);
  ~Backend() override;

  chargewire::ServerIdentity Identity() override;
  boost::json::object ServerInfo() override;
  void CheckHealth() override;

  // Starts the background health check; call once the server is about to serve.
  void StartHealthCheck();
  void StopHealthCheck();
  // Closes this instance's instrumentation records (sessions, instance) and stops it.
  void StopInstrumentation();

 protected:
  std::unique_ptr<chargewire::EngineSession> NewSession(const chargewire::Principal& principal,
                                                     const std::string& session_id) override;
  // NewSession, then the client's options, except in a session held until its password is
  // changed (Session::HeldUntilPasswordChanged): it opens where the server's sessions start,
  // the options left unapplied (they would tell an existing catalog or schema from a missing
  // one, and such a session runs nothing but the change), and the refusal audited.
  std::unique_ptr<chargewire::EngineSession> OpenSession(const chargewire::Principal& principal,
                                                      const std::string& session_id,
                                                      const boost::json::object& options) override;

 private:
  void AttachSystemCatalog();
  void RunInitSql();
  // Settles where new sessions start (default_catalog / default_schema, else the init
  // SQL's final USE) and checks it exists; throws (the server doesn't start) if not.
  void ResolveDefaultLocation();

  Runtime& runtime_;
  std::shared_ptr<authz::AccessControl> access_;
  // Shared with the instance's file system, which outlives this object's members.
  std::shared_ptr<SensitivePaths> sensitive_paths_;
  // The server's own files, which no SQL opens (guards.hpp): shared with the file
  // system guard in the instance.
  std::shared_ptr<PrivateFiles> private_files_;
  // DuckDB's parser hook: the limits on statement text's shape (parse_guard.hpp).
  std::shared_ptr<ParseGuard> parse_guard_;
  std::string system_catalog_dir_;
  // The init SQL connection's current catalog and schema once the init SQL ran (unset
  // without init SQL).
  std::optional<std::pair<std::string, std::string>> init_sql_location_;
  // New sessions are moved to runtime_.default_catalog.default_schema: it isn't where a
  // fresh connection starts.
  bool start_sessions_elsewhere_ = false;
  std::unique_ptr<HealthChecker> health_;
  std::unique_ptr<Instrumentation> instrumentation_;
  std::unique_ptr<CatalogLog> catalog_log_;  // last: it takes the lines of everything above
};

// The ids one execution is logged and recorded in instrumentation under (Chargewire ids,
// the ones clients hold). A submitted statement's statement and execution share its q_...
// id; the statements of a submitted script are its executions q_....1, q_....2, ... (by
// position in the script); a prepared statement's executions are each request's own q_...
struct ExecutionIds {
  std::string statement;  // its sql_statements row: the submitted q_..., or the prepared statement's p_...
  std::string execution;  // q_..., or q_....N
  bool prepared = false;  // `statement` is a prepared statement's
};

class Session : public chargewire_duckdb::DuckDBSession {
 public:
  // With `access`, the session's connection is bound to `principal` before anything
  // runs on it; a session that cannot be bound is refused (the constructor throws).
  // `id` is the session's Chargewire id (s_...), the one its client holds: the session's
  // only id, in HARDCHARGER_CURRENT_SESSION(), hardcharger_sessions(), KILL SESSION, the
  // logs and the instrumentation tables.
  Session(Runtime& runtime, const SensitivePaths& sensitive_paths, duckdb_v2_instance_handle instance,
          chargewire::Principal principal, std::string id, bool capped,
          authz::AccessControl* access);
  ~Session() override;

  chargewire::StatementOutcome Execute(std::string_view sql,
                                    const boost::json::value& parameters) override;
  std::unique_ptr<chargewire::PreparedStatement> Prepare(std::string_view sql) override;
  chargewire::StatementOutcome ExecutePrepared(chargewire::PreparedStatement& statement,
                                            const chargewire::Parameters& parameters) override;
  int64_t Ingest(const chargewire::IngestTarget& target,
                 std::shared_ptr<arrow::RecordBatchReader> rows) override;
  std::shared_ptr<arrow::RecordBatchReader> Metadata(chargewire::MetadataKind kind,
                                                     const chargewire::MetadataFilter& filter) override;
  // A partitioned ingest's opening: refused, as each part is, in a session held until its
  // password is changed.
  void OpeningIngest(const chargewire::IngestTarget& target) override;
  chargewire::OptionErrors SetOptions(const boost::json::object& options) override;
  // Is the session held until its password is changed (it signed in with a temporary or
  // expired password that is still the user's)?
  bool HeldUntilPasswordChanged() const;
  // Audits options a held session was opened with and did not apply (OpenSession).
  void RefuseOptionsUntilPasswordChanged() const;
  boost::json::object Options() override;
  void SetReadOnly() override;
  void Commit() override;
  void Rollback() override;
  chargewire::TransactionState Transaction() override;
  std::optional<std::chrono::milliseconds> DefaultStatementTimeout() override;
  // SET hardcharger.idle_in_transaction_session_timeout, else the server's (SET GLOBAL, or
  // the idle_in_transaction_session_timeout option).
  std::optional<std::chrono::seconds> IdleInTransactionTimeout() override;
  // The Chargewire server ended this session itself ("idle", "idle_in_transaction"):
  // recorded as the session's end reason (the log and the instrumentation sessions table).
  void Ending(std::string_view reason) override;
  // Killed (KILL SESSION) or ended by access control: session_ended with its reason.
  void CheckEnded() override;
  // Also stops a statement waiting in the statement queue.
  void Interrupt() override;
  // Interrupt(), remembering why (Chargewire's cancel_reason) for instrumentation and
  // hardcharger_active_connections().
  void Cancel(std::string_view reason) override;
  // The request's Chargewire-Query-Tag (Chargewire §2.5), for the statement about to run.
  void SetQueryTag(const boost::json::object* tag) override;
  // The Chargewire id the client holds for what is about to run (q_..., p_...): the id it
  // is logged and recorded in instrumentation under.
  void SetStatementId(std::string_view id) override;
  // When the server accepted the statement about to run (the instant its timeout counts
  // from): what a cancelled statement's logged duration counts from.
  void SetStatementSubmitted(std::chrono::steady_clock::time_point submitted) override;

  // Moves the new session to catalog.schema (the server's default_catalog /
  // default_schema), before the client's own session options apply. Under access control
  // the move is checked like the user's own USE: a session whose user may not see it stays
  // where it started, and so does a tenant's session that starts in its tenant's default
  // catalog. Returns whether it moved.
  bool StartIn(const std::string& catalog, const std::string& schema);

  // ---- What the settings, SQL functions and KILL SESSION read ----
  const std::string& id() const { return id_; }
  const chargewire::Principal& principal() const { return principal_; }
  // The administrator (its sign-in's role), or a store user acting as System Admin right
  // now (SET ROLE SYSTEM ADMIN, asked of the grants at each call): everything keyed on
  // "this is an administrator" holds for both, and stops holding for the second at RESET
  // ROLE or once its user no longer holds SYSTEM ADMIN. Safe from any thread.
  bool admin() const { return principal_.role == "admin" || system_admin(); }
  // A store user's session acting as System Admin right now.
  bool system_admin() const { return guard_ && guard_->system_admin(); }
  // What SET ROLE made the session act as: a role's name, "SYSTEM ADMIN", or empty.
  std::string active_role() const { return guard_ ? guard_->active_role() : std::string(); }
  // What is_role_active() and session_attribute() answer in this session: what a row or
  // masking policy sees for it.
  authz::SessionPolicyContext policy_context() const;
  bool read_only_session() const { return read_only_session_; }
  // Native SQL callbacks lose their typed error through DuckDB's C API. Remember
  // this refusal so the statement boundary can return read_only / 25006.
  void RequireWritableSqlFunction();
  // An administrator whose token carries no catalog_access rules: the superuser, who
  // sees and manages every session. A restricted administrator (admin token with rules)
  // is not one, so it sees only its own session, like a non-administrator.
  bool full_admin() const { return admin() && (!guard_ || guard_->unrestricted()); }
  Runtime& runtime() const { return runtime_; }
  int64_t started_at_us() const { return started_at_us_; }
  bool running() const { return running_ > 0; }
  // The tenant of an access-control store user ("" for none).
  std::string tenant() const;

  // What the session is doing, for hardcharger_active_connections() (safe from any thread).
  struct Activity {
    std::string statement;            // what it runs now, as the logs show it; empty: nothing
    int64_t statement_started_us = 0;  // when it left the statement queue (since the epoch)
    int64_t queued_since_us = 0;       // waiting in the statement queue since; 0: not waiting
    bool ingesting = false;            // a bulk ingest is running
    std::string cancel_reason;         // why its latest statement was cancelled, until the next
    std::string session_tag_option;    // the Chargewire session_tag option, as JSON text
  };
  Activity activity() const;
  // Why the current statement was cancelled (Cancel()), or empty.
  std::string cancel_reason() const;

  // The rows of an access-control introspection table (hardcharger_grants(), ...) this
  // session may see: none on a server without an access-control store.
  std::shared_ptr<arrow::RecordBatch> AccessTableRows(authz::AccessTable table,
                                                      const std::optional<std::string>& user_name) const;

  // Whether the session is inside a transaction (BEGIN, or autocommit off), and whether
  // that transaction failed and waits for a ROLLBACK: what Transaction() last said, for the
  // metrics (safe from any thread).
  chargewire::TransactionState transaction() const { return transaction_; }

  // Ends the session from another thread: its running or queued statement stops and
  // its next request fails with session_ended.
  void Kill();
  bool killed() const { return killed_; }

  // Settings chosen with SET [SESSION] hardcharger.*; unset ones follow the server's.
  struct Settings {
    std::optional<int64_t> query_timeout;
    std::optional<int64_t> idle_in_transaction_session_timeout;  // seconds; 0 = never
    std::optional<LogLevel> query_log_level;
    std::optional<bool> bypass_queue;
    std::optional<int64_t> max_queue_wait;
    std::optional<int> capture_query_profile;  // 0 off, 1 standard, 2 detailed
    std::string session_tag;
    std::string query_tag;
  };
  Settings settings() const;
  void UpdateSettings(const std::function<void(Settings&)>& update);
  // The query tag recorded with the statement starting now: the request's Chargewire-Query-Tag,
  // else SET hardcharger.query_tag. On the session's engine thread only.
  std::string StatementQueryTag() const;
  LogLevel QueryLogLevel() const;
  void LogQuery(LogLevel level, std::string_view message, const LogFields& fields) const;
  // Logs "statement failed" for a statement of this session, with its text and its error
  // as they may be logged (MaskedStatement::text, RedactError's).
  void LogFailed(const LogFields& id_fields, std::string_view logged_sql, const std::string& logged_error);
  // A tracked execution ended (its Execution calls it).
  void FinishRunning();

 private:
  // Throws once the session was killed or, under access control, unless it is bound
  // and still live.
  void CheckAlive() const;
  std::string request_query_tag_;  // SetQueryTag()'s, as JSON text; engine thread only
  std::string request_statement_id_;  // SetStatementId()'s; engine thread only
  std::chrono::steady_clock::time_point request_submitted_{};  // SetStatementSubmitted()'s; engine thread only
  // The id of what runs now: the client's (SetStatementId()), or, for work that reached
  // the engine without one, a new id of the server's own (x_...).
  std::string RequestStatementId() const;
  // Runs `run` (DuckDB) under access control when the session has it.
  chargewire::StatementOutcome Guarded(std::string_view sql, bool has_parameters,
                                    const std::function<chargewire::StatementOutcome()>& run,
                                      const boost::json::value& parameters = {});
  // Refuses what the principal may not run; returns the statement's type.
  DUCKDB_V2_STATEMENT_TYPE Authorize(const Piece& piece);
  chargewire::StatementOutcome RunCommand(const Piece& piece);
  // A tracked statement's text for its sinks: what the request's one reading (MaskSql) made
  // of it, and the values its errors must not quote.
  struct TrackedText {
    std::shared_ptr<const MaskedSql> request;  // owns `statement`
    const MaskedStatement* statement = nullptr;  // the request, or the one of its statements that runs
    std::string logged;  // the log's and the record's text, when not statement->text
    std::string shown;   // hardcharger_active_connections()'s, when not `logged`
    std::shared_ptr<BoundSecrets> bound;  // what is bound to the statement's masked placeholders
    // An error of the statement as it may be logged and stored.
    std::string Error(std::string_view error) const;
  };
  // The text of statement number `statement` (from 0) of the request read as `request`;
  // `piece`: that statement as written.
  TrackedText TextOf(std::shared_ptr<const MaskedSql> request, std::size_t statement, std::string_view piece);
  std::size_t text_pieces_ = 0;  // how many statements the request being run has; engine thread only
  // Takes a queue slot (when the queue is on), runs `work`, and tracks its outcome
  // until its rows are read: running state, metrics, the slot.
  // `ids`: what it is recorded and logged under.
  chargewire::StatementOutcome Track(StatementKind kind, const TrackedText& text, const ExecutionIds& ids,
                                  const std::function<chargewire::StatementOutcome()>& work);
  // A new statement starts: the previous one's cancellation is over.
  void BeginStatement();
  // A catalog the server owns (instrumentation, logs) and what it is called in messages.
  struct ManagedCatalog {
    std::string name;
    std::string label;
  };
  std::vector<ManagedCatalog> ManagedCatalogs() const;
  void GuardManagedCatalog(const Piece& piece, DUCKDB_V2_STATEMENT_TYPE type, const ManagedCatalog& managed) const;
  // A bulk ingest never writes a catalog the server owns, whoever asks (SQL can't either).
  void RefuseIngestIntoManagedCatalog(const chargewire::IngestTarget& target) const;
  // Turns DuckDB's profiler on or off for the next execution; returns where it will write
  // the profile (empty: none).
  std::string PrepareProfile(const std::string& execution_id, bool allowed);

  Runtime& runtime_;
  const SensitivePaths& sensitive_paths_;
  const chargewire::Principal principal_;
  const bool access_controlled_;  // bound to access control (RBAC, or catalog_access rules only)
  const bool rbac_;               // ... with a store: users, roles, grants, access-control statements
  std::shared_ptr<authz::SessionGuard> guard_;  // set exactly when access_controlled_
  const std::string id_;
  const int64_t started_at_us_;
  std::atomic<int> running_ = 0;
  std::atomic<bool> killed_ = false;
  std::atomic<bool> read_only_session_ = false;
  std::atomic<bool> read_only_function_refused_ = false;
  std::string end_reason_;  // Ending()'s, on the engine thread; empty: closed by its client
  std::atomic<bool> interrupted_ = false;  // the current statement was cancelled
  std::atomic<chargewire::TransactionState> transaction_ = chargewire::TransactionState::kNone;
  int profile_mode_ = 0;        // what the connection's profiler is set to

  mutable Mutex settings_mutex_;
  Settings settings_ HC_GUARDED_BY(settings_mutex_);
  mutable Mutex activity_mutex_;
  Activity activity_ HC_GUARDED_BY(activity_mutex_);
};

// The session whose statement this thread is running, for the SQL functions; null
// outside a client statement (init SQL, the health check).
Session* CurrentSession();

}  // namespace hardcharger
