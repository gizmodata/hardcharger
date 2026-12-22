// The access-control engine: runs CREATE USER / ROLE, GRANT, REVOKE, ... against
// the store, keeps the current snapshot (reloading when another replica changes
// the store), authenticates store users, and answers authorization questions.

#pragma once

#include <arrow/result.h>
#include <arrow/status.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "authz/ddl.hpp"
#include "authz/model.hpp"
#include "authz/opa.hpp"
#include "authz/password.hpp"
#include "authz/ranger/client.hpp"
#include "authz/store.hpp"
#include "thread_annotations.hpp"

namespace hardcharger::authz {

// Records displaced by DDL, retained until its transaction commits. Rollback can
// restore the original object's protections when a name was dropped and reused.
struct ObjectAccessRecords {
  std::vector<ObjectGrantRecord> grants;
  std::vector<OwnerRecord> owners;
  std::vector<RowPolicyRecord> policies;
  std::vector<MaskBindingRecord> masks;
  std::vector<NameHolders> holders;  // only when a leftover name was freed (RbacEngine::ClaimPerServerName)
};

// A table or view as the engine (DuckDB) resolved it.
struct ResolvedObject {
  ObjectPath path;
  ObjectType type = ObjectType::kTable;
  std::vector<std::string> columns;
  std::string definition_hash;  // views: see OwnerRecord::definition_hash
};

// Resolves names in GRANT / REVOKE / ALTER ... OWNER TO the way the caller's
// session would, so a grant names exactly the object a query would read.
class ObjectResolver {
 public:
  virtual ~ObjectResolver() = default;
  // A stale owner can be removed only when absence is certain in an attached
  // catalog. nullopt means unavailable/unknown, including detached catalogs.
  virtual std::optional<bool> ObjectExists(const ObjectPath&, ObjectType) { return std::nullopt; }
  virtual arrow::Result<ResolvedObject> ResolveObject(const QualifiedName& name) = 0;
  // A sequence, found as nextval('name') would find it.
  virtual arrow::Result<ObjectPath> ResolveSequence(const QualifiedName& name) {
    return arrow::Status::Invalid("sequence " + name.ToString() + " cannot be found here");
  }
  // catalog.schema[.sub...] or schema (in the session's catalog)
  virtual arrow::Result<ObjectPath> ResolveSchema(const QualifiedName& name) = 0;
  // A table function, for GRANT EXECUTE: its name in lower case, in no catalog. Granting
  // one that doesn't exist, that every user may call already, that the storage
  // privileges check, or that stays the administrator's is refused; a REVOKE names any.
  virtual arrow::Result<ObjectPath> ResolveTableFunction(const QualifiedName& name, bool granting) {
    (void)granting;
    return arrow::Status::Invalid("table function " + name.ToString() + " cannot be found here");
  }
  virtual arrow::Result<std::string> ResolveCatalog(const std::string& name) = 0;

