// Access tokens Hardcharger issues: JWTs signed with the server's secret key (HS256),
// so they survive a restart and, with a shared key, work on every replica of a cluster.
#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>

#include "logging.hpp"
#include "thread_annotations.hpp"

#include "chargewire/backend.hpp"

namespace hardcharger {

namespace authz {
class AccessControl;
}

class JwtTokenService : public chargewire::TokenService {
 public:
  // `access`: access control, or null. With it, every token of a store user is checked
  // against the store on every request, so a dropped or disabled user, a changed
  // password or a revoked scoped token stops working at once, on every replica.
  JwtTokenService(std::string secret_key, std::chrono::seconds lifetime, std::string instance_id,
                  bool allow_cross_instance, LogLevel log_level = LogLevel::kInfo,
                  std::shared_ptr<authz::AccessControl> access = nullptr);

  Issued Issue(const chargewire::Principal& principal) override;
  chargewire::Principal Validate(std::string_view token) override;
  // A token Validate() refuses only because the password it was issued against changed
  // (credentials_changed): it may still close the sessions it opened (Chargewire §5.6), so a
  // client can clean up after a password change. nullopt for any other token.
  std::optional<chargewire::Principal> ValidateToEndSession(std::string_view token) override;
  // A certificate-bound token (spec §4.4) carries RFC 8705's cnf claim,
  // {"x5t#S256": thumbprint}, signed with the rest; Validate() returns it.
  bool BindsCertificates() const override { return true; }
  // Logs a token's use (its first at INFO, later ones at DEBUG).
  void Accepted(std::string_view token, const chargewire::Principal& principal) override;

  // A scoped token (CREATE SCOPED TOKEN) for `user_name`: an access token limited by the
  // store's record `scope_id`, valid until `expires_at` (seconds since the epoch).
  // Bound to `certificate_thumbprint` (the minter's binding) unless that is empty.
  std::string IssueScoped(const std::string& user_name, const std::string& scope_id,
                          int64_t expires_at, const std::string& certificate_thumbprint = {});

  // A cluster node's: every token it issues with a claim only the nodes use (ForClusterWork) carries
  // the cluster's id, and such a token is valid only with that id. Unbound (no cluster), such tokens
  // are refused. Tokens without those claims are as before.
  void BindToCluster(std::string cluster_id) { cluster_id_ = std::move(cluster_id); }
  // Whether a token's claims are ones only the nodes use for one another's work.
  static bool ForClusterWork(const chargewire::Principal& principal);

 private:
  // Validate(), or with `ending_session` ValidateToEndSession()'s check: the same, except
  // that a changed password doesn't refuse the token.
  chargewire::Principal Verify(std::string_view token, bool ending_session);

  std::string secret_key_;
  std::chrono::seconds lifetime_;
  std::string instance_id_;
  bool allow_cross_instance_;
  std::string cluster_id_;  // BindToCluster
  LogLevel log_level_;
  std::shared_ptr<authz::AccessControl> access_;
  // Tokens seen validated (SHA-256), so a token's first use logs at INFO and its
  // repeats only at DEBUG. Bounded: cleared when full.
  Mutex seen_mutex_;
  std::unordered_set<std::string> seen_ HC_GUARDED_BY(seen_mutex_);
};

// Tokens minted for work between nodes are accepted only on the cluster listener.
class PortTokens : public chargewire::TokenService {
 public:
  enum class Listener { kClient, kCluster };
  PortTokens(std::shared_ptr<chargewire::TokenService> inner, Listener listener) : inner_(std::move(inner)), listener_(listener) {}

  Issued Issue(const chargewire::Principal& principal) override { return inner_->Issue(principal); }
  chargewire::Principal Validate(std::string_view token) override;
  std::optional<chargewire::Principal> ValidateToEndSession(std::string_view token) override;
  bool BindsCertificates() const override { return inner_->BindsCertificates(); }
  void Accepted(std::string_view token, const chargewire::Principal& principal) override { inner_->Accepted(token, principal); }

 private:
  bool AcceptOnListener(chargewire::Principal& principal) const;
  std::shared_ptr<chargewire::TokenService> inner_;
  const Listener listener_;
};

// A random 256-bit key, hex encoded, for servers started without a secret key.
std::string RandomSecretKey();

// A random UUID (version 4).
std::string RandomUuid();

}  // namespace hardcharger
