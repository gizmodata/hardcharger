// Persistent store for users, roles, memberships, grants and owners.
//
// The store lives in PostgreSQL, so every replica of a cluster reads the same
// grants, or, for development and a server that will only ever run as one replica,
// in a DuckDB file. It is reached through a PRIVATE in-process DuckDB instance
// (separate from the one serving clients) that attaches the store database: no client
// session can see or query it. A DuckDB file is also kept out of reach of the serving
// instance's SQL (file_path(); see PrivateFiles in guards.hpp), as DuckDB's file lock
// does not stop the same process from opening it a second time. Unit tests use an
// in-memory store.
//
// Every mutation runs in one store transaction that first bumps a data version
// row, which serializes writers across replicas; readers poll that version to
// know when to reload.
//
// Every store round trip is bounded (StoreOptions::timeout): a store that stops answering
// (PostgreSQL paused, overloaded, or unreachable without a reset) fails the call with
// "access control store unavailable: timed out after N s" instead of holding it. Callers
// take turns at the store's one connection in the order they asked; one that waits its turn
// gives up only when a store statement has been outstanding for the timeout, never because
// the line ahead of it is long (many sessions creating tables at once). The store's errors
// never carry its connection string's credentials.

#pragma once

#include <arrow/result.h>
#include <arrow/status.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "authz/login_events.hpp"
#include "authz/model.hpp"
#include "thread_annotations.hpp"

namespace duckdb {
class DuckDB;
class Connection;
}  // namespace duckdb

namespace hardcharger::authz {

// The keys to reread from canonical store rows, grouped by table. A whole group is
// invalidated for a cascading deletion when the constituent keys are not known.
struct StoreChanges {
  std::map<std::string, std::set<std::string>> groups;
  void Key(const char* group, const std::string& key);
  void All(const char* group);
  std::string Encode() const;
  bool Append(const std::string& encoded);
};

class StoreTransaction;
class StoreLink;
class RbacStore;

// A caller's turn at the store's connection (RbacStore::Lock); ends with this object.
class StoreTurn {
 public:
  StoreTurn() = default;
  ~StoreTurn();
  StoreTurn(const StoreTurn&) = delete;
  StoreTurn& operator=(const StoreTurn&) = delete;