  // Policy SQL tried against the real table before it is stored (a dry-run
  // bind). The defaults accept; Hardcharger's DuckDB resolver checks.
  virtual arrow::Status CheckRowPredicate(const ResolvedObject& /*table*/,
                                          const std::string& /*predicate*/) {
    return arrow::Status::OK();
  }
  virtual arrow::Status CheckMaskingPolicy(const MaskingPolicyRecord& /*policy*/) {
    return arrow::Status::OK();
  }
  virtual arrow::Status CheckMaskBinding(const ResolvedObject& /*table*/, const std::string& /*column*/,
                                         const MaskingPolicyRecord& /*policy*/) {
    return arrow::Status::OK();
  }
};

// The result of an access-control statement, returned to the client as a table.
struct CommandResult {
  std::vector<std::string> column_names;
  std::vector<std::vector<std::string>> rows;
  // Users whose sessions must end now (ALTER USER ... DISABLE, DROP USER).
  std::vector<std::string> terminate_user_ids;
  // SET ROLE: the session's new active role (empty: all roles).
  std::optional<std::string> active_role_id;
  // CREATE SCOPED TOKEN: the token to sign and hand back (a "token" column).
  struct MintedToken {
    std::string token_id;
    std::string user_name;
    int64_t expires_at = 0;
  };
  std::optional<MintedToken> minted;
};

class RbacEngine {
 public:
  struct Options {
    std::string store_uri;
    int password_iterations = kDefaultPasswordIterations;
    // How often to look for changes made by other replicas. 0 disables polling.
    std::chrono::milliseconds poll_interval{1000};
    // The server administrator's user name, which no store user may take.
    std::string administrator_name;
    // Client certificate identities that sign in as the administrator (mtls_admin_identities),
    // which no store user may take either.
    std::vector<std::string> certificate_administrators;
    // An external policy service (Open Policy Agent decision URL) asked after
    // Hardcharger's own check; empty: none.
    std::string policy_service_url;
    std::chrono::milliseconds policy_service_timeout{2000};
    // The longest one store round trip may take (rbac_store_timeout_seconds).
    std::chrono::milliseconds store_timeout{10000};
    // How long opening the store is retried at startup (StoreOptions::startup_timeout).
    std::chrono::seconds store_startup_timeout{0};
    // This server's cluster_id, which the store must belong to unless store_shared.
    std::string cluster_id;
    bool store_shared = false;
    // This server as a holder of per-server names (Snapshot::holders); empty: "local".
    std::string server_holder;
    bool cluster_mode = false;  // a cluster node whose membership is the store (ServerState::cluster_mode)
    // How old the snapshot may grow while the store does not answer before store users
    // are refused (rbac_max_snapshot_age_seconds); 0: no limit.
    std::chrono::seconds max_snapshot_age{0};
    // The store opened read-only (StoreOptions::read_only), with no poller: for a one-shot
    // check of credentials. ProvisionUser then decides as it would, without creating the user.
    bool read_only = false;
    // With read_only: sign-in records are still written (StoreOptions::record_sign_ins).
    bool record_sign_ins = false;
    // What CREATE USER and ALTER USER ... WITH PASSWORD accept.
    PasswordPolicy password_policy;
    // Apache Ranger decides data access (rbac_ranger_url): when set, its policies replace the
    // store's grants, row policies and masks, and statements that would change those here are
    // refused. Unset: the store decides, as without Ranger.
    struct Ranger {
      ranger::ClientOptions client;  // its validator is the engine's (policy SQL as here)
      // rbac_ranger_max_policy_age_seconds: how long store users are served from the last
      // policies while Ranger Admin does not answer (0: for as long as it takes).
      std::chrono::seconds max_policy_age{0};
      bool native_roles_as_ranger_roles = false;
    };
    std::optional<Ranger> ranger;
  };

  static arrow::Result<std::shared_ptr<RbacEngine>> Create(const Options& options);
  ~RbacEngine();

  // Stops the store poller and joins it (idempotent; the destructor calls it too). The
  // server calls it on its way out, before DuckDB goes away: something may still hold the
  // engine then (a session's connection state), and a poll running past main() would
  // query a DuckDB whose statics the process has freed.
  void Stop();

  RbacEngine(const RbacEngine&) = delete;
  RbacEngine& operator=(const RbacEngine&) = delete;

  // The external policy service, or null.
  const PolicyService* policy_service() const { return policy_service_.get(); }

  // Ranger mode: the client downloading its policies, or null when the store decides.
  const ranger::RangerPolicyClient* ranger_client() const { return ranger_client_.get(); }

  // The snapshot every check reads. Never null.
  std::shared_ptr<const Snapshot> snapshot() const;
  // The store's data version, read now (a round trip).
  arrow::Result<int64_t> StoreDataVersion() const;

  // Reload when the store's version moved (another replica wrote).
  arrow::Status Refresh();

  // `notes`, when given, receives audit fields of an account change (CREATE / ALTER / DROP
  // USER, CREATE / DROP ROLE, a membership, an account privilege): what authorized it
  // (authorized_by) and the sanitized state before and after (AccountChangeValues). Never a
  // password, a hash or a token.
  using AuditNotes = std::vector<std::pair<std::string, std::string>>;
  arrow::Result<CommandResult> Execute(const RbacCommand& command, const Principal& actor,
                                       ObjectResolver& resolver, AuditNotes* notes = nullptr);

