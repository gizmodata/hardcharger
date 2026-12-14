#include "auth.hpp"

#include <jwt-cpp/jwt.h>
#include <jwt-cpp/traits/boost-json/traits.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>

#include "audit.hpp"
#include "cluster.hpp"
#include "logging.hpp"
#include "patterns.hpp"
#include "platform.hpp"

namespace hardcharger {

namespace {

using Traits = jwt::traits::boost_json;
using chargewire::Error;
using chargewire::ErrorCode;

// User name under which a client sends a sign-in token as the password.
constexpr std::string_view kTokenUser = "token";

std::array<unsigned char, 32> Digest(std::string_view text) {
  std::array<unsigned char, 32> out{};
  unsigned int length = 0;
  EVP_Digest(text.data(), text.size(), out.data(), &length, EVP_sha256(), nullptr);
  return out;
}

// Compares digests, so neither timing nor length reveals where the inputs differ.
bool SameSecret(std::string_view a, std::string_view b) {
  const auto da = Digest(a);
  const auto db = Digest(b);
  return CRYPTO_memcmp(da.data(), db.data(), da.size()) == 0;
}

std::string ReadFile(const std::string& path) {
  std::ifstream in(PathFromUtf8(path));
  if (!in) {
    throw std::runtime_error("cannot read " + path);
  }
  std::stringstream contents;
  contents << in.rdbuf();
  return contents.str();
}

// A user name a client sent, for the log: cut at 256 bytes (it may be 64 MiB).
std::string LoggableName(std::string_view name) {
  constexpr std::size_t kMax = 256;
  if (name.size() <= kMax) return std::string(name);
  return std::string(name.substr(0, kMax)) + "... (" + std::to_string(name.size()) + " bytes)";
}

// One answer for every wrong credential, so a refusal never says which part was wrong.
Error Refused() {
  return Error(ErrorCode::kInvalidCredentials, "the user name or password is not correct");
}

// The login guard's refusal: the same for every user name, known or not.
Error RateLimited(int64_t retry_after_seconds) {
  return Error::RetryAfter(ErrorCode::kRateLimited, std::chrono::seconds(retry_after_seconds),
                           "too many failed sign-in attempts: try again in " +
                               std::to_string(retry_after_seconds) + " s");
}

Error TokenRefused() {
  return Error(ErrorCode::kInvalidCredentials, "the sign-in token is not accepted");
}

}  // namespace

authz::Identity IdentityOf(const chargewire::Principal& principal) {
  authz::Identity who;
  who.user_name = principal.name;
  who.superuser = principal.role == "admin";
  who.readonly = principal.role == "readonly";
  auto text = [&](const char* claim) -> std::string {
    const auto* value = principal.claims.if_contains(claim);
    return value && value->is_string() ? std::string(value->as_string()) : std::string();
  };
  who.credential = text("credential");
  // [{"catalog": "prod_*", "access": "read"}, ...]; a malformed rule grants nothing, and
  // so does a claim that is there but isn't a list (null, a string, one object): rules
  // with no rule in them, never no rules (which, for an administrator, is no limit).
  if (const auto* rules = principal.claims.if_contains("catalog_access")) {
    std::vector<authz::CatalogAccessRule> parsed;
    for (const auto& rule : rules->is_array() ? rules->as_array() : boost::json::array{}) {
      const auto* object = rule.if_object();
      const auto* catalog = object ? object->if_contains("catalog") : nullptr;
      const auto* access = object ? object->if_contains("access") : nullptr;
      parsed.push_back({catalog && catalog->is_string() ? std::string(catalog->as_string()) : std::string(),
                        access && access->is_string() ? std::string(access->as_string()) : "none"});
    }
    who.catalog_access = std::move(parsed);
  }
  who.scope_id = text("scope_id");
  // Only the cluster port's authenticator (a node's certificate) and the node's own minted
  // token carry it; a token minted for a user's fragments has it removed.
  who.cluster_node = who.superuser && principal.claims.contains("cluster_node");
  // Only a node's own minted token carries it (the client port refuses it: PortTokens).
  who.cluster_replay = principal.claims.contains("hardcharger_cluster_replay");
  who.certificate_thumbprint = principal.certificate_thumbprint;
  if (const auto* idp = principal.claims.if_contains("idp"); idp && idp->is_object()) {
    if (const auto* issuer = idp->as_object().if_contains("iss"); issuer && issuer->is_string()) {
      who.idp_issuer = std::string(issuer->as_string());
    }
    if (const auto* groups = idp->as_object().if_contains("groups"); groups && groups->is_array()) {
      for (const auto& group : groups->as_array()) {
        if (group.is_string()) who.idp_groups.emplace_back(group.as_string());
      }
    }
  }
  return who;
}

std::string AuthorityKey(const chargewire::Principal& principal,
                         const authz::AccessControl::TokenStanding& standing) {
  const authz::Identity who = IdentityOf(principal);
  boost::json::value rules;  // null: no catalog_access claim
  if (who.catalog_access) {
    boost::json::array list;
    for (const auto& rule : *who.catalog_access) list.push_back(boost::json::array{rule.catalog, rule.access});
    rules = std::move(list);
  }
  std::vector<std::string> groups = who.idp_groups;
  std::sort(groups.begin(), groups.end());
  groups.erase(std::unique(groups.begin(), groups.end()), groups.end());
  boost::json::array group_list;
  for (const auto& group : groups) group_list.emplace_back(group);
  // A JSON array: every value quoted and escaped, so no two lists serialize alike.
  const std::string canonical = boost::json::serialize(boost::json::array{
      "hardcharger-authority-1", principal.role, who.scope_id, std::move(rules), who.idp_issuer,
      std::move(group_list), standing.user_id, standing.tenant_id});
  const auto digest = Digest(canonical);
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  for (const unsigned char byte : digest) {
    out += kHex[byte >> 4];
    out += kHex[byte & 15];
  }
  return out;
}

Authenticator::Authenticator(const Config& config,
                             std::shared_ptr<authz::AccessControl> access,
                             std::function<chargewire::Principal(std::string_view)> server_tokens,
                             std::shared_ptr<Jwks> jwks, std::shared_ptr<LoginGuard> guard)
    : username_(config.admin_username),
      password_(config.admin_password),
      jwks_(std::move(jwks)),
      allowed_issuer_(config.token_allowed_issuer),
      allowed_audience_(config.token_allowed_audience),
      default_role_(config.token_default_role),
      groups_claim_(config.token_groups_claim),
      authorized_emails_(config.token_authorized_emails),
      auto_provision_users_(config.token_auto_provision_users),
      auto_provision_issuer_(config.token_auto_provision_issuer),
      log_level_(ParseLogLevel(config.auth_log_level)),
      access_(std::move(access)),
      server_tokens_(std::move(server_tokens)),
      mutual_tls_(!config.tls_cert.empty() && !config.mtls_ca_cert.empty() && config.mtls_certificate_sign_in),
      certificate_admins_(config.mtls_admin_identities),
      guard_(std::move(guard)) {
  if (!config.token_signature_verify_cert_path.empty()) {
    std::string pem = ReadFile(config.token_signature_verify_cert_path);
    // A certificate or a bare public key both work.
    verify_key_pem_ = pem.find("BEGIN CERTIFICATE") != std::string::npos
                          ? jwt::helper::extract_pubkey_from_cert(pem)
                          : pem;
  }
}

chargewire::Principal Authenticator::AuthenticatePassword(std::string_view username,
                                                       std::string_view password) {
  return AuthenticatePassword(username, password, chargewire::SignInContext{});
}

chargewire::Principal Authenticator::AuthenticatePassword(std::string_view username, std::string_view password,
                                                       const chargewire::SignInContext& context) {
  if (username == kTokenUser) {
    // A scoped token this server (or its cluster, sharing the secret key) handed out,
    // sent as the password of the user "token".
    if (access_ && server_tokens_) {
      std::optional<chargewire::Principal> scoped;
      try {
        auto principal = server_tokens_(password);
        if (principal.claims.contains("scope_id")) scoped = std::move(principal);
      } catch (const Error&) {
        // not one of this server's tokens: the sign-in token path decides
      }
      if (scoped) return *scoped;
    }
    if (AcceptsTokens()) return ExchangeToken(password);
  }
  // From here on a password is checked: the login guard decides first whether to check it.
  if (guard_) {
    if (context.forwarding_ignored) {
      // Once an hour: behind a proxy that isn't trusted, every client has the proxy's address.
      const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch()).count();
      int64_t last = forwarding_warned_ms_.load();
      if ((last == 0 || now - last > 3600 * 1000) && forwarding_warned_ms_.compare_exchange_strong(last, now)) {
        Log(LogLevel::kWarning,
            "a password sign-in carried X-Forwarded-For or Forwarded from an address that is not in "
            "trusted_proxies, without trusted_proxy_secret: the header is ignored, so failed sign-ins through "
            "that proxy count against the proxy's address. List the proxy in trusted_proxies, or have it send "
            "trusted_proxy_secret",
            {{"client_address", context.client_address}});
      }
    }
    const LoginGuard::Decision decision = guard_->Check(username, context.client_address);
    if (!decision.allowed) {
      LogAt(log_level_, LogLevel::kDebug, "sign-in refused before the password check: too many failed attempts",
            {{"user", LoggableName(username)}, {"method", "password"}, {"client_address", context.client_address},
             {"reason", decision.reason}, {"retry_after", std::to_string(decision.retry_after_seconds)}});
      throw RateLimited(decision.retry_after_seconds);
    }
  }
  // The attempt holds its place in the guard until recorded; an exception on the way (the
  // store too stale to decide) gives it back.
  struct Held {
    LoginGuard* guard;
    std::string_view user, address;
    bool done = false;
    ~Held() {
      if (guard && !done) guard->Release(user, address);
    }
  } held{guard_.get(), username, context.client_address};
  const bool user_ok = SameSecret(username, username_);
  const bool password_ok = SameSecret(password, password_);
  if (user_ok && password_ok) {
    held.done = true;
    if (guard_) guard_->RecordSuccess(username, context.client_address);
    LogAt(log_level_, LogLevel::kInfo, "signed in", {{"user", LoggableName(username)}, {"method", "password"}});
    return chargewire::Principal{std::string(username), "admin", "password", {}, {}, {}};
  }
  // A user of the access-control store (never under the administrator's name). The
  // token carries a fingerprint of the password, so changing it ends the token.
  if (access_) {
    // Also for the administrator's name with a wrong password (no store user may take
    // it, so this always refuses): every refusal then costs the same password check,
    // and timing does not say which name is the administrator's.
    auto store_user = access_->AuthenticatePassword(username, password);
    if (store_user && !user_ok && store_user->temporary_expired) {
      // The right password, but a temporary one set longer ago than
      // password_temporary_max_age_hours: neither a failure nor a sign-in. Said only to someone
      // who gave the right password.
      LogAt(log_level_, LogLevel::kInfo, "sign-in refused: the temporary password has expired",
            {{"user", store_user->user_name}, {"method", "password"}});
      throw Error(ErrorCode::kInvalidCredentials,
                  "the temporary password of user " + store_user->user_name + " has expired (it was set more than " +
                      std::to_string(store_user->temporary_max_age_hours) +
                      " hours ago): an administrator must set a new one");
    }
    // A password past password_max_age_days signs in like a temporary one: its session runs
    // nothing but the user's own change of it (SessionGuard::PasswordMustChange).
    if (store_user && !user_ok) {
      held.done = true;
      if (guard_) guard_->RecordSuccess(username, context.client_address);
      LogAt(log_level_, LogLevel::kInfo, "signed in",
            {{"user", store_user->user_name}, {"method", "password"}, {"role", "user"}});
      return chargewire::Principal{
          store_user->user_name, "user", "password", {{"credential", store_user->credential}}, {}, {}};
    }
  }
  held.done = true;
  if (guard_) guard_->RecordFailure(username, context.client_address);
  // The name is the client's, unauthenticated: cut, so a refusal can't fill the log.
  LogAt(log_level_, LogLevel::kInfo, "sign-in refused",
        {{"user", LoggableName(username)}, {"method", "password"}, {"client_address", context.client_address}});
  throw Refused();
}