 private:
  RbacStore* store_ = nullptr;
  friend class RbacStore;
};

struct StoreOptions {
  // A PostgreSQL connection string or URI ("postgresql://...", "postgres://...", or libpq
  // "host=... dbname=..."), a DuckDB file ("duckdb:<path>", or a path ending in .duckdb),
  // or "memory" for an in-process store (tests).
  std::string uri;
  // The longest one store round trip may take (rbac_store_timeout_seconds). For
  // PostgreSQL it also sets libpq's connect_timeout, TCP keepalives, tcp_user_timeout and
  // the session's statement_timeout, each unless the connection string sets it.
  std::chrono::milliseconds timeout{10000};
  // How long Open() keeps trying while the store can't be reached yet
  // (rbac_store_startup_timeout_seconds): attempts 0.5 s, 1 s, 2 s, ... (at most 10 s) apart,
  // each logged. Only errors that waiting can fix are retried (StoreOpenIsRetryable). 0: one
  // attempt. Nothing after Open() retries: statements fail after `timeout`.
  std::chrono::milliseconds startup_timeout{0};
  // This server's cluster (cluster_id), or empty. The store records the first cluster
  // that opens it and refuses another one, unless `shared`.
  std::string cluster_id;
  bool shared = false;  // rbac_store_shared: several clusters share users, roles and grants
  // This server as a holder of per-server names (Snapshot::holders, Snapshot::local_holder).
  std::string holder = "local";
  // This process (ServerState::local_instance): tells this server's holder row from another
  // process's under the same holder id.
  std::string instance;
  // A cluster node whose membership is this store (ServerState::cluster_mode).
  bool cluster_mode = false;
  // Open for reading only (hardcharger-server --verify-credentials): the store is attached
  // read-only, its schema is neither created nor upgraded (a store without one is refused
  // as not initialized), it is not claimed for cluster_id (another cluster's store is still
  // refused), and every write fails.
  bool read_only = false;
  // With read_only: sign-in records (AppendLoginEvents) are still written, so a failed
  // check counts toward the login guard's limits as one on the server does. Nothing else is.
  bool record_sign_ins = false;
};

// The text "access control store unavailable" every error of an unreachable or hung
// store carries.
inline constexpr const char* kStoreUnavailable = "access control store unavailable";

// Whether `status` says the store did not answer (timed out or unreachable), as opposed
// to refusing a statement.
bool IsStoreUnavailable(const arrow::Status& status);

// Whether a failure to open the store may go away by itself, so opening it again later can
// work: the store unreachable or timing out, PostgreSQL starting up, shutting down or in
// recovery, too many connections. Never an authentication failure, a missing database or
// role, a refused pg_hba entry, a store that isn't initialized, or any other error.
bool StoreOpenIsRetryable(const arrow::Status& status);

// A PostgreSQL store's connection string as the store connects with it: with libpq's
// connect_timeout, keepalives, tcp_user_timeout and statement_timeout (from `timeout`)
// added, each unless `uri` sets it. (Exposed for the unit tests.)
// Does this error say the store has no table of sign-in records (a store a server older than
// 2.14 created, opened read-only: it keeps none, so there is nothing to record or take turns on)?
bool IsMissingSignInRecords(const std::string& message);

std::string StoreConnectionWithTimeouts(const std::string& uri, std::chrono::milliseconds timeout);

class RbacStore {
 public:
  static arrow::Result<std::unique_ptr<RbacStore>> Open(const StoreOptions& options);
  static arrow::Result<std::unique_ptr<RbacStore>> Open(const std::string& uri) {
    StoreOptions options;
    options.uri = uri;
    return Open(options);
  }

  // The file a DuckDB store URI names, as given (empty: not a DuckDB store).
  static std::string DuckDBFile(const std::string& uri);
  ~RbacStore();

  // Read a consistent snapshot, reusing committed rows while the change history covers them.
  arrow::Result<std::shared_ptr<const Snapshot>> Load();

  // The store's data version (cheap; replicas poll it).
  arrow::Result<int64_t> CurrentVersion();
  // The store format this server keeps the store in (meta.schema_version once it opened).
  static std::string FormatVersion();

  // Run `fn` in one store transaction. The data version is bumped first (so
  // concurrent writers on any replica serialize), `fn` receives a snapshot read
  // inside the transaction and a handle to write with. Commits when `fn`
  // returns OK; rolls back otherwise. A serialization conflict with another
  // replica is retried.
  arrow::Status Mutate(const std::function<arrow::Status(StoreTransaction&, const Snapshot&)>& fn);

  // A write that needs nothing read first (an object's owner record): as Mutate, without
  // reading the whole store inside the transaction. Returns the data version it committed,
  // so the caller can apply the change to the snapshot it holds when that was the version
  // before.
  arrow::Result<int64_t> Write(const std::function<arrow::Status(StoreTransaction&)>& fn);