  // Password login for a store user. Returns the principal on success; any
  // failure (unknown user, wrong password, disabled) is the same error.
  arrow::Result<Principal> AuthenticatePassword(const std::string& user_name,
                                                const std::string& password) const;

  // The principal for a user identified by a token. Fails unless the user
  // exists in the store and is enabled.
  arrow::Result<Principal> PrincipalForUser(const std::string& user_name) const;

  // A first sign-in's user (token_auto_provision_users): creates the user, with no
  // password, no grants and `attributes`, when the store has none of that name, then
  // returns its principal as PrincipalForUser does (a disabled user stays disabled).
  // `created`: whether this call created it. The same user's first sign-ins on several
  // replicas at once all succeed: the store serializes them, and the later ones find it.
  arrow::Result<Principal> ProvisionUser(const std::string& user_name,
                                         const std::map<std::string, std::string>& attributes,
                                         const ProviderIdentity& identity, bool* created);

  // Bind the first verified SSO identity to this existing user. Returns true for the
  // transaction that linked it, false if another sign-in already linked the same pair.
  arrow::Result<bool> LinkOnSignIn(const std::string& user_id, const ProviderIdentity& identity);

  // Is the principal still allowed to run anything (exists, enabled)?
  bool IsActive(const Principal& principal) const;

