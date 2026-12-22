// Enforcement of grants on every statement, inside DuckDB.
//
// A DuckDB optimizer extension's pre-optimize hook receives the bound logical
// plan of every statement before any optimization, walks it, and checks each
// table read or written, each column referenced and each DDL object against the
// current snapshot. Anything it cannot classify is denied. A per-session DuckDB
// state then refuses any statement that reached the end of preparation without
// being checked (the optimizer, and with it the hook, can be skipped), and asks
// DuckDB to re-plan a prepared statement when grants changed since it was
// checked, so a REVOKE applies to the next execution.

#pragma once

#include <atomic>
#include <boost/json.hpp>
#include <duckdb.hpp>
#include <duckdb/main/client_context_state.hpp>
#include <duckdb/parser/parsed_data/create_info.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "authz/engine.hpp"
#include "authz/ranger/audit_event.hpp"
#include "thread_annotations.hpp"

namespace hardcharger::authz {

// Who is acting, as the external policy service receives it
// ({"action", "user", "roles", "active_role", "tenant", "scoped_token", ...}).
boost::json::object PolicyInput(const Snapshot& snapshot, const Principal& principal,
                                const std::string& action);

constexpr const char* kRbacSessionStateName = "hardcharger_authz";

// Why EXECUTE on the table function `name_lower` can't be granted, if it can't: every user
// may call it already, the storage privileges check it, or it stays the administrator's
// (the server's own, the engine's internals, and the ones that run SQL or reach memory).
std::optional<std::string> UngrantableTableFunction(const std::string& name_lower);

// What a session that said SET ROLE SYSTEM ADMIN is told once its user no longer holds it.
std::string SystemAdminLostMessage(const std::string& user_name);

// Whether servers sharing an access-control store each hold their own copy of a catalog of
// this type (DuckDB's catalog type name, any case), so that its names' records may be another
// server's object of that name. Fail closed: every type is, except those whose catalog is a
// remote service every server attaching it under one name reaches as the same catalog.
bool CatalogTypeHeldPerServer(std::string_view type);



// Ownership bookkeeping a statement asks for once it has run successfully.
struct PendingOwnership {
  enum class Kind { kCreate, kDrop, kRename };
  Kind kind;
  ObjectPath object;
  ObjectType type;
  std::string definition_hash = {};  // a created view's (OwnerRecord::definition_hash)
  bool recorded = false;  // creation/rename metadata installed before execution
  ObjectPath destination = {};  // rename target
  bool fresh = false;  // a creation, not a replacement of an existing object
  // In a catalog every server holds its own copy of (a DuckDB catalog, in memory or a
  // file): on a store several servers share, the store's records for the name may be
  // another server's object of that name (RecordCreatedOwners).
  bool per_server = false;
  // An administrator's DROP ... IF EXISTS of a name this server has no object of
  // (RbacEngine::ReleaseHere).
  bool absent_here = false;
};

// An owner record written before its statement ran, and what it replaced (to put back if
// the statement fails).
struct RecordedOwnership {
  ObjectPath object;
  ObjectType type = ObjectType::kTable;
  std::optional<OwnerRecord> previous;
  std::optional<ObjectAccessRecords> previous_access;  // fresh name or rename destination, including policies
  bool held = false;  // this server became a holder of the name (Snapshot::holders): no longer, if undone
  bool keep_records = false;  // only `held` is undone (the records were kept as they were)
  // Set: no record, but the name change begun for the statement (RbacEngine::BeginNameChange),
  // cancelled if the statement fails.
  std::shared_ptr<RbacEngine::NameReader> name_change = nullptr;
};

// Is `name` in `schema` of DuckLake catalog `lake` a table or view now, and has it been that
// one, and `schema` one schema, in every version the lake still keeps? The grants, owner and policies recorded under
// a name are those of the object the name is now, so only such a name is read at another
// version of the lake by anyone but an administrator. Asked of the lake's metadata on a
// connection of the server's own. False when it cannot be told.
bool LakeNameKeptOneObject(duckdb::DatabaseInstance& db, const std::string& lake, const std::string& schema,
                           const std::string& name);
// Is attached catalog `catalog` a DuckLake (also when that cannot be told)?
bool IsDuckLakeCatalog(duckdb::DatabaseInstance& db, const std::string& catalog);
std::string OtherLakeVersionRefusal(const ObjectPath& path);

// A DuckLake attached through a secret (duckdb_databases() shows no path): whether its
// metadata catalog is a database every server may reach (PostgreSQL, MySQL, object storage).
// Needs a transaction. SharedLakePath(key): the path such a lake is classified by, `key`
// telling one lake from another (its data path).
bool LakeMetadataShared(duckdb::ClientContext& context, const std::string& catalog);
std::string SharedLakePath(const std::string& key);

class RbacSessionState : public duckdb::ClientContextState {
 public:
  RbacSessionState(std::shared_ptr<RbacEngine> engine, Principal principal);
  ~RbacSessionState() override;