  // Sign-in records (login_events.hpp). They are not access-control data: writing them
  // neither bumps the data version nor makes replicas reload, and a store a server older
  // than 2.14 created has no table for them until a 2.14 server opens it (reads then return
  // nothing, and writes fail).
  arrow::Status AppendLoginEvents(const std::vector<LoginEventRecord>& events);
  // This server (StoreOptions::holder, as process StoreOptions::instance) starts: a versioned
  // write, so every other server reloads and sees it (Snapshot::SharedMode). When another
  // process said it runs under the same holder id within Snapshot::kHolderLeaseMs, waits that
  // long for it to say so again: a crashed predecessor doesn't (the row is taken over); a live
  // one does, and the start is refused (two servers with one identity: a copied database
  // file, one cluster node name twice).
  arrow::Status RegisterHolder();
  // This server still runs (every Snapshot::kHolderBeatMs; no version bump): the beat, then the
  // registry as it stands. A beat that finds the row taken by another process marks the
  // identity lost (ServerState::identity_lost) for good.
  arrow::Result<std::shared_ptr<const ServerState>> BeatHolder();
  // This server stops cleanly (versioned): it holds the names of its in-memory objects no more.
  arrow::Status StopHolder();
  // The servers on record now (no write): RbacEngine::CheckSharedCreate.
  arrow::Result<std::shared_ptr<const ServerState>> ReadServers();
  bool identity_lost() const { return identity_lost_.load(); }
  // Snapshot::ConflictHere for every snapshot loaded from now on.
  void SetLocalConflicts(std::set<std::string> conflicts) {
    std::lock_guard<std::mutex> lock(conflicts_mutex_);
    conflicts_ = std::make_shared<const std::set<std::string>>(std::move(conflicts));
  }
  const std::shared_ptr<PendingAttachments>& pending_attachments() const { return pending_attachments_; }
  // Every record at or after `since_ms`, oldest first.
  arrow::Result<std::vector<LoginEventRecord>> LoginEventsSince(int64_t since_ms);
  // Drops failure and clear records before `failures_before_ms`, success records before
  // `successes_before_ms`, and every success record of a (user, address) with a later one.
  arrow::Status PruneLoginEvents(int64_t failures_before_ms, int64_t successes_before_ms);
  // A lock row among the sign-in records (kind "lock", event_id `key`, origin `holder`),
  // taken in one store transaction: true when this call took it, false when another holder
  // has it (one older than `stale_before_ms` is taken over: its holder died). Servers ignore
  // such rows (no user key). --verify-credentials takes one per user and per client address
  // around each password check, so concurrent verifiers check one at a time and each sees the
  // failures recorded before it.
  arrow::Result<bool> TakeLoginLock(const std::string& key, const std::string& holder, int64_t now_ms,
                                    int64_t stale_before_ms);
  arrow::Status ReleaseLoginLock(const std::string& key, const std::string& holder);
  arrow::Status ReleaseLoginLockRow(const std::string& key, const std::string& holder);

  const std::string& description() const { return description_; }
  // A DuckDB store's file, absolute; empty for any other store.
  const std::string& file_path() const { return file_path_; }
  // The cluster the store belongs to (its first cluster_id), or empty.
  const std::string& cluster_id() const { return cluster_id_; }
  // Whether other servers may read and write this store too: a PostgreSQL store (the
  // replicas of a cluster, the nodes of a distributed one). A DuckDB file or memory store
  // is this server's alone.
  bool shared_by_servers() const { return !connect_uri_.empty(); }
  std::chrono::milliseconds timeout() const { return options_.timeout; }
  bool read_only() const { return options_.read_only; }

  // `text` without this store's connection string or any credential it may quote.
  std::string Redact(const std::string& text) const;

 private:
  RbacStore() = default;
  arrow::Status OpenStore();
  arrow::Status InitializeSchema();
  arrow::Status UpgradeUserColumns();
  // Read-only: the schema must already be there (and not be newer than this server's).
  arrow::Result<std::string> ReadSchemaVersion();
  arrow::Status CheckOwnership();
  // Whether the SYSTEM ADMIN grants can be read (a store an earlier version made, opened
  // read-only, has none; a damaged table is reported in the log). Never fails for that.
  arrow::Status ProbeSystemAdmins();
  void CheckpointFile();
  arrow::Result<int64_t> VersionLocked();
  arrow::Result<std::shared_ptr<const Snapshot>> CommittedLocked(int64_t version);
  arrow::Result<std::shared_ptr<const Snapshot>> LoadLocked(int64_t version, const Snapshot* base,
                                                            const StoreChanges& changes);
  // Accessed only while holding a StoreTurn. An uncommitted snapshot never goes here.
  std::shared_ptr<const Snapshot> cached_;
  // One store transaction: BEGIN, the data version bumped (and read into `version`, when
  // given), `body`, COMMIT; a conflict with another replica is retried.
  arrow::Status Transact(const std::function<arrow::Status(StoreTransaction&)>& body, int64_t* version);
  // Waits for the caller's turn at the store's connection. Turns are given in the order
  // callers asked (a mutex lets a caller barge ahead, so with many waiting one could wait
  // past the timeout while the store answered everyone else). Gives up, saying the store is
  // unavailable, once a store statement has been outstanding for the timeout: it hangs.
  arrow::Status Lock(StoreTurn& turn);
  void Unlock();
  arrow::Status Redacted(const arrow::Status& status) const;
  template <typename T>
  arrow::Result<T> Redacted(arrow::Result<T> result) const {
    if (result.ok()) return result;
    return Redacted(result.status());
  }