  // Ownership bookkeeping for objects created / dropped through Hardcharger.
  arrow::Status RecordOwner(const ObjectPath& object, ObjectType type, const Principal& owner,
                            const std::string& definition_hash = "");
  arrow::Status ForgetOwner(const ObjectPath& object, ObjectType type = ObjectType::kTable);
  // Object lifetime changes include grants and policy bindings, not just ownership.
  // A schema includes its descendants; a table includes its trigger owner records.
  arrow::Status ForgetObject(const ObjectPath& object, ObjectType type, ObjectAccessRecords* previous = nullptr);
  // A schema's records, and those of what is in it, except the objects in it another
  // principal than `actor` owns (their owner, grants, policies and triggers stay): a schema
  // dropped by its owner who is not the administrator, on a store servers share.
  // Whether `actor` may forget, move or rewrite a name's records: the administrator, the
  // records' owner (a user, or a role the user holds), or anyone when nobody owns them.
  bool MayChangeNameRecords(const Principal& actor, const ObjectPath& object, ObjectType type) const;
  // The refusal for a statement that would take a name whose records another principal owns.
  std::string NameHeldMessage(const ObjectPath& object, ObjectType type) const;
  // On a store servers share: each of these schemas, tables and views (of catalogs each server
  // holds its own copy of) that has no owner on record becomes the administrator's. They were
  // made outside access control (init SQL, an attached file's own objects): without an owner,
  // a user could claim the name from a server that lacks it and own this server's object. A
  // view's record carries no definition hash, so it still reads with each reader's own rights
  // (only a record of the view's own body makes it read with its owner's).
  // On a store servers share, the holders registry (Snapshot::holders) for this server's
  // own objects of catalogs each server holds its own copy of (`objects`: every schema, table
  // and view there). Each one:
  //  - with no owner on record becomes the administrator's (made outside access control:
  //    init SQL, an attached file's objects), and this server holds it;
  //  - the administrator's, or recorded before the store kept holders: this server holds it;
  //  - another principal's that this server doesn't hold on record: a conflict (that
  //    principal made the name on another server first). Logged as an error and listed by
  //    SHOW NAME HOLDERS; the records don't apply here (Snapshot::Check), nothing is taken.
  // `startup`: also stop holding names of those kinds this server no longer has (nothing
  // else runs statements yet). A view's record carries no definition hash, so it reads with
  // each reader's own rights.
  // An object this server has, and the holder of its name ("" for this server: CatalogHolder).
  struct HeldObject {
    ObjectPath object;
    ObjectType type = ObjectType::kTable;
    std::string here;
  };
  // Every object of `listed` catalogs; `unlisted`: catalogs that could not be listed ("*":
  // none could), whose names count as conflicts here and are never released.
  arrow::Status ReconcileHeldNames(const std::vector<HeldObject>& objects, const std::set<std::string>& listed,
                                   const std::set<std::string>& unlisted, bool startup);
  // This server's object of a per-server name on a shared store: hold it (true when this
  // server did not hold it before), or no longer hold it.
  // What a catalog is (ClassifyCatalog) and who holds its names (CatalogHolder; "" for this
  // server), as the plan check or the listing last saw it.
  struct CatalogInfo {
    CatalogClass cls = CatalogClass::kLocal;
    std::string type;
    std::string holder;
  };
  void NoteCatalog(const std::string& catalog, CatalogInfo info);
  const std::shared_ptr<PendingAttachments>& pending_attachments() const { return store_->pending_attachments(); }
  // This server's conflicts (Snapshot::ConflictHere), now and in every later snapshot.
  void ApplyConflicts(std::set<std::string> keys);
  // Rule for users' objects while several servers share the store (UsersCreateInSharedMode):
  // refused (a "Hardcharger blocked" status) when `object` may not be made in its catalog now.
  // A snapshot that says this server is alone is not trusted: the servers on record are read
  // again (a server that just started).
  arrow::Status CheckSharedCreate(const ObjectPath& object, ObjectType type, const Principal& actor);
  // `snap` with the servers on record now when it says this server is alone on a store other
  // servers may share (a statement that creates something: its plan check).
  arrow::Result<std::shared_ptr<const Snapshot>> WithServersNow(std::shared_ptr<const Snapshot> snap);
  // The holder of names in `catalog` on this server: the catalog's own (a shared database),
  // else this server (Snapshot::local_holder).
  std::string HolderHere(const Snapshot& snap, const std::string& catalog) const;
  std::optional<CatalogInfo> CatalogInfoOf(const std::string& catalog) const;
  arrow::Result<bool> AddHolder(const ObjectPath& object, ObjectType type);
  arrow::Status RemoveHolder(const ObjectPath& object, ObjectType type);
  // This server's object of a per-server name on a shared store is gone (a drop, a rename's
  // source): this server no longer holds it (nor, for a schema, anything in it), and the
  // name's records are forgotten only when no other server holds it and `actor` may change
  // them (MayChangeNameRecords), or this server is alone on the store and nobody else has the
  // name on record: then the object is gone whoever dropped it. For a schema dropped by its
  // owner, what others own in it stays unless that holds for it too. `absent_here`: an
  // administrator's DROP ... IF EXISTS of a name this server has no object of: servers not on
  // record (kHoldersUnknown) count as holders too.
  arrow::Status ReleaseHere(const ObjectPath& object, ObjectType type, const Principal& actor, bool absent_here);
  // Whether a drop here by `actor` forgets the name's records (ReleaseHere).
  bool DropForgets(const Principal& actor, const ObjectPath& object, ObjectType type, bool absent_here) const;
  // The servers other than this one holding the name, for messages ("" when none).
  std::string OtherHolders(const ObjectPath& object, ObjectType type, bool absent_here) const;
  // RELEASE NAME (the administrator): forget a name's records and holders everywhere.
  // SHOW NAME HOLDERS: the names on record with their holders, and this server's conflicts.
  std::vector<std::pair<ObjectPath, ObjectType>> HeldNameConflicts() const;
  // `held_elsewhere`: the destination is in a catalog each server holds its own copy of, on
  // a store other servers share (ClaimPerServerName): refused when the store has records
  // for the destination's name, which may be another server's object of that name.
  arrow::Status CopyObjectAccess(const ObjectPath& object, ObjectType type, const ObjectPath& destination,
                                 ObjectAccessRecords* previous = nullptr, bool held_elsewhere = false,
                                 const Principal* actor = nullptr);
  // A new object's name in a catalog each server holds its own copy of (a DuckDB catalog),
  // on a store other servers share: the store's records for the name (owner, grants,
  // policies) may be those of another server's object of that name, so they are never
  // forgotten, and never taken over by another principal. In one store transaction:
  //  - no records: `owner` becomes the owner (none for a catalog_access principal,
  //    `rules_only`), kNew;
  //  - the records' owner is `owner` (the same user): its owner record is written again
  //    (the view's definition hash), and `previous` gets the one it replaced, kOwn;
  //  - `owner` is the administrator and the records are the administrator's (or nobody owns
  //    them): every record stays as it is, kKept;
  //  - `owner` is the administrator, a user or role owned the name, and the records are left
  //    over (this server is alone on the store, the object is not here and no server has the
  //    name on record): they are all forgotten first, `replaced` gets them, and `owner`
  //    becomes the owner, kNew. Never for a user: a missing holder is no proof;
  //  - otherwise refused ("Hardcharger blocked ...", naming the owner and DROP ... IF EXISTS,
  //    the administrator's way to free the name), and nothing changes: a create never leaves
  //    the new object owned by a principal other than its creator.
  enum class PerServerName { kNew, kOwn, kKept };
  arrow::Result<PerServerName> ClaimPerServerName(const ObjectPath& object, ObjectType type, const Principal& owner,
                                                  bool rules_only, const std::string& definition_hash,
                                                  std::optional<OwnerRecord>* previous, bool* held_added = nullptr,
                                                  std::optional<ObjectAccessRecords>* replaced = nullptr);
  // Whether other servers may share this store (RbacStore::shared_by_servers).
  bool store_shared_by_servers() const;
  // A drop or rename on this server whose store cleanup failed (the store did not answer):
  // the name's records are known to be left over, so a new object of that name here
  // forgets them first, as on a store no other server shares (ClaimPerServerName is not
  // asked). Kept for this process's lifetime, until such a creation cleans them.
  void NoteCleanupOwed(const ObjectPath& object, ObjectType type);
  // Whether the catalog's objects could be listed when it was attached (ReconcileHeldNames).
  bool CatalogListed(const std::string& catalog) const;
  bool CleanupOwed(const ObjectPath& object, ObjectType type) const;
  void CleanupDone(const ObjectPath& object, ObjectType type);
  arrow::Status RestoreObjectAccess(const ObjectPath& object, ObjectType type, const ObjectAccessRecords& records);
  // The records of the name as they stand: what ForgetObject would hand back.
  ObjectAccessRecords ObjectAccess(const ObjectPath& object, ObjectType type) const;