  // The engine's snapshot as this session's transaction reads it: a name whose records moved
  // to an object the transaction does not see gives it nothing (Snapshot::Superseded).
  // `in_transaction`: false where no transaction may be open (then: as one that begins now).
  std::shared_ptr<const Snapshot> SnapshotOf(RbacEngine& engine, bool in_transaction = true) const;

  // Who the session acts as now. A copy: SET ROLE may change it between statements. A
  // session that said SET ROLE SYSTEM ADMIN acts as the administrator (a superuser that
  // names its user, Principal::acting_user_id) for as long as its user holds SYSTEM ADMIN
  // in the snapshot the engine holds at this call: asked again on every call, so nothing
  // here remembers that it did. Once the user does not, this is the user with no role at
  // all, until RESET ROLE.
  Principal principal() const;
  // The store user (or the administrator) the session signed in as, with its SET ROLE
  // choice, whatever it acts as now.
  Principal session_principal() const {
    MutexLock lock(principal_mutex_);
    return principal_;
  }
  // The session said SET ROLE SYSTEM ADMIN and has not said otherwise since (whether or
  // not its user still holds it).
  bool asks_system_admin() const {
    MutexLock lock(principal_mutex_);
    return principal_.asks_system_admin();
  }
  // Acting as System Admin rests on the store's own word, read before each request of a
  // session that asks for it (SessionGuard::VerifySystemAdmin): `error` is why that could
  // not be had (the store did not answer), or empty when it was. While it is not empty the
  // session acts as nobody: principal() is its user with no role, as when it no longer
  // holds SYSTEM ADMIN.
  void SetSystemAdminUnverified(std::string error) {
    MutexLock lock(principal_mutex_);
    system_admin_unverified_ = std::move(error);
  }
  // The same for a policy exemption the session's principal holds (EXEMPT ROW / MASKING
  // POLICIES): while the store did not answer this request, no exemption applies
  // (Principal::policy_exemptions_unverified). Empty: it answered, or was not asked.
  void SetPolicyExemptionsUnverified(std::string error) {
    MutexLock lock(principal_mutex_);
    policy_exemptions_unverified_ = std::move(error);
  }
  // The same for the owners of the triggers a statement fires (trigger bodies run as their
  // owner): while the store did not answer this request, no trigger owner's exemption applies
  // in a body. Empty: it answered, or was not asked.
  void SetDefinerExemptionsUnverified(std::string error) {
    MutexLock lock(principal_mutex_);
    definer_exemptions_unverified_ = std::move(error);
  }
  bool definer_exemptions_unverified() const {
    MutexLock lock(principal_mutex_);
    return !definer_exemptions_unverified_.empty();
  }
  // What a statement of this session is told when it asked for SYSTEM ADMIN and does not
  // act as one: the store did not answer, or its user no longer holds it.
  std::string SystemAdminRefusal() const;
  // SET ROLE (empty: all roles). Statements prepared before are checked again.
  void SetActiveRole(std::string role_id, std::string role_name);
  // The SET ROLE role's name, for audit records (empty: all roles).
  std::string active_role_name() const {
    MutexLock lock(principal_mutex_);
    return principal_.active_role_name;
  }
  std::shared_ptr<RbacEngine> engine() const { return engine_.lock(); }

  // The DuckLake calls (function and catalog, folded) that the pre-bind gate checked in the
  // statement a catalog_access principal is running, as that statement names them itself
  // (authz/ducklake_calls.hpp). The plan check refuses any other DuckLake call it finds.
  void SetCheckedDuckLakeCalls(std::set<std::pair<std::string, std::string>> calls) {
    std::lock_guard<std::mutex> lock(ducklake_mutex_);
    ducklake_calls_ = std::move(calls);
  }
  bool DuckLakeCallChecked(const std::string& function, const std::string& catalog) const {
    std::lock_guard<std::mutex> lock(ducklake_mutex_);
    return ducklake_calls_.contains({function, catalog});
  }
  // Those of a statement prepared in SQL (PREPARE name AS ...), for its EXECUTE name.
  void SetPreparedDuckLakeCalls(const std::string& name, std::set<std::pair<std::string, std::string>> calls) {
    std::lock_guard<std::mutex> lock(ducklake_mutex_);
    prepared_ducklake_calls_[name] = std::move(calls);
  }
  std::set<std::pair<std::string, std::string>> PreparedDuckLakeCalls(const std::string& name) const {
    std::lock_guard<std::mutex> lock(ducklake_mutex_);
    auto it = prepared_ducklake_calls_.find(name);
    return it == prepared_ducklake_calls_.end() ? std::set<std::pair<std::string, std::string>>{} : it->second;
  }