  StoreOptions options_;
  std::atomic<bool> identity_lost_{false};
  // The registry read into a ServerState (in a transaction or not).
  arrow::Result<std::shared_ptr<const ServerState>> ReadServerState(StoreLink& conn);
  std::mutex conflicts_mutex_;
  std::shared_ptr<PendingAttachments> pending_attachments_ = std::make_shared<PendingAttachments>();
  std::shared_ptr<const std::set<std::string>> conflicts_;
  std::string connect_uri_;  // options_.uri with the timeouts libpq takes added
  std::shared_ptr<StoreLink> link_;
  // Turns at link_ (Lock): tickets in the order asked, the one being served, and tickets
  // whose callers gave up waiting.
  Mutex turn_mutex_;
  std::condition_variable turn_cv_;
  uint64_t next_ticket_ HC_GUARDED_BY(turn_mutex_) = 0;
  uint64_t serving_ HC_GUARDED_BY(turn_mutex_) = 0;
  std::set<uint64_t> abandoned_ HC_GUARDED_BY(turn_mutex_);
  std::string description_;  // for logs; never contains credentials
  std::string secret_dir_;   // the private instance's (empty) secret directory
  std::string file_path_;    // a DuckDB store's file
  std::string cluster_id_;
  // Whether the store's SYSTEM ADMIN table was there, in this server's shape, when the
  // store was opened (ProbeSystemAdmins). Not: it is neither read nor written.
  bool system_admins_readable_ = false;
  // Attaches the store for writing, once, in a read-only opening that records sign-ins.
  arrow::Status EnableSignInWrites();
  bool sign_ins_writable_ = false;
  // A read-only opening that records sign-ins holds a DuckDB file for writing (one at a time).
  bool exclusive_file_ = false;  // read_only + record_sign_ins: attached for writing since a record