  // ---- Names whose records moved to another object (NameChange, model.hpp) ----
  //
  // Whatever moves a name's records for a statement (RecordCreatedOwners before it runs,
  // ApplyOwnership once it committed) says so here first, so no snapshot ever holds the moved
  // records without the change that tells which transactions they are not for. Only this
  // server's memory holds the changes: they protect the transactions of this server's
  // sessions.

  // A session's place among the changes.
  struct NameReader {
    static constexpr uint64_t kIdle = UINT64_MAX;
    uint64_t session = 0;
    // The name sequence when the session's transaction began; kIdle between transactions.
    std::atomic<uint64_t> begin{kIdle};
    // The session's changes that are not committed.
    std::atomic<int> changes{0};
  };
  std::shared_ptr<NameReader> NewNameReader();
  // The reader's transaction begins (or has read no catalog yet): it sees every change
  // committed so far.
  void TransactionBegan(NameReader& reader) const { reader.begin.store(name_sequence_.load()); }
  // The reader's transaction is over. Committed: its changes are every later transaction's
  // from here on (DuckDB committed them before this call).
  void TransactionEnded(NameReader& reader, bool committed);
  // The reader's session is gone: a change it left uncommitted has records nobody put back.
  void NameReaderClosed(NameReader& reader);
  // The snapshot as the reader's transaction reads it (Snapshot::ForTransaction). Between
  // transactions: as a transaction that sees nothing committed since the server started
  // (`in_transaction`: the caller knows one is open), else as one that begins now.
  std::shared_ptr<const Snapshot> SnapshotFor(const NameReader& reader, bool in_transaction) const;
  // The reader's transaction is about to move the records of `object`'s name (a create, a
  // replace, a rename's destination). False: a change of its own to this name stands
  // already. True: say CancelNameChange if the statement fails.
  bool BeginNameChange(NameReader& reader, const ObjectPath& object);
  // The statement that began the change failed. `restored`: the name's records were put
  // back. If not, the name's records stay unusable for everyone but the administrator until
  // they again give no more than they did.
  void CancelNameChange(NameReader& reader, const ObjectPath& object, bool restored);
  // A committed statement's records of `object`'s name are about to go or move (a drop, a
  // rename's source, a create recorded late).
  void NoteNameChange(const ObjectPath& object);
  // Puts an owner record back as it was.
  arrow::Status PutOwner(const OwnerRecord& record);