  // Hardcharger's own statements on the session connection (metadata queries for
  // the Flight SQL catalog calls, SET handling, ...) are not checked.
  class BypassScope {
   public:
    explicit BypassScope(duckdb::ClientContext& context);
    ~BypassScope();
    BypassScope(const BypassScope&) = delete;
    BypassScope& operator=(const BypassScope&) = delete;

   private:
    duckdb::shared_ptr<RbacSessionState> state_;
  };
  bool bypassed() const { return bypass_depth_.load() > 0; }
  // The administrator's statements, a user's while it acts as System Admin (principal()),
  // and Hardcharger's own.
  bool unchecked() const { return bypassed() || administrator_ || principal().superuser; }

  // Every run of this session's prepared statements is planned and checked again
  // (RebindIfGrantsChanged): all but the administrator's and Hardcharger's own.
  bool RebindsEveryRun() const { return !(bypassed() || administrator_); }

  // The plan-based distributed planner plans a statement as the session's own and runs its
  // stages on every node as the session's principal, where access control applies again.
  // That is the same answer only where nothing of the statement was read with rights or
  // rules other than the caller's own plain ones: no row or masking policy applied (a node
  // would apply it a second time over the stage's SQL, and the stage's SQL would show it),
  // no view read with its owner's rights (the stage's SQL names what the view reads), no
  // trigger body run as its owner. The pre-optimize hook records, for each plan it sees,
  // why not (empty: nothing of that). BeginDistributionCheck() marks it unknown first, so a
  // plan the hook never saw counts as crossing a boundary (fails closed).
  void BeginDistributionCheck();
  void NoteDistributionBoundary(std::string why);
  std::string DistributionBoundary() const;

  // A node's session of a distributed write, opened with a write claim the coordinator signed
  // (engine.cc, WriteClaim): COPY ... TO exactly `path` (one Parquet file, no partitioning,
  // per-thread output, rotation or size split) needs no storage privilege of the caller's
  // until `expires` (seconds since the epoch). Any other path is checked as usual.
  void AllowClaimedWrite(std::string path, int64_t expires);
  bool ClaimedWrite(const std::string& path) const;

  // Called by the pre-optimize hook once a plan passed (or needs no check).
  // `prepare_only`: the plan is a PREPARE (DuckDB 2.x prepares a client-side
  // statement by running one), so its ownership changes wait for a later run.
  void NoteChecked(int64_t snapshot_version, std::vector<PendingOwnership> ownership, bool prepare_only,
                   std::vector<std::string> accesses = {}, std::vector<ranger::AuditEvent> ranger_events = {});

  // What the plan most recently checked was allowed to do ("SELECT on table
  // t (a, b)", ...), for the audit record Hardcharger writes once it is prepared.
  std::vector<std::string> TakeAccesses();

  // Ranger mode: the access decisions of the plan most recently checked (allowed), and the
  // refusal of a statement being refused, for the Ranger audit (the session fills in who and
  // what statement). A refusal is noted before the check throws: nothing else reaches the
  // session's audit from there. Each Take empties its list; NoteChecked drops a refusal left
  // from a check whose error was handled.
  void NoteRangerDenial(ranger::AuditEvent event);
  std::vector<ranger::AuditEvent> TakeRangerEvents();
  std::vector<ranger::AuditEvent> TakeRangerDenials();

  // Ownership changes of the statement most recently prepared without being
  // run (a client-side prepared statement). Hardcharger takes them right after
  // preparing and applies them once the statement has run successfully.
  std::vector<PendingOwnership> TakePreparedOwnership();
  // The CREATE TABLE ... AS statements of what the gate last checked, by their text, for the
  // plan check of one DuckDB sends whole to a remote database (PreOptimize).
  void NoteStatementCtas(std::vector<std::pair<std::string, std::unique_ptr<duckdb::CreateInfo>>> ctas);
  bool HasStatementCtas();
  std::unique_ptr<duckdb::CreateInfo> StatementCtas(const std::string& query);