chargewire::Principal Authenticator::ExchangeToken(std::string_view subject_token) {
  if (!AcceptsTokens()) {
    throw Error(ErrorCode::kInvalidCredentials, "this server does not accept sign-in tokens");
  }
  jwt::decoded_jwt<Traits> decoded = [&] {
    try {
      return jwt::decode<Traits>(std::string(subject_token));
    } catch (const std::exception&) {
      throw TokenRefused();
    }
  }();
  try {
    auto verifier = jwt::verify<Traits>();
    AllowSigningKey(decoded, verifier);
    if (!allowed_issuer_.empty()) verifier.with_issuer(allowed_issuer_);
    if (!allowed_audience_.empty()) verifier.with_audience(allowed_audience_);
    verifier.verify(decoded);
  } catch (const Error&) {
    throw;
  } catch (const std::exception& e) {
    LogAt(log_level_, LogLevel::kInfo, "sign-in token refused", {{"reason", e.what()}});
    throw TokenRefused();
  }

  chargewire::Principal principal;
  principal.auth_method = "token";
  principal.name = decoded.has_payload_claim("email")
                       ? decoded.get_payload_claim("email").as_string()
                       : (decoded.has_subject() ? decoded.get_subject() : "");
  if (principal.name.empty()) {
    throw TokenRefused();
  }
  // Which users a trusted issuer may sign in (globs such as *@example.com).
  if (!MatchesAnyIgnoringCase(authorized_emails_, principal.name)) {
    LogAt(log_level_, LogLevel::kInfo, "sign-in token names an unauthorized user", {{"user", principal.name}});
    throw Error(ErrorCode::kInvalidCredentials,
                "User '" + principal.name + "' is not authorized. Contact your administrator.");
  }
  if (decoded.has_payload_claim("role")) {
    principal.role = decoded.get_payload_claim("role").as_string();
  } else if (!default_role_.empty()) {
    principal.role = default_role_;
  } else {
    LogAt(log_level_, LogLevel::kInfo, "sign-in token has no role", {{"user", principal.name}});
    throw TokenRefused();
  }
  if (principal.role != "admin" && principal.role != "user" && principal.role != "readonly") {
    throw Error(ErrorCode::kInvalidCredentials, "unknown role '" + principal.role + "'");
  }
  if (decoded.has_payload_claim("catalog_access")) {
    principal.claims["catalog_access"] = decoded.get_payload_claim("catalog_access").to_json();
  }
  // The identity provider's groups (CREATE GROUP MAPPING turns them into roles): a list,
  // or one group as a plain string.
  if (decoded.has_payload_claim(groups_claim_)) {
    const auto value = decoded.get_payload_claim(groups_claim_).to_json();
    boost::json::array groups;
    if (value.is_array()) {
      for (const auto& group : value.as_array()) {
        if (group.is_string()) groups.push_back(group);
      }
    } else if (value.is_string()) {
      groups.push_back(value);
    }
    if (!groups.empty()) {
      principal.claims["idp"] = boost::json::object{
          {"iss", decoded.has_issuer() ? decoded.get_issuer() : std::string()},
          {"groups", std::move(groups)}};
    }
  }
  // Under access control a sign-in token signs in one of the store's users (the
  // administrator role aside); an administrator creates them with CREATE USER, or, with
  // token_auto_provision_users, the first sign-in of a token from that issuer does.
  if (access_ && principal.role != "admin") {
    const std::string issuer = decoded.has_issuer() ? decoded.get_issuer() : std::string();
    const std::string subject = decoded.has_subject() ? decoded.get_subject() : std::string();
    // Whether the provider vouches for the name: a first match records the token's identity
    // on the user only then. `email_verified` is a boolean, or the string "true" from
    // providers that send claims as strings.
    using TokenName = authz::AccessControl::TokenName;
    TokenName name_source = TokenName::kSubject;
    if (decoded.has_payload_claim("email")) {
      name_source = TokenName::kUnverifiedEmail;
      if (decoded.has_payload_claim("email_verified")) {
        const auto verified = decoded.get_payload_claim("email_verified").to_json();
        if ((verified.is_bool() && verified.as_bool()) || (verified.is_string() && verified.as_string() == "true")) {
          name_source = TokenName::kVerifiedEmail;
        }
      }
    }
    authz::AccessControl::TokenUser user;
    if (auto_provision_users_ && issuer == auto_provision_issuer_) {
      user = access_->ProvisionStoreUser(principal.name, principal.role, issuer, subject, name_source);
    } else {
      user = access_->RequireStoreUser(principal.name, issuer, subject, name_source);
    }
    // A user provisioned from a readonly token stays readonly, whatever later tokens say,
    // until an administrator removes its provisioned_role attribute.
    if (user.readonly) principal.role = "readonly";
  }
  LogAt(log_level_, LogLevel::kInfo, "signed in", {{"user", principal.name}, {"method", "token"},
                                                   {"role", principal.role}});
  return principal;
}