  // Seconds since the store last answered (the snapshot is known current up to then).
  double SnapshotAgeSeconds() const;
  // Whether the store's last poll answered.
  bool store_up() const { return store_up_.load(); }
  // Fails (permission denied, saying why) when the store has not answered for longer
  // than max_snapshot_age: store users are refused until it does. Not for the
  // administrator, which the caller leaves out.
  arrow::Status RequireFreshSnapshot() const;
  // The store's cluster (its first cluster_id), or empty.
  const std::string& store_cluster_id() const { return store_->cluster_id(); }

  // The login guard's sign-in records (RbacStore::AppendLoginEvents and the rest).
  arrow::Status AppendLoginEvents(const std::vector<LoginEventRecord>& events) {
    return store_->AppendLoginEvents(events);
  }
  arrow::Result<std::vector<LoginEventRecord>> LoginEventsSince(int64_t since_ms) {
    return store_->LoginEventsSince(since_ms);
  }
  arrow::Status PruneLoginEvents(int64_t failures_before_ms, int64_t successes_before_ms) {
    return store_->PruneLoginEvents(failures_before_ms, successes_before_ms);
  }
  arrow::Result<bool> TakeLoginLock(const std::string& key, const std::string& holder, int64_t now_ms,
                                    int64_t stale_before_ms) {
    return store_->TakeLoginLock(key, holder, now_ms, stale_before_ms);
  }
  arrow::Status ReleaseLoginLock(const std::string& key, const std::string& holder) {
    return store_->ReleaseLoginLock(key, holder);
  }
  const PasswordPolicy& password_policy() const { return options_.password_policy; }

  const std::string& store_description() const { return store_->description(); }
  const std::string& store_file() const { return store_->file_path(); }

  // Called (outside any engine lock) whenever a newer snapshot replaces the
  // current one: after a local change or when the version poll sees another
  // node's. Each node uses it to end its own sessions of users who were
  // disabled, dropped or had their password changed anywhere in the cluster.
  using SnapshotListener = std::function<void(const Snapshot&)>;
  void SetSnapshotListener(SnapshotListener listener);

 private:
  arrow::Result<CommandResult> ExecuteScopedToken(const ScopedTokenCommand& command,
                                                  const Principal& actor);
  explicit RbacEngine(Options options) : options_(std::move(options)) {}
  void PollLoop();
  void Publish(std::shared_ptr<const Snapshot> snapshot);
  // The current snapshot with the registry read again (RbacStore::BeatHolder): same version.
  void PublishServerState(std::shared_ptr<const ServerState> state);
  // Writes one owner change (`record`, or nullptr to remove `object`'s) and publishes it:
  // applied to the snapshot in memory when the store committed it right on top of that
  // snapshot's version, else by reading the store again. A CREATE or DROP then costs a
  // few store round trips, not two reads of the whole store.
  arrow::Status WriteOwner(const ObjectPath& object, ObjectType type, const OwnerRecord* record);
  // Notes whether a poll of the store answered; logs an outage (rate-limited) and its end.
  void NoteStoreAnswer(const arrow::Status& status);
  // Ranger mode: a new policy set from the client; republishes the snapshot with it.
  void AdoptRangerPolicies(std::shared_ptr<const ranger::PolicySet> set);