  // Called by the bind-time hook once a statement with parameters passed.
  void NoteBindChecked();

  bool CanRequestRebind() override { return true; }
  duckdb::RebindQueryInfo OnFinalizePrepare(duckdb::ClientContext& context,
                                            duckdb::PreparedStatementData& prepared,
                                            duckdb::PreparedStatementMode mode) override;
  duckdb::RebindQueryInfo OnRebindPreparedStatement(
      duckdb::ClientContext& context, duckdb::BindPreparedStatementCallbackInfo& info,
      duckdb::RebindQueryInfo current_rebind) override;
  void QueryEnd(duckdb::ClientContext& context,
                duckdb::optional_ptr<duckdb::ErrorData> error) override;
  arrow::Status RecordOwnership(std::vector<PendingOwnership>& changes,
                                std::vector<RecordedOwnership>& undo);
  // Post-execution bookkeeping also serves client-side prepared statements.
  void CompleteOwnership(duckdb::ClientContext& context, const std::vector<PendingOwnership>& changes,
                         const std::vector<RecordedOwnership>& recorded);
  bool updating_metadata() const { return updating_metadata_.load(); }
  void QueryBegin(duckdb::ClientContext& context) override;
  void TransactionBegin(duckdb::MetaTransaction&, duckdb::ClientContext&) override;
  void TransactionCommit(duckdb::MetaTransaction&, duckdb::ClientContext&) override;
  void TransactionRollback(duckdb::MetaTransaction&, duckdb::ClientContext&) override;

 private:
  duckdb::RebindQueryInfo RebindIfGrantsChanged(const duckdb::PreparedStatementData& prepared);
  duckdb::RebindQueryInfo FinalizePrepareLocked(duckdb::PreparedStatementData& prepared,
                                                duckdb::PreparedStatementMode mode, bool& runs_now) HC_REQUIRES(mutex_);

  std::weak_ptr<RbacEngine> engine_;
  const bool administrator_;  // the session signed in as the administrator: never looked up
  mutable std::mutex ducklake_mutex_;
  mutable std::mutex boundary_mutex_;
  std::string distribution_boundary_;
  std::string claimed_write_path_;
  int64_t claimed_write_expires_ = 0;
  std::set<std::pair<std::string, std::string>> ducklake_calls_;
  std::unordered_map<std::string, std::set<std::pair<std::string, std::string>>> prepared_ducklake_calls_;
  mutable Mutex principal_mutex_;
  Principal principal_ HC_GUARDED_BY(principal_mutex_);
  std::string system_admin_unverified_ HC_GUARDED_BY(principal_mutex_);
  std::string policy_exemptions_unverified_ HC_GUARDED_BY(principal_mutex_);
  std::string definer_exemptions_unverified_ HC_GUARDED_BY(principal_mutex_);
  std::atomic<int64_t> persona_version_{0};
  std::atomic<int> bypass_depth_{0};

