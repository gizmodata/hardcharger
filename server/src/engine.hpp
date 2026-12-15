// Hardcharger's engine: Chargewire's DuckDB backend, with Hardcharger's statement path
// around it (guards, the hardcharger.* settings, KILL SESSION, the statement queue,
// metrics and statement logging) and the server's SQL functions.
#pragma once

#include "internal_sql.hpp"
#include "cluster.hpp"

#include <boost/json.hpp>

#include <array>
#include <atomic>
#include <condition_variable>
#include <stop_token>
#include <functional>
#include <deque>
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
#include "cluster_objects.hpp"
#include "cluster_planner.hpp"
#include "plan/write_target.hpp"
#include "sql_text.hpp"
#include "thread_annotations.hpp"

namespace hardcharger {

class ClusterObjectTransaction;  // cluster_transaction.hpp
namespace authz { class CatalogAdoption; class CatalogMutation; }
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
  // DuckDB's, plus result_locations in a cluster (RunPassThrough).
  chargewire::BackendCapabilities Capabilities() override;
  boost::json::object ServerInfo() override;
  void CheckHealth() override;

  // Starts the background health check; call once the server is about to serve.
  void StartHealthCheck();
  void StopHealthCheck();
  // Closes this instance's instrumentation records (sessions, instance) and stops it.
  void StopInstrumentation();
  // Refuses `path` (a directory of the server's own, such as spilled stages) to every
  // statement, under `category`.
  void ProtectPrivateDirectory(const std::string& path, const std::string& category);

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
  // The instance's buffer pool as the place for a cluster node's staged rows.
  std::unique_ptr<RowBuffers> row_buffers_;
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
class Execution;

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
  bool TakeOptionsChanged() override;
  // The statement document's `distribution` block (Chargewire §6.2) for the statement
  // running, or whose result is open: where its fragments ran and how they stand. From
  // any thread.
  boost::json::object StatementDetails(std::string_view statement_id) override;
  // Keeps a statement's distribution document under its ids (Execution::SetDistribution),
  // the last few, for StatementDetails: a client reads the document after the result is gone.
  NodeProgress TrackFragments(const std::string& stage, const std::vector<std::string>& nodes,
                              const InternalStatement& query) const;
  // Runs the statement on this node alone and, past hardcharger.race_delay_ms, the
  // distributed plan beside it: the first to finish answers, the other is cancelled. Empty
  // when the statement does not race (the caller runs the plan as usual).
  std::optional<chargewire::StatementOutcome> RunRace(std::string_view sql, const std::string& statement_id);
  // Whether the statement races (decided before any planning: one bounded SELECT, auto, a
  // cluster of two or more, no earlier answer that says otherwise for this SQL, and a
  // session the cluster's side can stand in for: SessionStateDifference()).
  // With the plan-based planner the plan's estimates gate it too (hardcharger.race_min_rows /
  // race_max_rows): `skip`, when given, says what runs instead of a race it rules out, "one
  // node" or "cluster", and why (empty: the race was ruled out otherwise, or it races).
  struct RaceSkip {
    std::string run_on;  // "one node" or "cluster"
    std::string why;
  };
  bool RaceCandidate(std::string_view sql, RaceSkip* skip = nullptr);
  // Runs a plan-based plan's result stage. A node lost on the way (NodeUnreachable) before the
  // first batch reached the caller: the statement is planned again without the lost nodes, at
  // the same lakes' snapshots, and run again, at most hardcharger.stage_retries times; then it
  // fails naming every node it lost.
  chargewire::StatementOutcome RunPlaced(std::string_view sql, DistributedPlan plan, int mode);
  // Why a session of this principal opened fresh (what the race's cluster side and every
  // fragment run in) could answer a statement differently from this one, or empty when it
  // could not: an open transaction, SET ROLE, session variables, session-scoped DuckDB
  // settings, temporary objects. Fails closed: a check that can't run is a difference.
  std::string SessionStateDifference();
  void RememberDistribution(const std::string& statement_id, const std::string& execution_id, const std::string& json);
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
  // Chargewire-Result-Locations: remote on the request running: the client reads a
  // partition held by another node at that node (RunPassThrough). Engine thread only.
  void SetResultLocations(bool remote) override { result_locations_ = remote; }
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
  // The principal a token for this session's work on the nodes is minted for (fragments,
  // stages, exchanges, writes, settings): its own, with the role SET ROLE made it act with
  // (kActiveRoleClaim), so that every node's session acts with that role only. A session acting
  // as System Admin gives its user's principal without the elevation.
  boost::json::value WorkerAdmission() const;
  chargewire::Principal NodePrincipal(const boost::json::value* bound_admission = nullptr) const;
  // The client's session this session's statements are for: its own id, or for a node's session the
  // one its token names (kOriginSessionClaim).
  std::string OriginSessionId() const;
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
    std::optional<int64_t> distribution_admission_timeout;
    std::optional<int64_t> idle_in_transaction_session_timeout;  // seconds; 0 = never
    std::optional<LogLevel> query_log_level;
    std::optional<bool> bypass_queue;
    std::optional<int64_t> max_queue_wait;
    std::optional<int> capture_query_profile;  // 0 off, 1 standard, 2 detailed
    std::optional<int> distribution;           // 0 off, 1 auto, 2 force (hardcharger.distribution)
    std::optional<bool> exchange_bloom;           // hardcharger.exchange_bloom
    std::optional<bool> ndv_estimates;            // hardcharger.ndv_estimates
    std::optional<bool> ndv_background;           // hardcharger.ndv_background
    std::optional<int64_t> exchange_bloom_max_bytes;
    std::optional<int64_t> race_delay_ms;         // hardcharger.race_delay_ms (-1: no race)
    std::optional<int64_t> race_min_rows;         // hardcharger.race_min_rows (plan-based planner)
    std::optional<int64_t> race_max_rows;         // hardcharger.race_max_rows (0: no upper bound)
    std::optional<int64_t> stage_retries;         // hardcharger.stage_retries
    std::string session_tag;
    std::string query_tag;
  };
  Settings settings() const;
  void UpdateSettings(const std::function<void(Settings&)>& update);
  // Records the session's tags in instrumentation (MergedSessionTags of the session_tag
  // option and SET hardcharger.session_tag), after either changes. Safe from any thread:
  // concurrent changes are recorded in the order they read the two sources.
  void RecordSessionTag();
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
  bool result_locations_ = false;     // SetResultLocations()'s; engine thread only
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
  chargewire::StatementOutcome RunClusterSetting(const ClusterSettingCommand& command);
  // A statement that succeeded: recorded for the cluster's other nodes when it made a cluster object.
  void RecordClusterObject(DUCKDB_V2_STATEMENT_TYPE type, const Piece& piece);
  // Records for the other nodes what this session's committed transactions made
  // (ClusterObjectTransaction): a record made inside a transaction waits for its COMMIT.
  void RecordCommittedClusterObjects();
  // Before a DROP runs: where it will land, if it drops a view, macro or type of a local
  // catalog (cluster_drop_target_, for RecordClusterObject).
  void PrepareClusterDrop(DUCKDB_V2_STATEMENT_TYPE type, const Piece& piece);
  ClusterObjectContext ClusterObjectContextHere();
  // Distribution (cluster_planner.hpp): the session's mode, the planner's context, the
  // merge to run instead of a statement (or empty), and EXPLAIN DISTRIBUTED's rows.
  int DistributionMode() const;
  PlannerContext PlannerContextHere();
  // The plan to run instead of the statement (merge_sql set), or one with it empty.
  DistributedPlan DistributedRewrite(std::string_view sql);
  // `one_node_margin`: with mode 2 (force), a plan the placement keeps on one node by
  // PlannerContext::one_node_margin runs there, with no error.
  DistributedPlan DistributedRewriteIn(std::string_view sql, int mode, double one_node_margin = 0);
  chargewire::StatementOutcome ExplainDistributed(const std::string& sql);
  // Runs the plan's stages here, in order, keeping each one's rows under its id
  // (runtime.stages) for the merge and the fragments after it.
  void AdmitPlaced(const DistributedPlan& plan, bool replace_missing = false, bool can_retry = false);
  void RunStages(const DistributedPlan& plan, bool replace_missing = false, bool can_retry = false);
  std::pair<std::string, std::string> RunFeedingStage(const DistributedStage& stage, const InternalStatement& query,
                                                      const std::string& token, Execution& execution);
  // A feed stage's end, as the stages that wait for it see it.
  struct FeedEnd {
    std::mutex mutex;
    std::condition_variable_any changed;
    bool ended = false, succeeded = false;
    void Set(bool ok) {
      {
        std::lock_guard lock(mutex);
        ended = true;
        succeeded = ok;
      }
      changed.notify_all();
    }
    // Whether it ended well; false when it failed, or `stop` came first.
    bool Wait(std::stop_token stop) {
      std::unique_lock lock(mutex);
      changed.wait(lock, stop, [this] { return ended; });
      return ended && succeeded;
    }
  };
  struct SinkFilterMerge {
    std::once_flag once;
  };
  struct SinkFilterWait {
    DistributedStage::SinkFilter filter;
    std::shared_ptr<FeedEnd> ended;  // of the stage whose sink builds it
    std::shared_ptr<SinkFilterMerge> merge;
    InternalStatement fetch;  // what reads a node's own filter
  };
  std::pair<std::string, std::string> AwaitSinkFilters(const std::vector<SinkFilterWait>& waits, const std::string& token,
                                                       const std::vector<std::string>& nodes, std::stop_token stop);
  void ReleaseOrphanStages(const DistributedPlan& plan);
  // A plan that would hold more than kMaxStagePartsPerNode parts at once on a node is not run
  // across the nodes (`plan` becomes ineligible, saying why).
  void RefuseTooManyParts(DistributedPlan& plan, bool write_source = false);
  // Lets the plan's stages go (declared or run) when the execution running now closes,
  // or now, outside one.
  void ReleaseStagesOnClose(const DistributedPlan& plan);
  // A distributed write: INSERT INTO <lake table> SELECT ... whose SELECT every node runs
  // on its share, each writing a Parquet file into the lake, which this node then registers
  // as one snapshot (ducklake_add_data_files). Nullopt: not one (runs as any statement).
  // The transaction a distributed write commits in: begun on this session's connection by
  // the server, not the client (the session's own transaction state stays "none"), and
  // rolled back when let go uncommitted. A DELETE, UPDATE or MERGE begins it before its rows
  // are found, so the lake snapshot the nodes read is the transaction's own and DuckLake's
  // conflict check at commit covers everything committed since; a CTAS creates its table
  // and registers the nodes' files in it, so both are one snapshot.
  class WriteTransaction {
   public:
    explicit WriteTransaction(duckdb_v2_connection_handle connection);
    ~WriteTransaction();
    WriteTransaction(const WriteTransaction&) = delete;
    WriteTransaction& operator=(const WriteTransaction&) = delete;
    // Throws the commit's error (a DuckLake transaction conflict); the transaction is over
    // either way.
    void Commit();
    void Rollback();  // when still open

   private:
    duckdb_v2_connection_handle connection_;
    bool open_ = true;
  };
  struct DistributedInsert {
    std::string kind = "INSERT";  // INSERT | CREATE TABLE AS | COPY
    std::string catalog, schema, table;
    std::string data_path;
    DistributedPlan plan;
    std::string create_sql;  // CREATE TABLE ... AS SELECT: the table is made here, empty, once the nodes have written
    std::vector<std::string> column_names, column_types;  // the target's (an INSERT): what the nodes' rows are cast to
    // What every node runs to give the rows it writes (the plan-based planner: the target's
    // columns, cast, from the plan's final rows). Empty: the plan's fragment, cast by name.
    std::string rows_sql;
    // The plan-based planner, when the final rows exist only on this node (a final
    // aggregate, an ORDER BY): the write as written, over the plan's result, run here as one
    // statement (its own transaction). Empty: every node writes its rows.
    std::string statement_sql;
    // What each node's file must hold (name, DuckDB type, in order), checked before the
    // files are registered; empty: not checked.
    std::vector<std::pair<std::string, std::string>> file_columns;
  };
  // Thrown by RunDistributedInsert when every node refused the write for want of a storage
  // privilege: the statement runs here instead, as it would have without a cluster.
  struct DistributedWriteRefused {
    std::string where;
  };
  // A pass-through scan (DistributedPlan::pass_through), for a request that reads
  // partitions where they are (Chargewire-Result-Locations: remote): this node's share as
  // the rows, the other nodes' shares held on them under this statement's ids, for the
  // client to read at their client ports. Nullopt when a node can't hold its share (no
  // cluster_client_url, refused, gone): the caller merges here as usual.
  std::optional<chargewire::StatementOutcome> RunPassThrough(const DistributedPlan& plan, const std::string& statement_id);
  // A distributed DELETE or UPDATE of a lake table: the rows to change are found across
  // the nodes (each scans its share of the table's files for the WHERE and returns their
  // row ids, and for an UPDATE the new values), kept on this node as a stage, and this
  // node changes them by row id in one statement of its own: one transaction, one
  // snapshot, DuckLake writing the delete files as it always does. Nullopt: not one (runs
  // as any statement; `why` says what stood in the way).
  // A MERGE's rows are the matched pairs (the target row's id, the source row), found
  // across the nodes; the MERGE then runs here as written over them, joined back by row
  // id, with the source rows that matched nothing added for its INSERT clause.
  struct DistributedModify {
    std::string kind;  // DELETE | UPDATE | MERGE
    std::string catalog, schema, table;
    DistributedPlan plan;       // the rows' SELECT across the nodes, with the stage keeping them last
    std::string stage_id;       // the stage the rows are kept under
    std::string rows_sql;       // the SELECT the nodes run their shares of
    std::string statement_sql;  // what this node runs over the stage
    std::shared_ptr<WriteTransaction> transaction;  // begun before the rows were found
  };
  // `explain`: plan it outside a cluster or mode too, for EXPLAIN DISTRIBUTED.
  std::optional<DistributedModify> PlanDistributedModify(const Piece& piece, std::string* why = nullptr, bool explain = false);
  chargewire::StatementOutcome RunDistributedModify(const DistributedModify& modify, const std::string& statement_id);
  // INSERT INTO <lake table> SELECT ...; `why`, `explain` as for PlanDistributedModify.
  std::optional<DistributedInsert> PlanDistributedInsert(const Piece& piece, std::string* why = nullptr, bool explain = false);
  // CREATE [OR REPLACE] TABLE <lake table> AS SELECT ...: the table is created empty from
  // the SELECT's shape, then filled as a distributed INSERT.
  std::optional<DistributedInsert> PlanDistributedCreate(const Piece& piece, std::string* why = nullptr, bool explain = false);
  // COPY (SELECT ...) TO ...: the SELECT across the nodes (plan-based planner only), the
  // file written here as asked.
  std::optional<DistributedInsert> PlanDistributedCopy(const Piece& piece, std::string* why = nullptr, bool explain = false);
  // A write's target as the catalog holds its names: DuckDB finds a catalog, schema or table
  // whatever the case of the name the statement gives (quoted or not), and keeps each as it
  // was created, while the statement's tokens give them in lower case. Each name found is
  // replaced by the catalog's; `table` may be null (a table yet to be made), and a name not
  // found is left as it is.
  void NameAsCataloged(std::string& catalog, std::string& schema, std::string* table);
  // The table a write piece writes, as DuckDB's binder resolves its name in this session
  // (plan/write_target.hpp). `refused`: DuckDB itself refuses the statement, which then runs as
  // written, here, to give that error; otherwise no target means the reason it can't be shared.
  struct BoundTarget {
    std::optional<plan::WriteTarget> target;
    bool refused = false;
    std::string reason;
  };
  BoundTarget BindWriteTarget(const Piece& piece);
  // The column names and types DESCRIBE gives a SELECT.
  void DescribeColumns(const std::string& select, std::vector<std::string>& names, std::vector<std::string>& types);
  // A node: a session opened with a distributed write's signed claim (its one file), checked and noted.
  void OpenWriteClaim();
  // After each statement of such a session: a file finished once its claim had expired (its write
  // may have failed and taken its files back already) is removed here, and (`raise`) the
  // statement fails.
  void FenceClaimedWrite(bool raise = true);
  std::string claimed_write_path_;  // OpenWriteClaim
  int64_t claimed_write_expires_ = 0;
  // The SELECT of a write, planned by the planner the server runs. `exchanges`: its stages may
  // send each other rows between the nodes (an INSERT, CTAS or COPY reads the plan's result or
  // its rows stage; an UPDATE, DELETE or MERGE reads its first stage's rows, so not those).
  DistributedPlan PlanWriteSource(PlannerContext context, const std::string& select, int mode, bool exchanges = false);
  // Why a write by this caller (not a full administrator) keeps to one node, checked on the
  // whole statement as the caller (cluster_placement.hpp WriteBoundary); empty when its parts
  // may run on the nodes; nullopt when access control refuses it to the caller (run as
  // written, it gets the one-node refusal).
  std::optional<std::string> CallerWriteBoundary(std::string_view statement);
  chargewire::StatementOutcome RunDistributedInsert(const DistributedInsert& insert, const std::string& statement_id);

 public:
  // What the statement running now does across the cluster (hardcharger_cluster_fragments
  // tells it), as JSON for the SQL Monitor: on the execution's record, live and in history.
  void NoteDistribution(const std::string& json) const;
  // One stage's fragments (hardcharger_cluster_fragments names the stage, "" for the
  // statement's own): the execution's document is every stage's together.
  void NoteFragments(const std::string& stage, boost::json::object document) const;
  std::stop_token ExecutionCancellation() const;
  InternalStatement BindInternal(std::string_view sql) const;
  void NoteInternalSql(const std::string& kind, const InternalStatement& query, const std::string& stage = "") const;
  // Runs `work` when the execution running now closes (its result let go), or now, outside one.
  void OnExecutionClose(std::function<void()> work) const;

 private:
  bool distribution_option_changed_ = false;  // on the session strand, like DuckDB options
  // Session strand. Moves on whenever something ran that may leave session state behind
  // (SET, SET VARIABLE, CREATE TEMP, USE, a prepared statement, an ingest, session
  // options): SessionStateDifference() then asks DuckDB again, once per move. Never moved:
  // the session is as it opened, and nothing is asked.
  uint64_t state_epoch_ = 0;
  uint64_t state_checked_epoch_ = 0;
  std::string state_difference_;  // what the check at state_checked_epoch_ found
  mutable std::mutex execution_mutex_;  // current_execution_ and the documents are read from the server's threads too
  // What a race taught about one SQL text. local_ms is a local winner's time to its first
  // batch; no time means the cluster won or declined, so the next run goes straight to
  // normal distributed planning. outran_cluster: that local answer came while the cluster's
  // side, started after the head start, was still working. The measured loser is not
  // given the repeat: it races again.
  struct RaceSample {
    std::optional<int64_t> local_ms;
    bool outran_cluster = false;
  };
  std::deque<std::pair<std::size_t, RaceSample>> race_samples_;
  // Set only while RunPlaced plans a statement again: the nodes it lost, and the snapshots the
  // first run read (PlannerContextHere hands them to the planner).
  std::vector<std::string> retry_without_;
  std::map<std::string, std::string> retry_snapshots_;
  std::deque<std::pair<std::string, std::string>> recent_distributions_;  // by statement or execution id, oldest first
  std::weak_ptr<Execution> current_execution_;  // the statement Track() is running, for NoteDistribution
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
                                  const std::function<chargewire::StatementOutcome()>& work, const std::shared_ptr<void>& cluster_slot);
  // A new statement starts: the previous one's cancellation is over.
  void BeginStatement();
  std::shared_ptr<void> ClusterRequestSlot() const;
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
  // A stage session's claim, taken out of the principal: what this session asks of other nodes
  // (fragments, stages of its own) is asked as the caller, never as this stage.
  std::stop_token worker_cancellation_;
  std::shared_ptr<void> worker_slot_;  // remains pinned through destruction of this stage's sessions and rows
  std::optional<std::stop_callback<std::function<void()>>> worker_interrupt_;
  const boost::json::value exchange_stage_claim_;
  const chargewire::Principal principal_;
  const bool access_controlled_;  // bound to access control (RBAC, or catalog_access rules only)
  const bool rbac_;               // ... with a store: users, roles, grants, access-control statements
  authz::AccessControl* const access_;     // the server's access control (nullptr: none)
  const duckdb_v2_instance_handle instance_;  // for a connection of the server's own (AdoptAfterAttach)
  // After an ATTACH: what the attached catalog holds with no owner on record becomes the
  // administrator's (AccessControl::ReconcileHeldNames).
  struct CatalogExecution {
    std::shared_ptr<void> sweep_fence;
    std::shared_ptr<authz::CatalogMutation> mutation;
  };
  CatalogExecution BeginCatalogChange(DUCKDB_V2_STATEMENT_TYPE type, bool multiple = false);
  void FinishCatalogChanges(CatalogExecution& execution);
  std::weak_ptr<authz::CatalogMutation> catalog_mutation_;  // only while its statement binds and runs
  void AdoptCommittedCatalog(const std::shared_ptr<authz::CatalogAdoption>& adoption);
  std::shared_ptr<authz::SessionGuard> guard_;  // set exactly when access_controlled_
  std::shared_ptr<ClusterObjectTransaction> cluster_object_transaction_;  // on a cluster node
  std::optional<std::array<std::string, 3>> cluster_drop_target_;  // PrepareClusterDrop's answer
  bool cluster_drop_temporary_ = false;  // ... or: the DROP lands on a temporary object
  std::shared_ptr<void> exchange_stage_;  // a stage session's registration (exchange_stage.hpp)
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
  // Notes a session_tag option SetOptions accepted (`errors` has none for it) and records it.
  void AcceptSessionTagOption(const boost::json::object& options, const chargewire::OptionErrors& errors);
  Mutex session_tag_mutex_;  // orders RecordSessionTag()'s reads and writes
};

// A session's tags: the Chargewire session_tag option's keys, then SET
// hardcharger.session_tag's, which win (each JSON text, empty for none). A value that isn't
// a JSON object counts as the key "session_tag"; one that doesn't parse is skipped. Both
// hardcharger_active_connections().session_tags and the instrumentation's session_tag use it.
boost::json::object MergedSessionTags(const std::string& option, const std::string& setting);

// The session whose statement this thread is running, for the SQL functions; null
// outside a client statement (init SQL, the health check).
Session* CurrentSession();

// Hooks main.cc calls; they do nothing outside test builds (HARDCHARGER_TEST_HOOKS, which is
// given to engine.cc alone, so they are defined there).
namespace test_hooks {
// Before a session end access control asks of the servers.
void BeforeSessionEnder();
// Once the server has said it is ready, before it waits for a signal.
void AfterReady();
}  // namespace test_hooks

}  // namespace hardcharger