  friend class StoreTransaction;
  friend class StoreTurn;
};

// Writes inside RbacStore::Mutate. Only valid inside the callback.
class StoreTransaction {
 public:
  arrow::Status InsertUser(const UserRecord& user);
  arrow::Status LinkIdentity(const std::string& user_id, const ProviderIdentity& identity);
  arrow::Status UnlinkIdentity(const std::string& user_id);
  arrow::Status UpdateUser(const UserRecord& user);
  arrow::Status DeleteUser(const std::string& user_id);
  arrow::Status InsertRole(const RoleRecord& role);
  arrow::Status DeleteRole(const std::string& role_id);
  arrow::Status InsertMembership(const MembershipRecord& membership);
  arrow::Status DeleteMembership(PrincipalKind member_kind, const std::string& member_id,
                                 const std::string& role_id);
  arrow::Status InsertGrant(const ObjectGrantRecord& grant);
  arrow::Status UpdateGrant(const ObjectGrantRecord& grant);
  arrow::Status DeleteGrant(const std::string& grant_id);
  arrow::Status UpsertOwner(const OwnerRecord& owner);
  // nullopt removes the attribute.
  arrow::Status SetUserAttribute(const std::string& user_id, const std::string& attribute,
                                 const std::optional<std::string>& value);
  // When the user's password was last set (ms since the epoch); nullopt forgets it.
  arrow::Status SetPasswordChangedAt(const std::string& user_id, std::optional<int64_t> at_ms);
  arrow::Status UpsertTenant(const TenantRecord& tenant);
  // Also forgets the tenant's catalog and principal assignments.
  arrow::Status DeleteTenant(const std::string& tenant_id);
  // An empty tenant_id removes the assignment.
  arrow::Status SetPrincipalTenant(PrincipalKind kind, const std::string& id,
                                   const std::string& tenant_id);
  arrow::Status SetCatalogTenant(const std::string& catalog, const std::string& tenant_id);
  arrow::Status InsertGroupMapping(const GroupMappingRecord& mapping);
  arrow::Status InsertScopedToken(const ScopedTokenRecord& token);
  arrow::Status DeleteScopedToken(const std::string& token_id);
  arrow::Status DeleteGroupMapping(const std::string& mapping_id);
  arrow::Status UpsertRowPolicy(const RowPolicyRecord& policy);
  arrow::Status DeleteRowPolicy(const std::string& policy_id);
  arrow::Status UpsertMaskingPolicy(const MaskingPolicyRecord& policy);
  // Also removes the policy's column bindings.
  arrow::Status DeleteMaskingPolicy(const std::string& policy_id);
  arrow::Status SetMaskBinding(const MaskBindingRecord& binding, bool remove);
  // One record per (role, privilege, grantor).
  arrow::Status UpsertSystemPrivilege(const SystemPrivilegeRecord& record);
  arrow::Status DeleteSystemPrivilege(const SystemPrivilegeRecord& record);
  // One record per user or role (SYSTEM ADMIN has no options to tell records apart).
  // The user's temporary-password record (PasswordResetRecord); nullopt removes it.
  arrow::Status SetPasswordReset(const std::string& user_id, const std::optional<PasswordResetRecord>& record);
  arrow::Status UpsertSystemAdmin(const SystemAdminRecord& record);
  arrow::Status DeleteSystemAdmin(PrincipalKind kind, const std::string& principal_id);
  arrow::Status DeleteOwner(const ObjectPath& object, ObjectType type);
  // Snapshot::holders: `server` holds (or no longer holds) an object of the name; or nobody.
  arrow::Status AddHolder(const ObjectPath& object, ObjectType type, const std::string& server);
  arrow::Status RemoveHolder(const ObjectPath& object, ObjectType type, const std::string& server);
  arrow::Status ForgetHolders(const ObjectPath& object, ObjectType type);
  // Many at once, a few statements in all (RbacEngine::ReconcileHeldNames): System owner
  // records for `owned` (none of which has a record), and `server` as a holder of `held`
  // (none of which it holds yet); and `server` no longer holding `released`.
  arrow::Status AdoptNames(const std::vector<std::pair<ObjectPath, ObjectType>>& owned,
                           const std::vector<std::pair<ObjectPath, ObjectType>>& held, const std::string& server);
  arrow::Status ReleaseHolders(const std::vector<std::pair<ObjectPath, ObjectType>>& released,
                               const std::string& server);
  // What the store has now for these keys (OwnerKey): whether each has an owner record, its
  // kind, and its holders. A few statements, whatever the number of keys.
  struct NameState {
    bool owned = false;
    OwnerKind owner_kind = OwnerKind::kSystem;
    std::set<std::string> holders;
  };
  arrow::Result<std::map<std::string, NameState>> ReadNameState(const std::vector<std::string>& keys);

  // A fresh random id (UUID v4 text).
  static std::string NewId();

  // The store as this transaction sees it, its own writes included.
  arrow::Result<std::shared_ptr<const Snapshot>> Reload();

 private:
  StoreTransaction(RbacStore& store, StoreLink& conn, int64_t version)
      : store_(store), conn_(conn), version_(version) {}
  RbacStore& store_;
  StoreLink& conn_;
  int64_t version_;
  StoreChanges changes_;
  std::shared_ptr<const Snapshot> before_;
  friend class RbacStore;
};

}  // namespace hardcharger::authz