  Mutex mutex_;
  // Plans checked by the hook that have not reached OnFinalizePrepare yet.
  int checked_pending_ HC_GUARDED_BY(mutex_) = 0;
  // The statement being prepared passed the bind-time check.
  bool bind_checked_pending_ HC_GUARDED_BY(mutex_) = false;
  int64_t last_checked_version_ HC_GUARDED_BY(mutex_) = 0;
  int64_t last_checked_persona_ HC_GUARDED_BY(mutex_) = 0;
  // Ownership changes of the plan just checked, until OnFinalizePrepare files
  // them under "runs now" (pending_ownership_) or "prepared" (prepared_ownership_).
  std::vector<PendingOwnership> planned_ownership_ HC_GUARDED_BY(mutex_);
  bool planned_prepare_only_ HC_GUARDED_BY(mutex_) = false;
  std::vector<PendingOwnership> prepared_ownership_ HC_GUARDED_BY(mutex_);
  std::vector<std::pair<std::string, std::unique_ptr<duckdb::CreateInfo>>> statement_ctas_ HC_GUARDED_BY(mutex_);
  std::vector<std::string> last_accesses_ HC_GUARDED_BY(mutex_);
  std::vector<ranger::AuditEvent> last_ranger_events_ HC_GUARDED_BY(mutex_);
  std::vector<ranger::AuditEvent> ranger_denials_ HC_GUARDED_BY(mutex_);
  std::vector<PendingOwnership> pending_ownership_ HC_GUARDED_BY(mutex_);
  // Owners recorded for the statement now running, before it ran (undone if it fails).
  std::vector<RecordedOwnership> recorded_ownership_ HC_GUARDED_BY(mutex_);
  // Drops are committed with an explicit DuckDB transaction, never on a rolled-back
  // statement. Renames keep the source protected until commit; rollback removes
  // only the destination's preinstalled records.
  std::atomic<bool> updating_metadata_{false};
  // The session's own thread's (DuckDB's transaction callbacks), so not under mutex_.
  std::vector<PendingOwnership> transaction_ownership_;
  std::vector<RecordedOwnership> transaction_recorded_;
  // This session among the names whose records moved (RbacEngine::NameReader).
  const std::shared_ptr<RbacEngine::NameReader> name_reader_;
};

// The system privilege that lets a store user past the admin command gate for
// one of its categories ("ATTACH", "read_csv() (files and URLs)", ...), if any.
// Categories with none (query(), passthrough SQL, grammar settings, ...) stay
// the administrator's.
std::optional<SystemPrivilege> SystemPrivilegeForGatedCategory(const std::string& category);

// Is the table function one anyone may call under access control (it reads no table
// and no file)? `name_lower`: the function's name, lower case.
bool IsAllowedTableFunction(const std::string& name_lower);

// Finish successful object lifetime changes. Failed cleanup is logged; new objects
// must clear stale access records before they can reuse a name. Rename destinations
// already have their protections before execution, so cleanup removes only the source.
void ApplyOwnership(RbacEngine& engine, const Principal& principal,
                    const std::vector<PendingOwnership>& changes);

// Before a statement runs: records the owner of each object it creates (marking those
// changes recorded, and adding to `undo` what each replaced), so that a statement whose
// owner can't be recorded (the store doesn't answer) never creates an object without one.
// Fails with the store's error, having undone what it recorded.
// `dropped_here`: what this session's open transaction dropped on this server (its records are
// forgotten at the commit): a name in it is this server's to reuse, not another server's.
// `reader`: the session, among the names whose records moved: each name is noted as changed
// by its transaction before its records are written (RbacEngine::BeginNameChange).
arrow::Status RecordCreatedOwners(RbacEngine& engine, const Principal& principal,
                                  std::vector<PendingOwnership>& changes, std::vector<RecordedOwnership>& undo,
                                  const std::vector<PendingOwnership>* dropped_here = nullptr,
                                  const std::shared_ptr<RbacEngine::NameReader>& reader = nullptr);

// The statement failed: puts back what RecordCreatedOwners replaced (best effort, logged).
void UndoRecordedOwners(RbacEngine& engine, const std::vector<RecordedOwnership>& undo);

// On a "readonly" principal's session (read_only.cc): the refusal of anything that changes
// state ("User '<user>' has a readonly session and cannot run statements that modify
// state."); nullopt on any other session. For writes DuckDB's own analysis does not see
// (DuckLake's maintenance functions in FROM).
std::optional<std::string> ReadOnlyRefusal(duckdb::ClientContext& context);

// Install the pre-optimize hook on a database configuration (once, before the
// database is opened).
void RegisterRbacEnforcement(duckdb::DBConfig& config);

// The plan-based distributed planner's question about the statement it plans on `context`
// (RbacSessionState::DistributionBoundary): asked with BeginDistributionCheck() before the
// plan is made and DistributionBoundaryAfterPlanning() after it; empty when nothing of it was
// read with rights or rules other than the caller's own. A connection under no access
// control: always empty.
void BeginDistributionCheck(duckdb::ClientContext& context);
// RbacSessionState::AllowClaimedWrite on the session `context` belongs to (false: no access control there).
bool AllowClaimedWrite(duckdb::ClientContext& context, const std::string& path, int64_t expires);
// Whether that session holds an unexpired claim on exactly `path`.
bool HoldsClaimedWrite(duckdb::ClientContext& context, const std::string& path);
std::string DistributionBoundaryAfterPlanning(duckdb::ClientContext& context);

// Give a session connection its principal. Every client session connection on
// an access-control server gets one; a connection without it is Hardcharger's own.
duckdb::shared_ptr<RbacSessionState> AttachRbacSession(duckdb::ClientContext& context,
                                                       std::shared_ptr<RbacEngine> engine, Principal principal);

}  // namespace hardcharger::authz