template <class Decoded, class Verifier>
void Authenticator::AllowSigningKey(const Decoded& decoded, Verifier& verifier) {
  if (jwks_ == nullptr) {
    verifier.allow_algorithm(jwt::algorithm::rs256(verify_key_pem_, "", "", ""));
    return;
  }
  // The provider says which of its keys signed the token; its JWK may fix the algorithm.
  if (!decoded.has_header_claim("kid")) {
    throw std::runtime_error("the token has no 'kid' header, which JWKS verification needs");
  }
  const Jwks::Key key = jwks_->Find(decoded.get_header_claim("kid").as_string());
  std::string algorithm = key.algorithm;
  if (algorithm.empty() && decoded.has_header_claim("alg")) algorithm = decoded.get_header_claim("alg").as_string();
  if (algorithm == "RS256" || algorithm.empty()) {
    verifier.allow_algorithm(jwt::algorithm::rs256(key.pem, "", "", ""));
  } else if (algorithm == "RS384") {
    verifier.allow_algorithm(jwt::algorithm::rs384(key.pem, "", "", ""));
  } else if (algorithm == "RS512") {
    verifier.allow_algorithm(jwt::algorithm::rs512(key.pem, "", "", ""));
  } else if (algorithm == "ES256") {
    verifier.allow_algorithm(jwt::algorithm::es256(key.pem, "", "", ""));
  } else if (algorithm == "ES384") {
    verifier.allow_algorithm(jwt::algorithm::es384(key.pem, "", "", ""));
  } else if (algorithm == "ES512") {
    verifier.allow_algorithm(jwt::algorithm::es512(key.pem, "", "", ""));
  } else {
    throw std::runtime_error("unsupported signing algorithm '" + algorithm + "'");
  }
}