  Options options_;
  std::string dummy_hash_;  // verified against for unknown users (equal timing)
  std::unique_ptr<RbacStore> store_;
  std::unique_ptr<PolicyService> policy_service_;
  mutable Mutex snapshot_mutex_;
  std::shared_ptr<const Snapshot> snapshot_ HC_GUARDED_BY(snapshot_mutex_);
  // Ranger mode: the policies every published snapshot carries (null: the store decides).
  std::shared_ptr<const RangerMode> ranger_mode_ HC_GUARDED_BY(snapshot_mutex_);
  int64_t ranger_generation_ HC_GUARDED_BY(snapshot_mutex_) = 0;
  // The name changes every published snapshot carries (null: none).
  std::shared_ptr<const NameChanges> name_changes_ HC_GUARDED_BY(snapshot_mutex_);
  std::atomic<bool> has_name_changes_{false};
  // Counts the commits that changed a name; a transaction notes it when it begins.
  std::atomic<uint64_t> name_sequence_{1};
  mutable Mutex name_readers_mutex_;
  std::vector<std::weak_ptr<NameReader>> name_readers_ HC_GUARDED_BY(name_readers_mutex_);
  uint64_t name_sessions_ HC_GUARDED_BY(name_readers_mutex_) = 0;
  void SetNameChanges(std::shared_ptr<NameChanges> changes) HC_REQUIRES(snapshot_mutex_);
  // The records under `line` as the published snapshot has them, and that snapshot.
  std::shared_ptr<const std::vector<NameRecord>> NameRecordsNow(const std::string& line,
                                                                std::shared_ptr<const Snapshot>* of) const;
  // The earliest begin among the open transactions (NameReader::kIdle: none is open).
  uint64_t EarliestNameReader() const;
  // Drops the committed changes every open transaction sees (it began at `earliest` or
  // later), and the unrestored ones whose records give no more than before again.
  void PruneNameChanges(NameChanges& changes, uint64_t earliest) const HC_REQUIRES(snapshot_mutex_);
  std::unique_ptr<ranger::RangerPolicyClient> ranger_client_;
  Mutex listener_mutex_;
  SnapshotListener listener_ HC_GUARDED_BY(listener_mutex_);

  std::atomic<int64_t> last_answer_ns_{0};  // steady clock: the store last answered
  std::atomic<bool> store_up_{true};
  int64_t outage_started_ns_ = 0;  // the poller's: when the store stopped answering
  int64_t outage_logged_ns_ = 0;   // ... and when that was last logged
  int64_t last_beat_ns_ = 0;       // the poller's: when it last ran TouchHolder

  mutable Mutex owed_mutex_;
  std::vector<std::pair<ObjectPath, ObjectType>> owed_cleanups_ HC_GUARDED_BY(owed_mutex_);
  std::vector<std::pair<ObjectPath, ObjectType>> conflicts_ HC_GUARDED_BY(owed_mutex_);  // ReconcileHeldNames
  std::set<std::string> unlisted_catalogs_ HC_GUARDED_BY(owed_mutex_);  // ReconcileHeldNames, folded
  mutable std::mutex catalogs_mutex_;
  std::map<std::string, CatalogInfo> catalogs_;  // NoteCatalog, by lower-case name

  Mutex poll_mutex_;
  std::condition_variable poll_cv_;
  bool stopping_ HC_GUARDED_BY(poll_mutex_) = false;
  std::mutex stop_mutex_;  // serializes Stop()'s join
  std::thread poller_;
};

// "Hardcharger access control: ..." — the prefix every RBAC error carries.
arrow::Status AccessControlError(const std::string& message);

// A user's own password change (ALTER USER ... REPLACE '<current>') was refused because the
// current password was wrong: the server's login guard counts it as a failed sign-in of that
// user from the session's client address.
bool IsWrongCurrentPassword(const arrow::Status& status);

}  // namespace hardcharger::authz
