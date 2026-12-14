#include "tokens.hpp"
#include "cluster_admission.hpp"

#include <jwt-cpp/jwt.h>
#include <jwt-cpp/traits/boost-json/traits.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <array>
#include <format>
#include <stdexcept>

#include "auth.hpp"
#include "authz/authz.hpp"

namespace hardcharger {

namespace {

using Traits = jwt::traits::boost_json;
using chargewire::Error;
using chargewire::ErrorCode;

// The issuer of the tokens this server signs; it accepts no other.
constexpr std::string_view kIssuer = "hardcharger";

std::string Hex(const unsigned char* data, std::size_t size) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  for (std::size_t i = 0; i < size; i++) {
    out += kHex[data[i] >> 4];
    out += kHex[data[i] & 15];
  }
  return out;
}

}  // namespace

std::string RandomSecretKey() {
  std::array<unsigned char, 32> bytes{};
  if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
    throw std::runtime_error("no randomness available from OpenSSL");
  }
  return Hex(bytes.data(), bytes.size());
}

std::string RandomUuid() {
  std::array<unsigned char, 16> b{};
  if (RAND_bytes(b.data(), static_cast<int>(b.size())) != 1) {
    throw std::runtime_error("no randomness available from OpenSSL");
  }
  b[6] = static_cast<unsigned char>((b[6] & 0x0f) | 0x40);  // version 4
  b[8] = static_cast<unsigned char>((b[8] & 0x3f) | 0x80);  // RFC 4122 variant
  const std::string hex = Hex(b.data(), b.size());
  return std::format("{}-{}-{}-{}-{}", hex.substr(0, 8), hex.substr(8, 4), hex.substr(12, 4),
                     hex.substr(16, 4), hex.substr(20));
}

JwtTokenService::JwtTokenService(std::string secret_key, std::chrono::seconds lifetime,
                                 std::string instance_id, bool allow_cross_instance, LogLevel log_level,
                                 std::shared_ptr<authz::AccessControl> access)
    : secret_key_(std::move(secret_key)),
      lifetime_(lifetime),
      instance_id_(std::move(instance_id)),
      allow_cross_instance_(allow_cross_instance),
      log_level_(log_level),
      access_(std::move(access)) {}

chargewire::TokenService::Issued JwtTokenService::Issue(const chargewire::Principal& principal) {
  const auto now = std::chrono::system_clock::now();
  auto token = jwt::create<Traits>()
                   .set_type("JWT")
                   .set_issuer(std::string(kIssuer))
                   .set_id("hardcharger-" + RandomUuid())
                   .set_subject(principal.name)
                   .set_issued_at(now)
                   .set_expires_at(now + lifetime_)
                   .set_payload_claim("role", jwt::basic_claim<Traits>(principal.role))
                   .set_payload_claim("auth_method", jwt::basic_claim<Traits>(principal.auth_method))
                   .set_payload_claim("instance_id", jwt::basic_claim<Traits>(instance_id_));
  // Claims access control reads: the password fingerprint
  // a store user signed in with, a scoped token's record, the identity provider's groups.
  // cluster_node: a cluster node's own token (cluster.hpp), so a node is known as one wherever
  // its token goes (a forwarded KILL SESSION must not be forwarded again).
  // hardcharger_exchange_stage: a coordinator's signed stage claim (exchange_stage.hpp), checked again (its own
  // HMAC under the cluster key) where the session opens; hardcharger_write_claim: a distributed
  // write's signed claim on one file (engine.cc), likewise.
  // hardcharger_coordinator: the node (and process) whose work a session on another node does (sessions.hpp
  // kCoordinatorClaim): that session ends when the node is gone. hardcharger_active_role: the role a session
  // that said SET ROLE acts with (sessions.hpp kActiveRoleClaim): its work on the nodes acts with it alone.
  // hardcharger_origin_session: the client's session whose statement a node's session works for
  // (sessions.hpp kOriginSessionClaim). hardcharger_cluster_replay: a node's replay of a cluster object as
  // the user who made it (sessions.hpp kClusterReplayClaim).
  for (const char* claim : {"catalog_access", "credential", "scope_id", "idp", "cluster_node",
                            "hardcharger_exchange_stage", "hardcharger_write_claim", "hardcharger_coordinator",
                            "hardcharger_admission", "hardcharger_active_role", "hardcharger_origin_session", "hardcharger_cluster_replay"}) {
    if (const auto* value = principal.claims.if_contains(claim)) {
      token.set_payload_claim(claim, jwt::basic_claim<Traits>(*value));
    }
  }
  // A token for the nodes' own work names the cluster it is for (Verify requires it).
  if (!cluster_id_.empty() && ForClusterWork(principal)) {
    token.set_payload_claim("cluster_id", jwt::basic_claim<Traits>(cluster_id_));
  }
  // Bound to a client certificate (RFC 8705 §3): the SDK checks every request's
  // connection presents it.
  if (!principal.certificate_thumbprint.empty()) {
    token.set_payload_claim(
        "cnf", jwt::basic_claim<Traits>(boost::json::value(
                   boost::json::object{{"x5t#S256", principal.certificate_thumbprint}})));
  }
  // A token never outlives the scoped token it was exchanged for.
  auto lifetime = lifetime_;
  if (const auto* expires = principal.claims.if_contains("expires_at"); expires && expires->is_int64()) {
    const auto until = std::chrono::system_clock::time_point(std::chrono::seconds(expires->as_int64()));
    if (until < now + lifetime_) {
      lifetime = std::chrono::duration_cast<std::chrono::seconds>(until - now);
      token.set_expires_at(until);
    }
  }
  return {token.sign(jwt::algorithm::hs256{secret_key_}), lifetime};
}