chargewire::Principal Authenticator::AuthenticateCertificate(std::string_view identity,
                                                          const chargewire::ClientCertificate& certificate) {
  const std::string name(identity);
  LogFields audit{{"kind", "authentication"},
                  {"method", "client_certificate"},
                  {"certificate_identity", name},
                  {"certificate_subject", certificate.subject},
                  {"certificate_issuer", certificate.issuer},
                  {"certificate_serial", certificate.serial},
                  {"certificate_thumbprint", certificate.thumbprint}};
  auto signed_in = [&](const chargewire::Principal& principal) {
    LogAt(log_level_, LogLevel::kInfo, "signed in",
          {{"user", principal.name}, {"method", "client_certificate"}, {"role", principal.role},
           {"certificate_identity", name}});
    audit.emplace_back("status", "allowed");
    audit.emplace_back("user", principal.name);
    audit.emplace_back("role", principal.role);
    Audit(LogLevel::kInfo, "signed in with a client certificate", audit);
    return principal;
  };
  // A cluster node's certificate signs in on the cluster port alone (ClusterAuthenticator):
  // on this port it is nobody, whatever mtls_admin_identities or the store say.
  if (IsNodeIdentity(name)) {
    throw Error(ErrorCode::kUnknownCertificateIdentity,
                "the certificate's identity '" + name + "' is a cluster node's: nodes sign in on the cluster port");
  }
  // The administrator's certificate identities (compared ignoring ASCII case, as user
  // names are), with or without access control.
  for (const auto& admin : certificate_admins_) {
    // URI identities exactly, e-mail and CN ignoring ASCII case.
    if (chargewire::CertificateIdentitiesMatch(admin, name)) {
      // A store user of the same name would share the administrator's sessions (handles
      // belong to a principal by name): neither sign-in may be ambiguous.
      if (access_ && access_->CertificateUser(name)) {
        throw Error(ErrorCode::kUnknownCertificateIdentity,
                    "the client certificate's identity '" + name +
                        "' is both one of mtls_admin_identities and a user of the access-control "
                        "store; an administrator drops the user or removes the identity");
      }
      return signed_in(chargewire::Principal{admin, "admin", "client_certificate", {}, {}, {}});
    }
  }
  // A URI identity differing from an administrator identity only in case is another
  // identity (URI paths are case-sensitive): refused, saying so.
  if (chargewire::IsUriIdentity(name)) {
    for (const auto& admin : certificate_admins_) {
      if (admin.size() == name.size() &&
          std::equal(admin.begin(), admin.end(), name.begin(), [](char a, char b) {
            return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
          })) {
        throw Error(ErrorCode::kUnknownCertificateIdentity,
                    "the client certificate's URI identity '" + name + "' differs from '" + admin +
                        "' only in case; URI identities must match exactly");
      }
    }
  }
  // Under access control, one of the store's enabled users (a password is not needed).
  if (access_) {
    if (auto user = access_->CertificateUser(name)) {
      return signed_in(chargewire::Principal{*user, "user", "client_certificate", {}, {}, {}});
    }
  }
  // The SDK reports the refusal as a security event (logged and audited, rate-limited per
  // source, in main.cc): nothing is logged here, so refusals can't fill the disk.
  throw Error(ErrorCode::kUnknownCertificateIdentity,
              "the client certificate's identity '" + name + "' is not a user of this server" +
                  (access_ ? ". An administrator creates it with CREATE USER" : ""));
}

boost::json::array Authenticator::GrantTypes() {
  boost::json::array grants{"password"};
  if (AcceptsTokens()) {
    grants.push_back("token_exchange");
  }
  // Certificate sign-in, when some identity could use it.
  if (mutual_tls_ && (!certificate_admins_.empty() || access_)) {
    grants.push_back("client_certificate");
  }
  return grants;
}

}  // namespace hardcharger
