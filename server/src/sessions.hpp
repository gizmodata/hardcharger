// The server's view of its client sessions, beside the Chargewire SDK's own session table:
// session ids (UUIDs, as HARDCHARGER_CURRENT_SESSION() returns them), the
// max-sessions cap and KILL SESSION.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <optional>

#include "chargewire/backend.hpp"
#include "chargewire/server.hpp"
#include "thread_annotations.hpp"

namespace hardcharger {

class Session;
struct Runtime;

// Whether `viewer` may see (and cancel) `target`: an administrator without catalog_access
// rules sees every session; anyone else, a restricted administrator included, the sessions
// of its own principal (the same user name and tenant), never a more privileged one's.
// hardcharger_sessions(), hardcharger_active_connections() and hardcharger_cancel() all
// decide by this.
bool SeesSession(const Session& viewer, const Session& target);

// Stops what session `id` runs, for `reason`, through Chargewire's cancel: its statements
// end cancelled with that cancel_reason (a queued one leaves the statement queue), result
// readers get an incomplete stream, open partitioned ingests and ingest bodies still
// arriving are aborted. The session lives on. The one implementation hardcharger_cancel()
// and KILL SESSION share (KILL then ends the session). Returns how many statements and
// ingests it stopped; nullopt when the server has no such session.
std::optional<std::size_t> CancelSessionWork(Runtime& runtime, const std::string& id,
                                             chargewire::SessionCancelReason reason);

// The claim of a token a node mints for its own work on the cluster's nodes (fragments, stages, races, pulls):
// {"node": its name, "instance": its process}. A session opened with it is that node's, and ends when that node
// is gone (ExchangeService's lease sweep): nothing else would tell it that its reader went away.
constexpr const char* kCoordinatorClaim = "hardcharger_coordinator";
// In a token minted for a session's work on the nodes: the role SET ROLE made the session act
// with (its name). The node's session acts with that role only, as after the same SET ROLE.
constexpr const char* kActiveRoleClaim = "hardcharger_active_role";
// The client's session whose statement a node's session works for: a stage's claim, offered for one statement,
// is handed only to that session and to the nodes' sessions working for it (exchange_stage.hpp OfferClaim).
constexpr const char* kOriginSessionClaim = "hardcharger_origin_session";
// In a token a node mints to replay a cluster object (ClusterRegistry::ApplyRecord) as the user who made
// it: {"system_admin": bool}. Its session records no object again and writes no owner or grant
// record (the node that ran the statement first wrote them); with system_admin it acts as System
// Admin, checked as SET ROLE SYSTEM ADMIN is.
constexpr const char* kClusterReplayClaim = "hardcharger_cluster_replay";

// Whose a stage's rows are (cluster_stages.hpp): the principal's name, with the role it acts with
// (kActiveRoleClaim), the scoped token it signed in with, if any, and a digest of everything else
// its token says it may do (its role, catalog_access rules, identity provider and groups: the
// claims AuthorityKey reads). A session of the same user acting with another role, or with
// another token's limits (a scoped token, catalog rules, a readonly sign-in), reads none of them.
// The name comes first, up to the first newline.
std::string StageOwnerOf(const chargewire::Principal& principal);

// Ends session `id` for the server itself (no administrator asked): what it runs is cancelled (cancel_reason
// killed), its place is freed and every later request in it gets `why`. False when there is no such session.
bool EndSessionForServer(Runtime& runtime, const std::string& id, const chargewire::Error& why);

struct SessionSummary {
  std::string session_id;
  std::string username;
  std::string role;
  std::string auth_method;
  int64_t started_at_us = 0;  // since the epoch
  bool running = false;       // a statement is running
  bool system_admin = false;  // a store user's session acting as System Admin right now
};

class SessionRegistry {
 public:
  explicit SessionRegistry(int64_t max_sessions) : max_sessions_(max_sessions) {}

  // Takes a place for a new session of `principal`. Admins are never capped; anyone
  // else gets too_many_sessions once `max_sessions` non-admin sessions are open.
  // Returns whether the session holds a capped place (pass it to Add()).
  bool Admit(const chargewire::Principal& principal);
  // Gives back a place Admit() took, for a session that could not be opened.
  void Unadmit(bool capped);

  void Add(Session* session, bool capped);
  // Removes `session` and frees its place (unless a kill already did).
  void Remove(Session* session);

  // Session `id` (any case) as `viewer` finds it.
  enum class Lookup { kNotFound, kOwnSession, kHidden, kVisible };
  Lookup Find(const std::string& id, const Session& viewer) const;

  enum class KillResult { kKilled, kNotFound, kOwnSession };
  // Marks session `id` killed for `by`: frees its place, and makes its next request fail
  // with session_ended. What it runs is stopped by CancelSessionWork() first.
  KillResult Kill(const std::string& id, const Session& by);
  // The same for the server itself (no viewer): whether it was found.
  bool Kill(const std::string& id);

  // The live sessions `viewer` sees (SeesSession).
  std::vector<SessionSummary> List(const Session& viewer) const;
  std::size_t size() const;
  std::size_t capped_in_use() const;
  int64_t max_sessions() const { return max_sessions_; }

  // Runs `fn` on every live session, under the registry's lock (so none is destroyed
  // meanwhile). `fn` must not call back into the registry.
  void ForEach(const std::function<void(Session&)>& fn) const;

 private:
  struct Entry {
    Session* session;
    bool capped;
  };

  const int64_t max_sessions_;
  mutable Mutex mutex_;
  void KillLocked(Entry& entry) HC_REQUIRES(mutex_);

  std::map<std::string, Entry> sessions_ HC_GUARDED_BY(mutex_);  // by session id
  int64_t capped_in_use_ HC_GUARDED_BY(mutex_) = 0;
};

}  // namespace hardcharger