std::string JwtTokenService::IssueScoped(const std::string& user_name, const std::string& scope_id,
                                         int64_t expires_at, const std::string& certificate_thumbprint) {
  auto token = jwt::create<Traits>()
      .set_type("JWT")
      .set_issuer(std::string(kIssuer))
      .set_id("hardcharger-scoped-" + RandomUuid())
      .set_subject(user_name)
      .set_issued_at(std::chrono::system_clock::now())
      .set_expires_at(std::chrono::system_clock::time_point(std::chrono::seconds(expires_at)))
      .set_payload_claim("role", jwt::basic_claim<Traits>(std::string("user")))
      .set_payload_claim("auth_method", jwt::basic_claim<Traits>(std::string("scoped_token")))
      .set_payload_claim("instance_id", jwt::basic_claim<Traits>(instance_id_))
      .set_payload_claim("scope_id", jwt::basic_claim<Traits>(scope_id));
  if (!certificate_thumbprint.empty()) {
    token.set_payload_claim("cnf", jwt::basic_claim<Traits>(boost::json::value(
                                       boost::json::object{{"x5t#S256", certificate_thumbprint}})));
  }
  return token.sign(jwt::algorithm::hs256{secret_key_});
}

chargewire::Principal JwtTokenService::Validate(std::string_view token) { return Verify(token, false); }

std::optional<chargewire::Principal> JwtTokenService::ValidateToEndSession(std::string_view token) {
  try {
    return Verify(token, true);
  } catch (const Error&) {
    return std::nullopt;
  }
}

chargewire::Principal JwtTokenService::Verify(std::string_view token, bool ending_session) {
  auto invalid = [](std::string_view why) {
    return Error(ErrorCode::kInvalidToken, std::string(why));
  };
  if (token.empty()) {
    throw invalid("a valid access token is required");
  }
  jwt::decoded_jwt<Traits> decoded = [&] {
    try {
      return jwt::decode<Traits>(std::string(token));
    } catch (const std::exception&) {
      throw invalid("a valid access token is required");
    }
  }();
  try {
    const std::string issuer = decoded.has_issuer() ? decoded.get_issuer() : "";
    if (issuer != kIssuer) {
      throw invalid("a valid access token is required");
    }
    std::error_code failed;
    jwt::verify<Traits>()
        .allow_algorithm(jwt::algorithm::hs256{secret_key_})
        .with_issuer(issuer)
        .verify(decoded, failed);
    // jwt-cpp checks the signature before any claim, so an expired token is one this
    // server signed and nobody altered: its holder may know why it no longer works
    // (Chargewire §4.2's reason).
    if (failed == jwt::error::token_verification_error::token_expired) {
      throw Error::InvalidToken(chargewire::reason::kTokenExpired, "the access token has expired; sign in again");
    }
    if (failed) throw invalid("a valid access token is required");
  } catch (const Error&) {
    throw;
  } catch (const std::exception&) {
    // Forged, tampered or signed with another key: one answer for all, with no reason.
    throw invalid("a valid access token is required");
  }

  if (decoded.has_payload_claim("instance_id") && !allow_cross_instance_) {
    const auto issued_by = decoded.get_payload_claim("instance_id").as_string();
    if (!issued_by.empty() && issued_by != instance_id_) {
      throw invalid("this token was issued by another server instance");
    }
  }
  chargewire::Principal principal;
  principal.name = decoded.get_subject();
  if (decoded.has_payload_claim("role")) principal.role = decoded.get_payload_claim("role").as_string();
  if (decoded.has_payload_claim("auth_method")) {
    principal.auth_method = decoded.get_payload_claim("auth_method").as_string();
  }
  for (const char* claim : {"catalog_access", "credential", "scope_id", "idp", "cluster_node",
                            "hardcharger_exchange_stage", "hardcharger_write_claim", "hardcharger_coordinator",
                            "hardcharger_admission", "hardcharger_active_role", "hardcharger_origin_session", "hardcharger_cluster_replay"}) {
    if (decoded.has_payload_claim(claim)) {
      principal.claims[claim] = decoded.get_payload_claim(claim).to_json();
    }
  }
  // A token for the nodes' own work is valid only on a node of the cluster it names: one without a
  // cluster id, or another cluster's, is refused (fails closed), as is any on a server in no cluster.
  if (ForClusterWork(principal)) {
    std::string for_cluster;
    if (decoded.has_payload_claim("cluster_id")) {
      try {
        for_cluster = decoded.get_payload_claim("cluster_id").as_string();
      } catch (const std::exception&) {
      }
    }
    if (cluster_id_.empty() || for_cluster != cluster_id_) {
      throw invalid("this token is not for this cluster");
    }
  }
  if (decoded.has_payload_claim("cnf")) {
    // A cnf this server can't read binds the token to nothing it can check: refused.
    const auto cnf = decoded.get_payload_claim("cnf").to_json();
    const auto* thumbprint = cnf.is_object() ? cnf.as_object().if_contains("x5t#S256") : nullptr;
    if (thumbprint == nullptr || !thumbprint->is_string() || thumbprint->as_string().empty()) {
      throw invalid("a valid access token is required");
    }
    principal.certificate_thumbprint = std::string(thumbprint->as_string());
  }
  if (principal.name.empty()) {
    throw invalid("a valid access token is required");
  }
  authz::AccessControl::TokenStanding standing;
  if (!access_) {
    // Without access control nothing could hold a scoped token to its scope.
    if (principal.claims.contains("scope_id")) {
      throw invalid("this server does not run access control, so it accepts no scoped tokens");
    }
  } else {
    if (const auto* scope = principal.claims.if_contains("scope_id")) {
      if (!scope->is_string()) throw invalid("a valid access token is required");
      // (After this insertion `scope` may dangle: it is not used again.)
      principal.claims["expires_at"] = std::chrono::duration_cast<std::chrono::seconds>(
                                           decoded.get_expires_at().time_since_epoch())
                                           .count();
    }
    standing = access_->CheckToken(IdentityOf(principal), ending_session);
  }
  // Handles belong to the name and this (Chargewire §9.2): computed from the claims and the
  // store, never carried in a token.
  principal.authority_key = AuthorityKey(principal, standing);
  // For the SDK's security events; Issue() never copies it into a token.
  if (decoded.has_id()) principal.claims["token_id"] = decoded.get_id();
  return principal;
}

