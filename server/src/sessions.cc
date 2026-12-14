#include "sessions.hpp"

#include <algorithm>

#include "auth.hpp"
#include "engine.hpp"
#include "runtime.hpp"

namespace hardcharger {

std::string StageOwnerOf(const chargewire::Principal& principal) {
  std::string owner = principal.name;
  for (const char* claim : {kActiveRoleClaim, "scope_id"}) {
    owner += '\n';
    if (const auto* value = principal.claims.if_contains(claim); value != nullptr && value->is_string()) owner += value->as_string();
  }
  // The store's standing (user id, tenant) follows the name; the claims are what differ
  // between two tokens of one user.
  owner += '\n';
  owner += AuthorityKey(principal, authz::AccessControl::TokenStanding{});
  return owner;
}


using chargewire::Error;
using chargewire::ErrorCode;

namespace {

std::string Lowered(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
  return text;
}

}  // namespace

bool SeesSession(const Session& viewer, const Session& target) {
  if (viewer.full_admin()) return true;
  if (target.full_admin() || (target.admin() && !viewer.admin())) return false;
  return target.principal().name == viewer.principal().name && target.tenant() == viewer.tenant();
}

std::optional<std::size_t> CancelSessionWork(Runtime& runtime, const std::string& id,
                                             chargewire::SessionCancelReason reason) {
  // Whichever listener the session came in on (a client's, or a cluster node's).
  for (chargewire::Server* server : {runtime.server, runtime.cluster_server}) {
    if (server == nullptr) continue;
    if (auto stopped = server->CancelSession(id, reason)) return stopped;
  }
  return std::nullopt;
}

SessionRegistry::Lookup SessionRegistry::Find(const std::string& id, const Session& viewer) const {
  const std::string wanted = Lowered(id);
  MutexLock lock(mutex_);
  auto it = sessions_.find(wanted);
  if (it == sessions_.end() || it->second.session->killed()) return Lookup::kNotFound;
  if (it->second.session == &viewer) return Lookup::kOwnSession;
  return SeesSession(viewer, *it->second.session) ? Lookup::kVisible : Lookup::kHidden;
}

bool SessionRegistry::Admit(const chargewire::Principal& principal) {
  if (principal.role == "admin" || max_sessions_ <= 0) return false;
  MutexLock lock(mutex_);
  if (capped_in_use_ >= max_sessions_) {
    throw Error(ErrorCode::kTooManySessions,
                "this server already has its max-sessions limit of " + std::to_string(max_sessions_) +
                    " non-admin sessions open (Unavailable); close one, or retry later");
  }
  capped_in_use_++;
  return true;
}

void SessionRegistry::Unadmit(bool capped) {
  if (!capped) return;
  MutexLock lock(mutex_);
  capped_in_use_ = std::max<int64_t>(0, capped_in_use_ - 1);
}

void SessionRegistry::Add(Session* session, bool capped) {
  MutexLock lock(mutex_);
  sessions_[session->id()] = {session, capped};
}

void SessionRegistry::Remove(Session* session) {
  MutexLock lock(mutex_);
  auto it = sessions_.find(session->id());
  if (it == sessions_.end()) return;
  if (it->second.capped) capped_in_use_ = std::max<int64_t>(0, capped_in_use_ - 1);
  sessions_.erase(it);
}

SessionRegistry::KillResult SessionRegistry::Kill(const std::string& id, const Session& by) {
  const std::string wanted = Lowered(id);
  MutexLock lock(mutex_);
  auto it = sessions_.find(wanted);
  if (it == sessions_.end() || it->second.session->killed()) return KillResult::kNotFound;
  if (it->second.session == &by) return KillResult::kOwnSession;
  KillLocked(it->second);
  return KillResult::kKilled;
}

bool SessionRegistry::Kill(const std::string& id) {
  const std::string wanted = Lowered(id);
  MutexLock lock(mutex_);
  auto it = sessions_.find(wanted);
  if (it == sessions_.end() || it->second.session->killed()) return false;
  KillLocked(it->second);
  return true;
}

void SessionRegistry::KillLocked(Entry& entry) {
  // The session stays listed until the SDK lets it go, but its place is free at once.
  if (entry.capped) {
    capped_in_use_ = std::max<int64_t>(0, capped_in_use_ - 1);
    entry.capped = false;
  }
  entry.session->Kill();
}

bool EndSessionForServer(Runtime& runtime, const std::string& id, const Error& why) {
  CancelSessionWork(runtime, id, chargewire::SessionCancelReason::kKilled);
  if (!runtime.sessions.Kill(id)) return false;
  for (chargewire::Server* server : {runtime.server, runtime.cluster_server}) {
    if (server != nullptr && server->EndSession(id, why)) break;
  }
  return true;
}

std::vector<SessionSummary> SessionRegistry::List(const Session& viewer) const {
  MutexLock lock(mutex_);
  std::vector<SessionSummary> out;
  for (const auto& [id, entry] : sessions_) {
    const Session& s = *entry.session;
    if (s.killed() || !SeesSession(viewer, s)) continue;
    out.push_back({id, s.principal().name, s.principal().role, s.principal().auth_method, s.started_at_us(),
                   s.running(), s.system_admin()});
  }
  return out;
}

std::size_t SessionRegistry::size() const {
  MutexLock lock(mutex_);
  return static_cast<std::size_t>(
      std::count_if(sessions_.begin(), sessions_.end(), [](const auto& item) { return !item.second.session->killed(); }));
}

std::size_t SessionRegistry::capped_in_use() const {
  MutexLock lock(mutex_);
  return static_cast<std::size_t>(capped_in_use_);
}

void SessionRegistry::ForEach(const std::function<void(Session&)>& fn) const {
  MutexLock lock(mutex_);
  for (const auto& [id, entry] : sessions_) fn(*entry.session);
}

}  // namespace hardcharger