void JwtTokenService::Accepted(std::string_view token, const chargewire::Principal& principal) {
  // Only now: the SDK calls this once the token also passed its certificate checks, so a
  // replayed bound token is never logged as validated.
  bool first_use = false;
  {
    constexpr std::size_t kMaxSeen = 50000;
    std::array<unsigned char, 32> digest{};
    unsigned int length = 0;
    EVP_Digest(token.data(), token.size(), digest.data(), &length, EVP_sha256(), nullptr);
    std::string key(reinterpret_cast<const char*>(digest.data()), length);
    MutexLock lock(seen_mutex_);
    if (seen_.size() >= kMaxSeen) seen_.clear();
    first_use = seen_.insert(std::move(key)).second;
  }
  LogAt(log_level_, first_use ? LogLevel::kInfo : LogLevel::kDebug, "Bearer Token was validated successfully",
        {{"user", principal.name}, {"role", principal.role}, {"first_use", first_use ? "true" : "false"}});
}

bool JwtTokenService::ForClusterWork(const chargewire::Principal& principal) {
  for (const char* claim : {"cluster_node", "hardcharger_coordinator", "hardcharger_exchange_stage", "hardcharger_write_claim",
                            "hardcharger_admission", "hardcharger_active_role", "hardcharger_origin_session", "hardcharger_cluster_replay"}) {
    if (principal.claims.contains(claim)) return true;
  }
  return false;
}

bool PortTokens::AcceptOnListener(chargewire::Principal& principal) const {
  const bool cluster_work = JwtTokenService::ForClusterWork(principal);
  if (listener_ == Listener::kClient) return !cluster_work;
  // A user can sign into this listener directly. A coordinator running here
  // occupies an engine thread while it acquires the statement's reservations.
  // This local marker is never serialized into a token (Issue's allowlist).
  principal.claims[kDirectClusterSession] = true;
  return true;
}

chargewire::Principal PortTokens::Validate(std::string_view token) {
  chargewire::Principal principal = inner_->Validate(token);
  if (!AcceptOnListener(principal)) throw Error(ErrorCode::kInvalidToken, "this token is taken on the cluster port only");
  return principal;
}

std::optional<chargewire::Principal> PortTokens::ValidateToEndSession(std::string_view token) {
  auto principal = inner_->ValidateToEndSession(token);
  if (principal && !AcceptOnListener(*principal)) return std::nullopt;
  return principal;
}

}  // namespace hardcharger
