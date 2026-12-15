#include "config.hpp"

#include "platform.hpp"

#include <yaml-cpp/yaml.h>
#include <boost/json.hpp>
#include <duckdb/main/config.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
extern char** environ;
#endif

#include "authz/authz.hpp"
#include "chargewire/server.hpp"
#include "http_client.hpp"
#include "local_cluster.hpp"

namespace hardcharger {

namespace {

enum class Kind { kString, kInt, kBool, kList };

struct Option {
  std::string name;  // the YAML key; the flag is --name-with-dashes, the env HARDCHARGER_NAME
  Kind kind;
  std::string help;
  std::function<void(Config&, const std::string&)> set;
  std::function<std::string(const Config&)> get;  // the value as a flag would spell it
};

std::string Flag(const std::string& name) {
  std::string flag = "--" + name;
  std::replace(flag.begin(), flag.end(), '_', '-');
  return flag;
}

std::string EnvName(const std::string& name) {
  std::string env = "HARDCHARGER_" + name;
  std::transform(env.begin(), env.end(), env.begin(), [](unsigned char c) { return std::toupper(c); });
  return env;
}

std::string Lower(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
  return text;
}

// Instance creation also accepts unrecognized names for extensions to claim later.
// Only accept names in DuckDB's built-in registry here, resolving aliases before
// checking the server's policy and before resolving precedence across sources.
using DuckSettings = std::map<std::string, std::string>;
std::string DuckSettingName(std::string name) {
  static const std::regex valid("^[a-zA-Z_][a-zA-Z0-9_]{0,127}$");
  if (!std::regex_match(name, valid)) throw std::invalid_argument("invalid DuckDB setting name");
  name = Lower(name);
  auto option = duckdb::DBConfig::GetOptionByName(duckdb::Identifier(name));
  if (option) name = option->name;
  // DuckDB uses max_memory internally. Keep the same spelling as Hardcharger.
  if (name == "max_memory") name = "memory_limit";
  static const std::map<std::string, std::string> managed = {{"access_mode", "read_only"},
                                                             {"storage_compatibility_version", "storage_version"},
                                                             {"max_expression_depth", "max_sql_nesting"},
                                                             {"allow_unsigned_extensions", "allow_unsigned_extensions"},
                                                             {"schema", "default_schema"},
                                                             {"search_path", "default_schema"},
                                                             {"allow_unredacted_secrets", "block_unredacted_secrets"},
                                                             {"profiling_mode", "capture_query_profile"},
                                                             {"enable_profiling", "capture_query_profile"},
                                                             {"profiling_output", "capture_query_profile"}};
  if (auto it = managed.find(name); it != managed.end()) {
    throw std::invalid_argument("duckdb." + name + " is managed by Hardcharger. Use " + it->second + " instead");
  }
  // The parse guard, extension trust, access control, paths and logging are under
  // server control. Include the two private instance options outside DuckDB's registry.
  static const std::set<std::string> reserved = {
      "hardcharger_require_extension_repository_opt_in", "hardcharger_delay_query_progress",
      "active_grammar_extensions", "allow_parser_override_extension", "current_dialect", "dialect_compatibility_mode",
      "enable_external_access", "allowed_directories", "allowed_paths", "disabled_filesystems", "allowed_configs",
      "lock_configuration", "home_directory", "file_search_path", "allow_community_extensions",
      "allow_extension_repositories", "allow_extensions_metadata_mismatch", "allow_extensions_metadata_query",
      "custom_extension_repository", "autoinstall_extension_repository", "autoinstall_known_extensions",
      "autoload_known_extensions", "extension_directory", "extension_directories", "extension_repository_directory",
      "allow_persistent_secrets", "secret_directory", "default_secret_storage", "username", "password",
      "redact_http_logs",
      // Proxy URLs can include userinfo. Neither the URL nor its separate
      // credentials belong in Desktop's public list or the startup log.
      "http_proxy", "http_proxy_username", "http_proxy_password", "log_query_path", "logging_sink", "logging_storage",
      "enable_logging", "enable_progress_bar", "enable_progress_bar_print", "enable_legacy_parser",
      "custom_profiling_settings", "enable_http_logging", "http_logging_output"};
  if (reserved.contains(name) || name.starts_with("debug_")) {
    throw std::invalid_argument("duckdb." + name + " is managed by Hardcharger and cannot be configured here");
  }
  if (!option) throw std::invalid_argument("unknown DuckDB setting '" + name + "'");
  return name;
}

void DuckAssignment(DuckSettings& settings, const std::string& assignment) {
  const auto eq = assignment.find('=');
  if (eq == std::string::npos) throw std::invalid_argument("--duckdb needs setting=value");
  settings[DuckSettingName(assignment.substr(0, eq))] = assignment.substr(eq + 1);
}

// Discover unknown environment names too, so a misspelling fails at startup.
DuckSettings DuckEnvironment() {
  constexpr std::string_view prefix = "HARDCHARGER_DUCKDB_";
  DuckSettings settings;
  auto add = [&](const std::string& variable) {
    if (!variable.starts_with(prefix)) return;
    const auto name = DuckSettingName(variable.substr(prefix.size()));
    if (!settings.emplace(name, EnvUtf8(variable.c_str()).value_or("")).second) {
      throw std::invalid_argument("duplicate environment setting for duckdb." + name);
    }
  };
#ifdef _WIN32
  std::unique_ptr<wchar_t, decltype(&FreeEnvironmentStringsW)> block(GetEnvironmentStringsW(), FreeEnvironmentStringsW);
  if (!block) throw std::invalid_argument("could not read DuckDB settings from the environment");
  for (const wchar_t* entry = block.get(); *entry; entry += wcslen(entry) + 1) {
    std::wstring_view text(entry);
    auto name = text.substr(0, text.find(L'='));
    if (_wcsnicmp(entry, L"HARDCHARGER_DUCKDB_", prefix.size()) != 0) continue;
    std::string variable;
    for (wchar_t c : name) {
      if (c > 127) throw std::invalid_argument("invalid DuckDB setting name");
      variable += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    add(variable);
  }
#else
  for (char** entry = environ; entry && *entry; ++entry) {
    const std::string_view text(*entry);
    if (text.starts_with(prefix)) add(std::string(text.substr(0, text.find('='))));
  }
#endif
  return settings;
}

void ValidateDuckSettings(Loaded& loaded) {
  auto& config = loaded.config;
  if (config.duckdb.empty()) return;
  duckdb::DBConfig check;
  for (const auto& [name, value] : config.duckdb) {
    if (name == "memory_limit" && loaded.sources.contains("memory_limit")) {
      throw std::invalid_argument("set memory_limit or duckdb.memory_limit, not both");
    }
    if (name == "memory_limit" && value.empty()) throw std::invalid_argument("invalid value for duckdb.memory_limit");
    try {
      // The same conversion as duckdb_v2_instance_create_with_options. DuckDB's
      // diagnostic can contain the entire value, which must not reach stderr.
      if (value.find('\0') != std::string::npos) throw std::invalid_argument("NUL");
      check.SetOptionByName(duckdb::Identifier(name), duckdb::Value(value));
    } catch (const std::exception&) {
      throw std::invalid_argument("invalid value for duckdb." + name);
    }
    if (name == "memory_limit") config.memory_limit = value;
  }
}

bool ParseBool(const std::string& name, const std::string& value) {
  const std::string v = Lower(value);
  if (v == "1" || v == "true" || v == "yes" || v == "on") return true;
  if (v == "0" || v == "false" || v == "no" || v == "off" || v.empty()) return false;
  throw std::invalid_argument(name + " must be true or false, not '" + value + "'");
}

int64_t ParseInt(const std::string& name, const std::string& value) {
  try {
    std::size_t used = 0;
    const int64_t parsed = std::stoll(value, &used);
    if (used == value.size()) return parsed;
  } catch (const std::exception&) {
  }
  throw std::invalid_argument(name + " must be a whole number, not '" + value + "'");
}

std::string JoinList(const std::vector<std::string>& items) {
  std::string out;
  for (const auto& item : items) out += (out.empty() ? "" : ",") + item;
  return out;
}

std::vector<std::string> SplitList(const std::string& value) {
  std::vector<std::string> out;
  std::stringstream stream(value);
  std::string item;
  while (std::getline(stream, item, ',')) {
    const auto start = item.find_first_not_of(" \t");
    const auto end = item.find_last_not_of(" \t");
    if (start != std::string::npos) out.push_back(item.substr(start, end - start + 1));
  }
  return out;
}

// clang-format off
// Each expands to the option's setter and its getter. (windows.h defines a TEXT() of its own.)
#undef TEXT
#define TEXT(field) [](Config& c, const std::string& v) { c.field = v; }, \
                    [](const Config& c) { return c.field; }
#define NUMBER(field) [](Config& c, const std::string& v) { c.field = ParseInt(#field, v); }, \
                      [](const Config& c) { return std::to_string(c.field); }
#define FLAG(field) [](Config& c, const std::string& v) { c.field = ParseBool(#field, v); }, \
                    [](const Config& c) { return std::string(c.field ? "true" : "false"); }
#define LIST(field) [](Config& c, const std::string& v) { c.field = SplitList(v); }, \
                    [](const Config& c) { return JoinList(c.field); }
// clang-format on

const std::vector<Option>& Options() {
  static const std::vector<Option> options = {
      // Listener
      {"host", Kind::kString, "address to listen on", TEXT(host)},
      {"port", Kind::kInt, "port to listen on", NUMBER(port)},
      {"health_port", Kind::kInt, "plaintext port serving only /health (0: none)", NUMBER(health_port)},
      {"max_header_bytes", Kind::kInt, "largest request header block accepted, in bytes (0: 16384)",
       NUMBER(max_header_bytes)},
      {"max_result_partitions", Kind::kInt,
       "most partitions a result is split into for a client that reads them at once (1: never split)",
       NUMBER(max_result_partitions)},
      {"max_ingest_message_bytes", Kind::kInt,
       "most wire bytes per Arrow ingest message and expanded buffer bytes per batch (default: 64 MiB)",
       NUMBER(max_ingest_message_bytes)},
      {"web_ui", Kind::kBool, "serve the web UI at /ui on this port (a build that embeds it)", FLAG(web_ui)},
      {"web_ui_remote_servers", Kind::kBool,
       "let the web UI connect to other Hardcharger servers through this one (its Add server); "
       "off: the UI works with this server alone",
       FLAG(web_ui_remote_servers)},
      {"trusted_proxies", Kind::kList,
       "reverse proxies (CIDRs such as 10.0.0.0/8 or fd00::/8, or single addresses) whose "
       "X-Forwarded-For or Forwarded header names the client; from them, the client's address in "
       "logs, audit, sessions and the per-address browser sign-in bound is the rightmost forwarded "
       "hop that is not itself a trusted proxy. Never used for authentication or TLS. Empty: trust "
       "none (the TCP peer is the client)",
       LIST(trusted_proxies)},
      {"trusted_proxy_secret", Kind::kString,
       "a secret (at least 32 characters) a reverse proxy adds to each request in the "
       "X-Hardcharger-Proxy-Secret header: a request carrying it is read as from a trusted proxy "
       "(its X-Forwarded-For or Forwarded names the client), whatever its address; for a proxy whose "
       "address range other workloads share. Never used for authentication or TLS (prefer the "
       "environment variable)",
       TEXT(trusted_proxy_secret)},
      // TLS
      {"tls_cert", Kind::kString, "TLS certificate chain (PEM)", TEXT(tls_cert)},
      {"tls_key", Kind::kString, "TLS private key (PEM)", TEXT(tls_key)},
      {"mtls_ca_cert", Kind::kString, "CA (PEM) client certificates must chain to", TEXT(mtls_ca_cert)},
      {"mtls_require_client_cert", Kind::kBool,
       "refuse connections without a client certificate (false: they sign in another way)",
       FLAG(mtls_require_client_cert)},
      {"mtls_certificate_sign_in", Kind::kBool,
       "offer certificate sign-in (the client_certificate grant); off: certificates only admit connections",
       FLAG(mtls_certificate_sign_in)},
      {"mtls_crl_allow_missing_ca_crls", Kind::kBool,
       "accept a CA above the leaf that has no CRL in mtls_crl_file (default: refuse it)",
       FLAG(mtls_crl_allow_missing_ca_crls)},
      {"mtls_crl_file", Kind::kString,
       "certificate revocation lists (PEM) for client certificates; reloaded when the file changes",
       TEXT(mtls_crl_file)},
      {"mtls_identity_source", Kind::kString,
       "where certificate sign-in takes the identity from: san_email, san_uri or subject_cn",
       TEXT(mtls_identity_source)},
      {"mtls_admin_identities", Kind::kList, "client certificate identities that sign in as the administrator",
       LIST(mtls_admin_identities)},
      {"mtls_require_identity_match", Kind::kBool,
       "a password or token sign-in over a client certificate must be for its identity",
       FLAG(mtls_require_identity_match)},
      // Database
      {"database", Kind::kString, "DuckDB database file, or :memory:", TEXT(database)},
      {"read_only", Kind::kBool, "open the database read-only", FLAG(read_only)},
      {"memory_limit", Kind::kString, "DuckDB memory_limit, e.g. 8GB", TEXT(memory_limit)},
      {"duckdb", Kind::kList,
       "DuckDB startup settings, one setting=value per line. Repeat --duckdb setting=value, set "
       "HARDCHARGER_DUCKDB_<SETTING>, or use a duckdb mapping in YAML",
       [](Config& c, const std::string& v) { DuckAssignment(c.duckdb, v); },
       [](const Config&) { return std::string(); }},
      {"storage_version", Kind::kString, "DuckDB storage version for new databases", TEXT(storage_version)},
      {"allow_unsigned_extensions", Kind::kBool, "let DuckDB load unsigned extensions",
       FLAG(allow_unsigned_extensions)},
      {"init_sql_commands", Kind::kString, "SQL run at startup (before the file)", TEXT(init_sql_commands)},
      {"init_sql_commands_file", Kind::kString, "SQL file run at startup", TEXT(init_sql_commands_file)},
      {"default_catalog", Kind::kString,
       "the catalog every new session starts in, unless the client's session options name one "
       "(checked after the init SQL: the server refuses to start if it isn't attached). Unset, "
       "with default_schema unset too, an init SQL that ends in USE x or USE x.y sets where "
       "sessions start; else they start in the database's catalog. Under access control a user "
       "who may not see it starts where they would without it",
       TEXT(default_catalog)},
      {"default_schema", Kind::kString,
       "the schema every new session starts in, in default_catalog (or, without it, in the "
       "database's catalog), unless the client's session options name one; the server refuses "
       "to start if it doesn't exist",
       TEXT(default_schema)},
      {"result_batch_rows", Kind::kInt, "most rows per Arrow batch in a result", NUMBER(result_batch_rows)},
      // Authentication
      {"admin_username", Kind::kString, "the administrator's user name", TEXT(admin_username)},
      {"admin_password", Kind::kString, "the administrator's password (prefer the environment variable)",
       TEXT(admin_password)},
      {"secret_key", Kind::kString, "key that signs access tokens; share it across replicas", TEXT(secret_key)},
      {"token_lifetime_seconds", Kind::kInt, "access token lifetime", NUMBER(token_lifetime_seconds)},
      {"allow_cross_instance_tokens", Kind::kBool, "accept tokens issued by other replicas",
       FLAG(allow_cross_instance_tokens)},
      {"token_signature_verify_cert_path", Kind::kString, "PEM key or certificate that verifies sign-in tokens",
       TEXT(token_signature_verify_cert_path)},
      {"token_allowed_issuer", Kind::kString, "required issuer of sign-in tokens", TEXT(token_allowed_issuer)},
      {"token_allowed_audience", Kind::kString, "required audience of sign-in tokens", TEXT(token_allowed_audience)},
      {"token_default_role", Kind::kString, "role for sign-in tokens without one", TEXT(token_default_role)},
      {"token_groups_claim", Kind::kString, "sign-in token claim listing the user's identity-provider groups",
       TEXT(token_groups_claim)},
      {"token_authorized_emails", Kind::kList, "users a sign-in token may name (globs, case-insensitive; *: anyone)",
       LIST(token_authorized_emails)},
      {"token_jwks_uri", Kind::kString, "JWKS of the identity provider whose ID tokens sign users in",
       TEXT(token_jwks_uri)},
      {"token_issuer_ca_file", Kind::kString,
       "PEM file of CA certificates trusted, in addition to the system's, for the HTTPS calls to "
       "the identity provider (OpenID discovery, JWKS, the OAuth token endpoint) and nothing else: "
       "a provider whose certificate a private CA issued",
       TEXT(token_issuer_ca_file)},
      {"token_auto_provision_users", Kind::kBool,
       "under access control, a verified sign-in token from token_auto_provision_issuer whose "
       "user the store lacks creates it on first sign-in (no password, no grants; the token's "
       "role in its provisioned_role attribute, readonly staying readonly); admin tokens and "
       "existing users (a disabled one stays disabled) are unchanged",
       FLAG(token_auto_provision_users)},
      {"token_auto_provision_issuer", Kind::kString,
       "the issuer (iss) whose sign-in tokens token_auto_provision_users provisions users for "
       "(default: token_allowed_issuer)",
       TEXT(token_auto_provision_issuer)},
      // Browser sign-in
      {"oauth_client_id", Kind::kString, "OAuth client id; set, browser sign-in is offered (Chargewire oauth_browser)",
       TEXT(oauth_client_id)},
      {"oauth_client_secret", Kind::kString, "OAuth client secret (prefer the environment variable)",
       TEXT(oauth_client_secret)},
      {"oauth_scopes", Kind::kString, "OAuth scopes requested", TEXT(oauth_scopes)},
      {"oauth_base_url", Kind::kString,
       "the server's public URL, for the redirect URI (default http(s)://localhost:<port>)", TEXT(oauth_base_url)},
      {"oauth_redirect_uri", Kind::kString,
       "redirect URI registered with the provider (default <base url>/chargewire/v1/auth/oauth/callback)",
       TEXT(oauth_redirect_uri)},
      {"oauth_instance_id", Kind::kString, "prefix of the OAuth state, for a shared callback proxy",
       TEXT(oauth_instance_id)},
      {"oauth_provider_name", Kind::kString, "the identity provider's name for people (\"Sign in with <name>\")",
       TEXT(oauth_provider_name)},
      {"oauth_max_flows", Kind::kInt, "browser sign-ins in progress at once", NUMBER(oauth_max_flows)},
      // Failed password sign-ins
      {"login_lockout_threshold", Kind::kInt,
       "failed password sign-ins of one user from one client address that lock that pair for "
       "login_lockout_seconds (other addresses still sign in). 0: never lock",
       NUMBER(login_lockout_threshold)},
      {"login_lockout_seconds", Kind::kInt, "how long a (user, client address) lock lasts",
       NUMBER(login_lockout_seconds)},
      {"login_failure_window_seconds", Kind::kInt,
       "a failure count is forgotten once this long has passed since its last failure",
       NUMBER(login_failure_window_seconds)},
      {"login_user_backoff_after", Kind::kInt,
       "failed sign-ins of one user (from any address) after which its attempts are spaced by a "
       "growing delay, never a lock. 0: no per-user delay",
       NUMBER(login_user_backoff_after)},
      {"login_address_backoff_after", Kind::kInt,
       "failed sign-ins from one client address (any users) after which its attempts are spaced by a "
       "growing delay. 0: no per-address delay",
       NUMBER(login_address_backoff_after)},
      {"login_backoff_base_seconds", Kind::kInt, "the first delay; each further failure doubles it",
       NUMBER(login_backoff_base_seconds)},
      {"login_backoff_max_seconds", Kind::kInt, "the longest delay (0: no delays at all)",
       NUMBER(login_backoff_max_seconds)},
      {"login_known_address_days", Kind::kInt,
       "a client address a user signed in from within this many days skips the per-user and "
       "per-address delays (not a lock). 0: no address skips them",
       NUMBER(login_known_address_days)},
      // Passwords
      {"password_min_length", Kind::kInt,
       "characters a password set by CREATE USER or ALTER USER needs (existing passwords keep working)",
       NUMBER(password_min_length)},
      {"password_min_character_classes", Kind::kInt,
       "kinds of characters (lowercase, uppercase, digits, others) a new password needs, 0 to 4",
       NUMBER(password_min_character_classes)},
      {"password_max_age_days", Kind::kInt,
       "days after which a store user's password must be changed: it still signs in, but its session "
       "runs only ALTER USER CURRENT_USER ... REPLACE until it is (0: never; a password set before 2.14 "
       "never expires)",
       NUMBER(password_max_age_days)},
      {"password_temporary_max_age_hours", Kind::kInt,
       "hours after which a temporary password (one a help desk or an administrator's EXPIRE set) "
       "stops signing in; an administrator then sets a new one (0: no limit)",
       NUMBER(password_temporary_max_age_hours)},
      // Sessions
      {"max_sessions", Kind::kInt, "most non-admin sessions at once (0: unlimited)", NUMBER(max_sessions)},
      {"session_idle_timeout", Kind::kInt,
       "a session is evicted within 5 s after this many seconds since its last response ended (0: never), "
       "unless an ingest of it is in progress, a result of it is being read, a request is "
       "waiting on a statement of it, or it holds a retained result that hasn't expired "
       "(result_retention_seconds); a statement still running is then cancelled and its "
       "transaction rolled back, so a client that died mid-write doesn't hold the write's "
       "transaction open for as long as it runs. With 0, a dead client's session and its open "
       "transaction live until the server restarts (or KILL SESSION)",
       NUMBER(session_idle_timeout)},
      {"idle_in_transaction_session_timeout", Kind::kInt,
       "a session that holds a transaction open (BEGIN, or autocommit off) with nothing "
       "running and no request for this many seconds is ended, within 5 s, and its transaction "
       "rolled back (0: never), as PostgreSQL's setting of the same name does; its next request "
       "gets session_ended with reason idle_in_transaction. SET [GLOBAL] "
       "hardcharger.idle_in_transaction_session_timeout changes it at runtime",
       NUMBER(idle_in_transaction_session_timeout)},
      {"result_retention_seconds", Kind::kInt,
       "seconds a retained result (resumable, readable again) is kept after its statement ends, "
       "from 1 to 2592000 (30 days); its statement document's expires_at says until when",
       NUMBER(result_retention_seconds)},
      // Statements
      {"query_timeout_seconds", Kind::kInt, "default statement timeout (0: none)", NUMBER(query_timeout_seconds)},
      {"max_sql_nesting", Kind::kInt,
       "the deepest nesting a statement may have (brackets, subqueries, chained operators, dotted names; a "
       "FROM clause may name four times as many tables): DuckDB's max_expression_depth is set to it, and no "
       "session can raise that setting past it. 0: what the 8 MB stack of the threads that run statements "
       "takes, 1000 on every platform",
       NUMBER(max_sql_nesting)},
      {"max_joined_tables", Kind::kInt,
       "the most tables one FROM clause may join (a derived table or a CTE counts as one; all of a statement's "
       "FROM clauses together may join eight times as many); a statement that joins more is refused before DuckDB "
       "plans it, naming this option. DuckDB's time to choose a join order grows steeply with the tables (hundreds "
       "take minutes) and neither a statement timeout nor a cancel interrupts it. 0: no limit",
       NUMBER(max_joined_tables)},
      {"enable_sql_auto_complete", Kind::kBool,
       "turn on DuckDB's autocomplete functions (sql_auto_complete, sql_tokenize, check_peg_parser, "
       "duckdb_format_sql), for administrators only: their time grows exponentially with the brackets their "
       "input leaves open, and nothing interrupts them. Off (the default), they are refused to everyone",
       FLAG(enable_sql_auto_complete)},
      {"print_queries", Kind::kBool, "log every statement", FLAG(print_queries)},
      {"rbac_store_uri", Kind::kString,
       "turn on role-based access control, with users, roles and grants kept in "
       "this PostgreSQL database (postgresql://user:password@host/db or 'host=... dbname=...'), "
       "which every replica of a cluster names; or, for development or a server that will only "
       "ever run one replica, in a DuckDB file of its own (duckdb:/path/to/rbac.duckdb, or a path "
       "ending in .duckdb), which one server alone may open. Use PostgreSQL in production",
       TEXT(rbac_store_uri)},
      {"rbac_opa_url", Kind::kString,
       "also ask this Open Policy Agent decision URL about every store user's "
       "session and statement; only {\"result\": true} lets them run",
       TEXT(rbac_opa_url)},
      {"rbac_opa_timeout_ms", Kind::kInt, "how long to wait for the policy service (no answer refuses)",
       NUMBER(rbac_opa_timeout_ms)},
      {"rbac_store_timeout_seconds", Kind::kInt,
       "the longest one access-control store round trip may take, from 1 to 300: a store that does "
       "not answer in time fails the statement that needed it (access control store unavailable: "
       "timed out after N s) and what it was doing is rolled back. For PostgreSQL it also sets libpq's "
       "connect_timeout, TCP keepalives, tcp_user_timeout and the session's statement_timeout, each "
       "unless the connection string sets it",
       NUMBER(rbac_store_timeout_seconds)},
      {"rbac_store_startup_timeout_seconds", Kind::kInt,
       "at startup, how long to keep trying to open the access-control store when it can't be reached "
       "yet (PostgreSQL still starting, a failover, a refused or timed-out connection, too many "
       "connections), from 0 to 3600: the server waits 0.5 s, 1 s, 2 s and so on, up to 10 s, between "
       "attempts and logs each, then exits with the last error. Errors a retry can't fix (a wrong "
       "password, a missing database, a bad connection string) end startup at once. Only startup "
       "waits: a statement that needs the store still fails after rbac_store_timeout_seconds. "
       "0: one attempt",
       NUMBER(rbac_store_startup_timeout_seconds)},
      {"rbac_max_snapshot_age_seconds", Kind::kInt,
       "while the store does not answer, sign-ins and statements go on with the last users, roles and "
       "grants it gave (a warning is logged, and hardcharger_rbac_snapshot_age_seconds says how old they "
       "are); past this many seconds every principal but the administrator is refused until it answers "
       "again (fail closed). 0: no limit (stay available)",
       NUMBER(rbac_max_snapshot_age_seconds)},
      {"rbac_store_shared", Kind::kBool,
       "let clusters with different cluster_ids share one store, and with it their users, roles and "
       "grants (grants name catalogs, so a grant on one cluster's catalog applies to another's catalog "
       "of that name). Off: the store records the first cluster_id that opens it and refuses any other",
       FLAG(rbac_store_shared)},
      {"audit_chain_key", Kind::kString,
       "key that seals access-control audit records into a tamper-evident chain "
       "(HMAC-SHA256; unset: SHA-256); --verify-audit-log FILE checks a JSON log",
       TEXT(audit_chain_key)},
      // Apache Ranger (opt-in): unset, the native store decides everything.
      {"rbac_ranger_url", Kind::kString,
       "let Apache Ranger decide data access: the Ranger Admin URL (https://ranger.example.com:6182) whose policies "
       "for "
       "rbac_ranger_service_name (both required) grant and deny object and column access and supply row filters "
       "and masks. The store keeps users, credentials, tenants, system privileges and SYSTEM ADMIN; object GRANT "
       "and REVOKE, and row and masking policy DDL, are refused. Needs rbac_store_uri. Unset: the native store "
       "decides everything",
       TEXT(rbac_ranger_url)},
      {"rbac_ranger_service_name", Kind::kString,
       "the Ranger service (of the hardcharger service type) whose policies apply", TEXT(rbac_ranger_service_name)},
      {"rbac_ranger_cluster_name", Kind::kString,
       "the cluster name sent to Ranger Admin and put in audit events (Ranger's cluster_name)",
       TEXT(rbac_ranger_cluster_name)},
      {"rbac_ranger_username", Kind::kString,
       "user for HTTP Basic authentication to Ranger Admin (with rbac_ranger_password)", TEXT(rbac_ranger_username)},
      {"rbac_ranger_password", Kind::kString, "password for rbac_ranger_username (prefer the environment variable)",
       TEXT(rbac_ranger_password)},
      {"rbac_ranger_ca_file", Kind::kString,
       "PEM CA bundle that verifies Ranger Admin's certificate (default: the system's)", TEXT(rbac_ranger_ca_file)},
      {"rbac_ranger_client_cert", Kind::kString,
       "PEM client certificate presented to Ranger Admin (mutual TLS, with rbac_ranger_client_key)",
       TEXT(rbac_ranger_client_cert)},
      {"rbac_ranger_client_key", Kind::kString, "PEM private key of rbac_ranger_client_cert",
       TEXT(rbac_ranger_client_key)},
      {"rbac_ranger_poll_interval_ms", Kind::kInt,
       "how often to ask Ranger Admin for changed policies, roles and user groups, from 100 ms: a change takes "
       "effect within one interval",
       NUMBER(rbac_ranger_poll_interval_ms)},
      {"rbac_ranger_timeout_ms", Kind::kInt,
       "the longest one request to Ranger Admin or to the Ranger audit store may take (0: 10000)",
       NUMBER(rbac_ranger_timeout_ms)},
      {"rbac_ranger_cache_dir", Kind::kString,
       "directory keeping the last policies Ranger Admin gave (owner-only), so a restart while it is down "
       "still enforces them. Empty: no cache, and store users are refused until Ranger Admin answers",
       TEXT(rbac_ranger_cache_dir)},
      {"rbac_ranger_max_policy_age_seconds", Kind::kInt,
       "while Ranger Admin does not answer, statements go on with the last policies it gave; past this many "
       "seconds every principal but the administrator is refused until it answers again (fail closed). "
       "0: no limit",
       NUMBER(rbac_ranger_max_policy_age_seconds)},
      {"rbac_ranger_native_roles_as_ranger_roles", Kind::kBool,
       "also match a user's native roles (granted in the store) against the roles Ranger policies name, "
       "as if they were Ranger roles; helps a migration from native grants",
       FLAG(rbac_ranger_native_roles_as_ranger_roles)},
      {"rbac_ranger_audit_url", Kind::kString,
       "send every data-access decision Ranger made to Ranger's audit store, where Ranger Admin's Audit tab shows "
       "it: a Solr collection URL (http://solr.example.com:8983/solr/ranger_audits) or an Elasticsearch index URL "
       "(http://es.example.com:9200/ranger_audits), per rbac_ranger_audit_type. Empty: none (the native audit log is "
       "kept "
       "either way)",
       TEXT(rbac_ranger_audit_url)},
      {"rbac_ranger_audit_type", Kind::kString, "the audit store behind rbac_ranger_audit_url: solr or elasticsearch",
       TEXT(rbac_ranger_audit_type)},
      {"rbac_ranger_audit_username", Kind::kString, "user for HTTP Basic authentication to the audit store",
       TEXT(rbac_ranger_audit_username)},
      {"rbac_ranger_audit_password", Kind::kString,
       "password for rbac_ranger_audit_username (prefer the environment variable)", TEXT(rbac_ranger_audit_password)},
      {"rbac_ranger_audit_ca_file", Kind::kString,
       "PEM CA bundle that verifies the audit store's certificate (default: the system's)",
       TEXT(rbac_ranger_audit_ca_file)},
      {"rbac_ranger_audit_client_cert", Kind::kString,
       "PEM client certificate presented to the audit store (mutual TLS)", TEXT(rbac_ranger_audit_client_cert)},
      {"rbac_ranger_audit_client_key", Kind::kString, "PEM private key of rbac_ranger_audit_client_cert",
       TEXT(rbac_ranger_audit_client_key)},
      {"rbac_ranger_audit_batch_size", Kind::kInt, "most audit events sent in one request, from 1 to 10000",
       NUMBER(rbac_ranger_audit_batch_size)},
      {"rbac_ranger_audit_flush_ms", Kind::kInt,
       "how long audit events may wait to be sent, from 10 ms (a full batch goes at once)",
       NUMBER(rbac_ranger_audit_flush_ms)},
      {"rbac_ranger_audit_queue_capacity", Kind::kInt,
       "most audit events held in memory waiting to be sent; past it new events are dropped (counted in "
       "hardcharger_ranger_audit_events_total{result=\"dropped\"}), never waited for",
       NUMBER(rbac_ranger_audit_queue_capacity)},
      {"rbac_ranger_audit_spool_dir", Kind::kString,
       "directory where audit events wait (owner-only) while the audit store is down, sent oldest first once it "
       "answers, across restarts too. Empty: events it does not take are dropped",
       TEXT(rbac_ranger_audit_spool_dir)},
      {"rbac_ranger_audit_spool_max_mb", Kind::kInt,
       "the largest the audit spool may grow, in MiB (at least 1); events past it are dropped",
       NUMBER(rbac_ranger_audit_spool_max_mb)},
      {"max_concurrent_statements", Kind::kInt, "statements that run at once; more wait in a queue (0: no queue)",
       NUMBER(max_concurrent_statements)},
      {"max_queued_statements", Kind::kInt, "statements that may wait (-1: 8 x concurrency; 0: unbounded)",
       NUMBER(max_queued_statements)},
      {"max_queue_wait", Kind::kInt, "seconds a statement may wait (-1: 300; 0: forever)", NUMBER(max_queue_wait)},
      {"admin_bypass_queue_default", Kind::kBool,
       "admin sessions skip the queue unless they SET hardcharger.bypass_queue = false",
       FLAG(admin_bypass_queue_default)},
      // Guards
      {"block_sensitive_paths", Kind::kBool, "keep credential and system files from every statement, admins' included",
       FLAG(block_sensitive_paths)},
      {"sensitive_paths", Kind::kList, "more paths no statement may open, list or write (comma-separated)",
       LIST(sensitive_paths)},
      {"block_unredacted_secrets", Kind::kBool, "refuse SET allow_unredacted_secrets, even for admins",
       FLAG(block_unredacted_secrets)},
      {"cluster_id", Kind::kString, "UUID shared by the replicas of one cluster", TEXT(cluster_id)},
      {"cluster_enabled", Kind::kBool,
       "enable the configured cluster listener and membership; false keeps cluster settings dormant (restart required)",
       FLAG(cluster_enabled)},
      {"cluster_node_name", Kind::kString,
       "this node's stable name in the cluster, as its node certificate names it (empty: the host name)",
       TEXT(cluster_node_name)},
      {"cluster_port", Kind::kInt,
       "port of the node-to-node listener, through which the cluster's nodes see each other (0: none)",
       NUMBER(cluster_port)},
      {"cluster_advertise_url", Kind::kString,
       "the URL peers reach this node's cluster port at (empty: https://<host name>:<cluster_port>)",
       TEXT(cluster_advertise_url)},
      {"cluster_client_url", Kind::kString,
       "the base URL clients reach this node's client port at (https://host:port/chargewire): a client that asks "
       "reads this node's share of a distributed scan straight from it (empty: through the coordinator)",
       TEXT(cluster_client_url)},
      {"cluster_ca_cert", Kind::kString,
       "CA (PEM) every node certificate chains to; the cluster port accepts nothing else", TEXT(cluster_ca_cert)},
      {"cluster_cert", Kind::kString,
       "this node's certificate chain (PEM), with the SAN URI hardcharger://<cluster_id>/<node name>",
       TEXT(cluster_cert)},
      {"cluster_key", Kind::kString, "this node's private key (PEM)", TEXT(cluster_key)},
      {"cluster_identity_source", Kind::kString,
       "where a node certificate carries the node's identity: san_uri (hardcharger://<cluster_id>/<node>) or "
       "subject_cn (the node's name as the certificate's CN)",
       TEXT(cluster_identity_source)},
      {"cluster_crl_file", Kind::kString,
       "PEM CRLs for node certificates, reloaded when the file changes (empty: none)", TEXT(cluster_crl_file)},
      {"cluster_insecure_peers", Kind::kBool,
       "development only: a plaintext cluster port, nodes trusted on the shared secret_key alone",
       FLAG(cluster_insecure_peers)},
      {"cluster_peers", Kind::kList,
       "the other nodes' cluster URLs (comma-separated), for a cluster without a PostgreSQL store",
       LIST(cluster_peers)},
      {"local_cluster", Kind::kInt,
       "start a cluster of this many nodes on this machine for trying distributed queries: this server and "
       "N-1 workers it runs as child processes on 127.0.0.1, with a throwaway cluster CA (0: off; 2 to 8)",
       NUMBER(local_cluster)},
      {"local_cluster_directory", Kind::kString,
       "where a local cluster keeps its certificates, workers' files and sample data (empty: "
       "<database>-local-cluster beside the database, or the temp directory for an in-memory database)",
       TEXT(local_cluster_directory)},
      {"cluster_role", Kind::kString,
       "what this node does for the cluster: coordinator (takes clients), worker (runs fragments) or both",
       TEXT(cluster_role)},
      {"cluster_heartbeat_seconds", Kind::kInt,
       "how often a node records itself in the cluster and reads the others (1-60)", NUMBER(cluster_heartbeat_seconds)},
      {"cluster_exchange_port", Kind::kInt,
       "the port of this node's exchange connections (node-to-node rows of distributed statements, mutual TLS "
       "with the cluster's node certificates); 0: any free port, which the nodes tell each other",
       NUMBER(cluster_exchange_port)},
      {"cluster_exchange_mode", Kind::kString,
       "how exchanged rows travel between nodes: direct (node-to-node connections on the exchange port), "
       "object_store (through cluster_exchange_location; nodes never connect to each other) or auto "
       "(object_store when a node can't reach another's exchange port)",
       TEXT(cluster_exchange_mode)},
      {"cluster_exchange_location", Kind::kString,
       "where object_store exchanges write: an s3://, gs:// or azure:// URL prefix (the server's own DuckDB "
       "secrets give the credentials) or a local directory every node shares; the same on every node",
       TEXT(cluster_exchange_location)},
      {"cluster_exchange_object_wait_seconds", Kind::kInt,
       "how long a consuming stage waits for the producing stage's output in object storage (1-86400)",
       NUMBER(cluster_exchange_object_wait_seconds)},
      {"cluster_exchange_object_retention_hours", Kind::kInt,
       "statement prefixes in cluster_exchange_location older than this are removed by the sweeper (1-8760)",
       NUMBER(cluster_exchange_object_retention_hours)},
      {"cluster_distribution", Kind::kString,
       "run a statement across the cluster's nodes when the planner can (auto), never (off), or fail one it "
       "can't (force); SET hardcharger.distribution changes it per session",
       TEXT(cluster_distribution)},
      {"cluster_distribution_admission_timeout", Kind::kInt,
       "seconds a statement may wait for distributed capacity across nodes and retries (0: unlimited)",
       NUMBER(cluster_distribution_admission_timeout)},
      {"cluster_spill_directory", Kind::kString,
       "parent directory for private distributed stage/exchange spill files (empty: server scratch); "
       "SET GLOBAL hardcharger.cluster_spill_directory changes it while no stages are retained",
       TEXT(cluster_spill_directory)},
      {"cluster_stage_memory_bytes", Kind::kInt,
       "a cap on the staged rows a node holds for distributed statements; past "
       "it they spill to private Arrow files under cluster_spill_directory (0: no cap of their own: they live in "
       "the engine's buffer pool, under the memory limit, and DuckDB evicts them to its temp_directory)",
       NUMBER(cluster_stage_memory_bytes)},
      {"cluster_stream_idle_seconds", Kind::kInt,
       "how long a node keeps a result stream another node reads without that node taking any of it "
       "(1-86400); a reader that is held back takes a little of each stream a quarter of that time apart, "
       "so only the stream of a reader that is gone is dropped",
       NUMBER(cluster_stream_idle_seconds)},
      {"cluster_node_timeout_seconds", Kind::kInt,
       "how long a node that other nodes wait for (its rows, its answer) may not answer on its cluster port, or "
       "send nothing on its exchange connections, before they give it up and the statement fails or runs its part "
       "elsewhere (2-3600); a node that computes for long still answers and is waited for",
       NUMBER(cluster_node_timeout_seconds)},
      {"cluster_write_orphan_lease_seconds", Kind::kInt,
       "the files the nodes wrote for a distributed INSERT or CREATE TABLE AS that never committed (its "
       "coordinator stopped) are removed from the lake once they are this old (2-31536000); a write that takes "
       "longer than half of it to write its files fails rather than commit",
       NUMBER(cluster_write_orphan_lease_seconds)},
      {"cluster_exchange_bloom_max_bytes", Kind::kInt,
       "Maximum bytes per exchange Bloom filter (8192 to 67108864, rounded down to a power of two).",
       NUMBER(cluster_exchange_bloom_max_bytes)},
      // Operations
      {"log_level", Kind::kString, "debug, info, warning or error", TEXT(log_level)},
      {"log_format", Kind::kString, "text or json", TEXT(log_format)},
      {"log_file", Kind::kString, "log destination (empty: stderr; -: stdout)", TEXT(log_file)},
      {"log_emoji", Kind::kString,
       "mark text log lines' levels with emoji: auto (only on a UTF-8 terminal), always or never; "
       "JSON lines never have them",
       TEXT(log_emoji)},
      {"banner", Kind::kBool,
       "print the startup banner (versions and URLs) in a text log; --no-banner or "
       "HARDCHARGER_NO_BANNER=true turns it off",
       FLAG(banner)},
      {"query_log_level", Kind::kString, "level of statement log lines", TEXT(query_log_level)},
      {"auth_log_level", Kind::kString, "level of sign-in log lines", TEXT(auth_log_level)},
      {"session_log_level", Kind::kString, "level of session log lines", TEXT(session_log_level)},
      {"graceful_shutdown", Kind::kBool, "on the first stop signal, let running work finish (false: stop at once)",
       FLAG(graceful_shutdown)},
      {"shutdown_grace_period_seconds", Kind::kInt, "how long a graceful shutdown waits for running work (0: forever)",
       NUMBER(shutdown_grace_period_seconds)},
      {"stop_on_stdin_close", Kind::kBool,
       "stop (as the first stop signal would) when standard input reaches its end: for a "
       "parent process that holds the server's stdin open and may die without stopping it",
       FLAG(stop_on_stdin_close)},
      {"health_check_query", Kind::kString, "SQL the health check runs", TEXT(health_check_query)},
      {"health_check_interval_seconds", Kind::kInt, "seconds between health checks",
       NUMBER(health_check_interval_seconds)},
      {"health_check_staleness_seconds", Kind::kInt, "age at which the last check no longer counts (0: 3 x interval)",
       NUMBER(health_check_staleness_seconds)},
      {"cors_origins", Kind::kList, "browser origins allowed to call the server", LIST(cors_origins)},
      // Instrumentation
      {"enable_instrumentation", Kind::kBool, "record sessions, statements and executions in SQL tables",
       FLAG(enable_instrumentation)},
      {"instrumentation_db_path", Kind::kString,
       "DuckDB file for the instrumentation tables (default: next to the database), for "
       "development or a single server",
       TEXT(instrumentation_db_path)},
      {"instrumentation_catalog", Kind::kString,
       "keep them instead in this PostgreSQL catalog, which the init SQL attaches and several "
       "servers may share (DuckLake and other catalogs are refused). Use PostgreSQL in production",
       TEXT(instrumentation_catalog)},
      {"instrumentation_schema", Kind::kString, "schema for them in that catalog", TEXT(instrumentation_schema)},
      // Catalog logging
      {"enable_catalog_logging", Kind::kBool, "also write every log line to a logs table",
       FLAG(enable_catalog_logging)},
      {"log_catalog_db_path", Kind::kString, "DuckDB file for the logs table (default: next to the database)",
       TEXT(log_catalog_db_path)},
      {"log_catalog", Kind::kString, "an attached catalog (DuckLake, PostgreSQL) for it instead", TEXT(log_catalog)},
      {"log_schema", Kind::kString, "schema for it in that catalog", TEXT(log_schema)},
      {"instance_tag", Kind::kString, "JSON object recorded with this instance", TEXT(instance_tag)},
      {"capture_query_profile", Kind::kString,
       "record DuckDB's query profile with each execution: off, standard or detailed", TEXT(capture_query_profile)},
      // Metrics
      {"enable_metrics", Kind::kBool,
       "collect runtime metrics and serve /metrics (default: on when metrics_port or "
       "metrics_bind_address is set)",
       FLAG(enable_metrics)},
      {"metrics_port", Kind::kInt, "port serving /metrics (0: none, metrics in SQL only); setting it turns metrics on",
       NUMBER(metrics_port)},
      {"metrics_bind_address", Kind::kString, "address /metrics listens on; setting it turns metrics on",
       TEXT(metrics_bind_address)},
  };
  return options;
}

// The reference's sections: each group starts at the named option and runs until the next
// group's first option, in Options()' order.
const std::vector<std::pair<std::string, std::string>>& Groups() {
  static const std::vector<std::pair<std::string, std::string>> groups = {
      {"host", "Listener"},
      {"tls_cert", "TLS"},
      {"database", "Database"},
      {"admin_username", "Authentication"},
      {"oauth_client_id", "Browser sign-in"},
      {"max_sessions", "Sessions"},
      {"query_timeout_seconds", "Statements"},
      {"rbac_store_uri", "Access control"},
      {"rbac_ranger_url", "Apache Ranger"},
      {"max_concurrent_statements", "Statement queue"},
      {"block_sensitive_paths", "Guards"},
      {"cluster_id", "Cluster"},
      {"cluster_exchange_bloom_max_bytes", "Cluster"},
      {"cluster_distribution_admission_timeout", "Cluster"},
      {"cluster_stage_memory_bytes", "Cluster"},
      {"log_level", "Operations"},
      {"enable_instrumentation", "Instrumentation"},
      {"enable_catalog_logging", "Catalog logging"},
      {"enable_metrics", "Metrics"},
  };
  return groups;
}

#undef TEXT
#undef NUMBER
#undef FLAG
#undef LIST

const Option* FindByFlag(const std::string& flag) {
  for (const auto& option : Options()) {
    if (Flag(option.name) == flag) return &option;
  }
  return nullptr;
}

std::optional<std::string> Env(const std::string& name) {
  auto value = EnvUtf8(name.c_str());  // UTF-8 on Windows too (getenv is the ANSI code page there)
  if (!value || value->empty()) return std::nullopt;
  return value;
}

// YAML values as strings, keyed by canonical name; lists become comma-joined.
std::map<std::string, std::string> ReadYaml(const std::string& path, DuckSettings& duckdb) {
  YAML::Node root;
  try {
    // Read here, not by YAML::LoadFile: its std::ifstream(std::string) reads the path in the
    // ANSI code page on Windows, and the path is UTF-8.
    std::ifstream in(PathFromUtf8(path), std::ios::binary);
    if (!in) throw YAML::BadFile(path);
    std::stringstream text;
    text << in.rdbuf();
    root = YAML::Load(text.str());
  } catch (const YAML::Exception& e) {
    throw std::invalid_argument("cannot read config file " + path + ": " + e.what());
  }
  std::map<std::string, std::string> values;
  if (!root || root.IsNull()) return values;
  if (!root.IsMap()) throw std::invalid_argument("config file " + path + " must be a mapping");
  for (const auto& item : root) {
    const auto key = item.first.as<std::string>();
    if (key == "duckdb") {
      if (item.second.IsMap()) {
        for (const auto& setting : item.second) {
          if (!setting.first.IsScalar()) throw std::invalid_argument("invalid DuckDB setting name");
          const auto name = DuckSettingName(setting.first.Scalar());
          if (!setting.second.IsScalar()) throw std::invalid_argument("duckdb." + name + " needs a scalar value");
          if (!duckdb.emplace(name, setting.second.Scalar()).second) {
            throw std::invalid_argument("duplicate setting for duckdb." + name);
          }
        }
      } else if (item.second.IsSequence()) {
        // Desktop sends list options as one entry per line.
        for (const auto& setting : item.second) {
          if (!setting.IsScalar()) throw std::invalid_argument("duckdb entries must be setting=value");
          DuckAssignment(duckdb, setting.Scalar());
        }
      } else {
        throw std::invalid_argument("duckdb must be a mapping of settings or a list of setting=value entries");
      }
      continue;
    }
    const auto known = std::find_if(Options().begin(), Options().end(),
                                    [&](const Option& o) { return o.name == key; });
    if (known == Options().end()) {
      throw std::invalid_argument("config file " + path + ": unknown option '" + key + "'");
    }
    if (item.second.IsSequence()) {
      std::string joined;
      for (const auto& element : item.second) {
        joined += (joined.empty() ? "" : ",") + element.as<std::string>();
      }
      values[key] = joined;
    } else if (item.second.IsScalar()) {
      values[key] = item.second.as<std::string>();
    } else if (!item.second.IsNull()) {
      throw std::invalid_argument("config file " + path + ": '" + key + "' must be a value");
    }
  }
  return values;
}

bool IsUuid(const std::string& text) {
  static const std::regex kUuid("^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$");
  return std::regex_match(text, kUuid);
}

bool IsLevel(const std::string& level) {
  const std::string v = Lower(level);
  return v == "debug" || v == "info" || v == "warning" || v == "warn" || v == "error";
}

void CheckRangerUrl(const std::string& name, const std::string& url) {
  if (!IsHttpBaseUrl(url)) {
    throw std::invalid_argument(name +
                                " must be an http:// or https:// URL with a host and no credentials, query or "
                                "fragment. Use the separate username and password settings for authentication.");
  }
}

// The rbac_ranger_* options. Ranger is opt-in: with none set, nothing here applies.
void ValidateRanger(Config& c) {
  const Config defaults;
  // Every other rbac_ranger_* option set away from its default needs rbac_ranger_url.
  std::vector<std::string> set_without_url;
  for (const auto& option : Options()) {
    if (!option.name.starts_with("rbac_ranger_") || option.name == "rbac_ranger_url") continue;
    if (option.get(c) != option.get(defaults)) set_without_url.push_back(option.name);
  }
  if (c.rbac_ranger_url.empty()) {
    if (!set_without_url.empty()) {
      throw std::invalid_argument(set_without_url.front() + " needs rbac_ranger_url (Apache Ranger is off)");
    }
    return;
  }
  if (c.rbac_store_uri.empty()) {
    throw std::invalid_argument(
        "rbac_ranger_url needs rbac_store_uri: the store keeps users, tenants and system privileges");
  }
  CheckRangerUrl("rbac_ranger_url", c.rbac_ranger_url);
  if (c.rbac_ranger_service_name.empty()) {
    throw std::invalid_argument(
        "rbac_ranger_url needs rbac_ranger_service_name: the Ranger service whose policies apply");
  }
  if (c.rbac_ranger_service_name.size() > 255) {
    throw std::invalid_argument("rbac_ranger_service_name is longer than 255 characters");
  }
  const auto credentials = [](const std::string& prefix, const std::string& user, const std::string& password,
                              const std::string& cert, const std::string& key) {
    if (user.find(':') != std::string::npos) throw std::invalid_argument(prefix + "username cannot hold ':'");
    if (user.empty() != password.empty()) {
      throw std::invalid_argument(prefix + "username and " + prefix + "password go together");
    }
    if (cert.empty() != key.empty()) {
      throw std::invalid_argument(prefix + "client_cert and " + prefix + "client_key go together");
    }
  };
  credentials("rbac_ranger_", c.rbac_ranger_username, c.rbac_ranger_password, c.rbac_ranger_client_cert,
              c.rbac_ranger_client_key);
  if (c.rbac_ranger_poll_interval_ms < 100) {
    throw std::invalid_argument("rbac_ranger_poll_interval_ms must be at least 100");
  }
  if (c.rbac_ranger_timeout_ms < 0 || c.rbac_ranger_timeout_ms > 300000) {
    throw std::invalid_argument("rbac_ranger_timeout_ms must be from 0 to 300000");
  }
  if (c.rbac_ranger_timeout_ms == 0) c.rbac_ranger_timeout_ms = 10000;  // 0: the default
  if (c.rbac_ranger_max_policy_age_seconds < 0) {
    throw std::invalid_argument("rbac_ranger_max_policy_age_seconds must not be negative");
  }

  // Audit to Ranger: every rbac_ranger_audit_* option needs rbac_ranger_audit_url.
  if (c.rbac_ranger_audit_url.empty()) {
    for (const auto& name : set_without_url) {
      if (name.starts_with("rbac_ranger_audit_")) {
        throw std::invalid_argument(name + " needs rbac_ranger_audit_url (audit to Ranger is off)");
      }
    }
    return;
  }
  CheckRangerUrl("rbac_ranger_audit_url", c.rbac_ranger_audit_url);
  c.rbac_ranger_audit_type = Lower(c.rbac_ranger_audit_type);
  if (c.rbac_ranger_audit_type != "solr" && c.rbac_ranger_audit_type != "elasticsearch") {
    throw std::invalid_argument("rbac_ranger_audit_type must be solr or elasticsearch, not '" +
                                c.rbac_ranger_audit_type + "'");
  }
  credentials("rbac_ranger_audit_", c.rbac_ranger_audit_username, c.rbac_ranger_audit_password,
              c.rbac_ranger_audit_client_cert, c.rbac_ranger_audit_client_key);
  if (c.rbac_ranger_audit_batch_size < 1 || c.rbac_ranger_audit_batch_size > 10000) {
    throw std::invalid_argument("rbac_ranger_audit_batch_size must be from 1 to 10000");
  }
  if (c.rbac_ranger_audit_flush_ms < 10) {
    throw std::invalid_argument("rbac_ranger_audit_flush_ms must be at least 10");
  }
  if (c.rbac_ranger_audit_queue_capacity < 1) {
    throw std::invalid_argument("rbac_ranger_audit_queue_capacity must be at least 1");
  }
  if (c.rbac_ranger_audit_spool_max_mb < 1 || c.rbac_ranger_audit_spool_max_mb > 1024 * 1024) {
    throw std::invalid_argument("rbac_ranger_audit_spool_max_mb must be from 1 to 1048576");
  }
}

// Two names of one file: the same file when both exist, else the same absolute path
// (ignoring case where the file system does).
bool SameFile(const std::string& a, const std::string& b) {
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path pa = PathFromUtf8(a), pb = PathFromUtf8(b);
  if (fs::exists(pa, ec) && fs::exists(pb, ec)) return fs::equivalent(pa, pb, ec) && !ec;
  auto key = [](const std::string& path) {
    std::error_code e;
    std::string text = Utf8Path(fs::weakly_canonical(fs::absolute(PathFromUtf8(path), e), e).lexically_normal());
#if defined(__APPLE__) || defined(_WIN32)
    text = Lower(text);
#endif
    return text;
  };
  return key(a) == key(b);
}

// A DuckDB access-control store is a file of its own: the serving instance opens the
// database, instrumentation and log files, and a second open of the store's file in this
// process would go unnoticed by DuckDB's lock.
void CheckStoreFileIsItsOwn(const Config& c) {
  const std::string store = authz::DuckDBStoreFile(c.rbac_store_uri);
  if (store.empty()) return;
  const bool file_database = !c.database.empty() && c.database != ":memory:";
  const std::filesystem::path beside =
      file_database ? PathFromUtf8(c.database).parent_path() : std::filesystem::path();
  const std::vector<std::pair<std::string, std::string>> others = {
      {"database", file_database ? c.database : ""},
      {"instrumentation_db_path", !c.instrumentation_db_path.empty()
                                      ? c.instrumentation_db_path
                                      : (beside / "hardcharger_instrumentation.db").string()},
      {"log_catalog_db_path",
       !c.log_catalog_db_path.empty() ? c.log_catalog_db_path : (beside / "hardcharger_logs.db").string()},
  };
  for (const auto& [name, path] : others) {
    if (!path.empty() && SameFile(store, path)) {
      throw std::invalid_argument("rbac_store_uri names the same file as " + name + " (" + path +
                                  "): the access-control store needs a DuckDB file of its own");
    }
  }
}
// The cluster options (config.hpp): a node-to-node listener needs an identity, a trust
// material or the explicit development switch. Explicitly disabling the cluster keeps
// its settings dormant; otherwise a half-configured cluster must not start silently.
void ValidateCluster(Config& c) {
  // A sample key left in place (a row of zeros) signs every token: refused, cluster or not.
  if (c.secret_key.size() >= 8 && c.secret_key.find_first_not_of(c.secret_key[0]) == std::string::npos) {
    throw std::invalid_argument("secret_key is one repeated character: generate one (openssl rand -hex 32)");
  }
  if (!c.cluster_enabled) return;
  const bool certs_set = !c.cluster_ca_cert.empty() || !c.cluster_cert.empty() || !c.cluster_key.empty();
  const bool certs_all = !c.cluster_ca_cert.empty() && !c.cluster_cert.empty() && !c.cluster_key.empty();
  if (c.cluster_port == 0) {
    for (const auto& [name, set] : {std::pair{"cluster_ca_cert", !c.cluster_ca_cert.empty()},
                                    {"cluster_cert", !c.cluster_cert.empty()},
                                    {"cluster_key", !c.cluster_key.empty()},
                                    {"cluster_crl_file", !c.cluster_crl_file.empty()},
                                    {"cluster_advertise_url", !c.cluster_advertise_url.empty()},
                                    {"cluster_client_url", !c.cluster_client_url.empty()},
                                    {"cluster_peers", !c.cluster_peers.empty()},
                                    {"cluster_insecure_peers", c.cluster_insecure_peers}}) {
      if (set) throw std::invalid_argument(std::string(name) + " needs cluster_port (the node-to-node listener)");
    }
    return;
  }
  if (c.cluster_port < 0 || c.cluster_port > 65535) {
    throw std::invalid_argument("cluster_port must be from 1 to 65535");
  }
  if (c.cluster_id.empty()) {
    throw std::invalid_argument("cluster_port needs cluster_id: the UUID every node of the cluster shares");
  }
  if (c.cluster_port == c.port || (c.health_port != 0 && c.cluster_port == c.health_port)) {
    throw std::invalid_argument("cluster_port must differ from port and health_port");
  }
  if (c.secret_key.empty()) {
    throw std::invalid_argument(
        "cluster_port needs secret_key: the key every node shares signs the tokens any node accepts and "
        "encrypts the cluster's object log (and, with cluster_insecure_peers, is all that identifies a node)");
  }
  if (c.cluster_insecure_peers) {
    if (certs_set) {
      throw std::invalid_argument(
          "cluster_insecure_peers takes no cluster_ca_cert, cluster_cert or cluster_key: it is the "
          "development mode for a cluster without node certificates");
    }
  } else if (!certs_all) {
    throw std::invalid_argument(
        "cluster_port needs cluster_ca_cert, cluster_cert and cluster_key (the node's certificate, "
        "chained to the cluster CA), or cluster_insecure_peers for development");
  }
  if (!c.cluster_crl_file.empty() && c.cluster_insecure_peers) {
    throw std::invalid_argument("cluster_crl_file needs node certificates (not cluster_insecure_peers)");
  }
  // Named now, not as OpenSSL's "No such file or directory" at the listener's start.
  for (const auto& [name, path] : {std::pair{"cluster_ca_cert", c.cluster_ca_cert},
                                   {"cluster_cert", c.cluster_cert},
                                   {"cluster_key", c.cluster_key},
                                   {"cluster_crl_file", c.cluster_crl_file}}) {
    std::error_code ec;
    if (!path.empty() && !std::filesystem::is_regular_file(PathFromUtf8(path), ec)) {
      throw std::invalid_argument(std::string(name) + ": no such file: " + path);
    }
  }
  if (c.cluster_identity_source != "san_uri" && c.cluster_identity_source != "subject_cn") {
    throw std::invalid_argument("cluster_identity_source must be san_uri or subject_cn, not '" + c.cluster_identity_source + "'");
  }
  if (c.cluster_role != "coordinator" && c.cluster_role != "worker" && c.cluster_role != "both") {
    throw std::invalid_argument("cluster_role must be coordinator, worker or both, not '" + c.cluster_role + "'");
  }
  if (c.cluster_heartbeat_seconds < 1 || c.cluster_heartbeat_seconds > 60) {
    throw std::invalid_argument("cluster_heartbeat_seconds must be from 1 to 60");
  }
  if (c.cluster_exchange_port < 0 || c.cluster_exchange_port > 65535) {
    throw std::invalid_argument("cluster_exchange_port must be from 0 to 65535");
  }
  if (!ValidBloomMaxBytes(c.cluster_exchange_bloom_max_bytes)) throw std::invalid_argument("cluster_exchange_bloom_max_bytes must be between 8192 and 67108864");
  if (c.cluster_stage_memory_bytes < 0) throw std::invalid_argument("cluster_stage_memory_bytes must be 0 or more");
  if (c.cluster_stream_idle_seconds < 1 || c.cluster_stream_idle_seconds > 86400) {
    throw std::invalid_argument("cluster_stream_idle_seconds must be from 1 to 86400");
  }
  if (c.cluster_node_timeout_seconds < 2 || c.cluster_node_timeout_seconds > 3600) {
    throw std::invalid_argument("cluster_node_timeout_seconds must be from 2 to 3600");
  }
  if (c.cluster_write_orphan_lease_seconds < 2 || c.cluster_write_orphan_lease_seconds > 31536000) {
    throw std::invalid_argument("cluster_write_orphan_lease_seconds must be from 2 to 31536000");
  }
  if (c.cluster_exchange_mode != "direct" && c.cluster_exchange_mode != "object_store" && c.cluster_exchange_mode != "auto") {
    throw std::invalid_argument("cluster_exchange_mode must be direct, object_store or auto, not '" + c.cluster_exchange_mode + "'");
  }
  if (c.cluster_exchange_mode == "object_store" && c.cluster_exchange_location.empty()) {
    throw std::invalid_argument("cluster_exchange_mode object_store needs cluster_exchange_location (an s3://, gs:// or azure:// URL prefix, or a shared directory)");
  }
  if (!c.cluster_exchange_location.empty() && c.cluster_exchange_location.find('@') != std::string::npos &&
      c.cluster_exchange_location.find("://") != std::string::npos) {
    throw std::invalid_argument("cluster_exchange_location must not carry credentials: give them as DuckDB secrets");
  }
  if (c.cluster_exchange_object_wait_seconds < 1 || c.cluster_exchange_object_wait_seconds > 86400) {
    throw std::invalid_argument("cluster_exchange_object_wait_seconds must be from 1 to 86400");
  }
  if (c.cluster_exchange_object_retention_hours < 1 || c.cluster_exchange_object_retention_hours > 8760) {
    throw std::invalid_argument("cluster_exchange_object_retention_hours must be from 1 to 8760");
  }
  if (c.cluster_distribution != "auto" && c.cluster_distribution != "off" && c.cluster_distribution != "force") {
    throw std::invalid_argument("cluster_distribution must be auto, off or force, not '" + c.cluster_distribution + "'");
  }
  const std::string scheme = c.cluster_insecure_peers ? "http://" : "https://";
  for (const auto& peer : c.cluster_peers) {
    if (!peer.starts_with(scheme)) {
      throw std::invalid_argument("cluster_peers: '" + peer + "' must be a " + scheme +
                                  " URL of another node's cluster port" +
                                  (c.cluster_insecure_peers ? " (plaintext, as cluster_insecure_peers is on)"
                                                            : " (nodes speak TLS to each other)"));
    }
  }
  if (!c.cluster_advertise_url.empty() && !c.cluster_advertise_url.starts_with(scheme)) {
    throw std::invalid_argument("cluster_advertise_url must be a " + scheme + " URL");
  }
  if (!c.cluster_client_url.empty()) {
    const std::string client_scheme = c.tls_cert.empty() ? "http://" : "https://";
    if (!c.cluster_client_url.starts_with(client_scheme)) {
      throw std::invalid_argument("cluster_client_url must be a " + client_scheme + " URL: how clients reach this node's client port" +
                                  (c.tls_cert.empty() ? " (plaintext, as tls_cert is not set)" : " (TLS, as tls_cert is set)"));
    }
    if (c.cluster_client_url.find_first_of(" \t\r\n") != std::string::npos || c.cluster_client_url.find("://", 9) != std::string::npos) {
      throw std::invalid_argument("cluster_client_url is not a URL");
    }
  }
  if (c.cluster_node_name.find_first_of("/ \t\r\n") != std::string::npos) {
    throw std::invalid_argument("cluster_node_name must not contain '/' or whitespace");
  }
  // Every node validates every node's tokens: a cluster is several replicas by definition.
  c.allow_cross_instance_tokens = true;
}


void Validate(Loaded& loaded) {
  Config& c = loaded.config;
  if (c.cluster_distribution_admission_timeout < 0 || c.cluster_distribution_admission_timeout > 2147483647)
    throw std::invalid_argument("cluster_distribution_admission_timeout must be between 0 and 2147483647");
  if (c.admin_password.empty()) {
    throw std::invalid_argument("an administrator password is required: set HARDCHARGER_ADMIN_PASSWORD");
  }
  if (c.tls_cert.empty() != c.tls_key.empty()) {
    throw std::invalid_argument("tls_cert and tls_key go together");
  }
  if (!c.mtls_ca_cert.empty() && c.tls_cert.empty()) {
    throw std::invalid_argument("mtls_ca_cert needs tls_cert and tls_key");
  }
  if (c.mtls_ca_cert.empty()) {
    for (const auto& [name, set] :
         {std::pair{"mtls_crl_file", !c.mtls_crl_file.empty()},
          {"mtls_admin_identities", !c.mtls_admin_identities.empty()},
          {"mtls_require_identity_match", c.mtls_require_identity_match},
          {"mtls_certificate_sign_in", c.mtls_certificate_sign_in},
          {"mtls_crl_allow_missing_ca_crls", c.mtls_crl_allow_missing_ca_crls},
          {"mtls_require_client_cert", !c.mtls_require_client_cert}}) {
      if (set) throw std::invalid_argument(std::string(name) + " needs mtls_ca_cert (mutual TLS)");
    }
  }
  if (!c.mtls_admin_identities.empty() && !c.mtls_certificate_sign_in) {
    throw std::invalid_argument("mtls_admin_identities needs mtls_certificate_sign_in");
  }
  if (c.mtls_identity_source != "san_email" && c.mtls_identity_source != "san_uri" &&
      c.mtls_identity_source != "subject_cn") {
    throw std::invalid_argument("mtls_identity_source must be san_email, san_uri or subject_cn, not '" +
                                c.mtls_identity_source + "'");
  }
  if (c.port < 0 || c.port > 65535 || c.health_port < 0 || c.health_port > 65535 ||
      c.metrics_port < 0 || c.metrics_port > 65535) {
    throw std::invalid_argument("ports must be between 0 and 65535");
  }
  if (c.oauth_max_flows < 1) throw std::invalid_argument("oauth_max_flows must be positive");
  // (Never quoted: a refused value is still the operator's secret.)
  if (!c.trusted_proxy_secret.empty() && c.trusted_proxy_secret.size() < 32) {
    throw std::invalid_argument("trusted_proxy_secret must be at least 32 characters (openssl rand -hex 32)");
  }
  for (const auto& [name, value] : std::initializer_list<std::pair<const char*, int64_t>>{
           {"login_lockout_threshold", c.login_lockout_threshold},
           {"login_user_backoff_after", c.login_user_backoff_after},
           {"login_address_backoff_after", c.login_address_backoff_after},
           {"login_backoff_base_seconds", c.login_backoff_base_seconds},
           {"login_backoff_max_seconds", c.login_backoff_max_seconds},
           {"login_known_address_days", c.login_known_address_days},
           {"password_max_age_days", c.password_max_age_days},
           {"password_temporary_max_age_hours", c.password_temporary_max_age_hours}}) {
    if (value < 0) throw std::invalid_argument(std::string(name) + " must not be negative");
  }
  for (const auto& [name, value] : std::initializer_list<std::pair<const char*, int64_t>>{
           {"login_lockout_seconds", c.login_lockout_seconds},
           {"login_failure_window_seconds", c.login_failure_window_seconds}}) {
    if (value < 1) throw std::invalid_argument(std::string(name) + " must be at least 1");
  }
  if (c.password_min_length < 1) throw std::invalid_argument("password_min_length must be at least 1");
  if (c.password_min_character_classes < 0 || c.password_min_character_classes > 4) {
    throw std::invalid_argument("password_min_character_classes must be between 0 and 4");
  }
  for (const auto& proxy : c.trusted_proxies) {
    try {
      chargewire::ParseIpNetwork(proxy);
    } catch (const std::invalid_argument& e) {
      throw std::invalid_argument(std::string("trusted_proxies: ") + e.what());
    }
  }
  // Saying where /metrics listens asks for metrics: a metrics_port (other than 0) or a
  // metrics_bind_address turns them on, unless enable_metrics is set (an explicit false
  // wins, and says so at startup).
  const bool metrics_endpoint_set = (loaded.sources.contains("metrics_port") && c.metrics_port != 0) ||
                                    loaded.sources.contains("metrics_bind_address");
  if (metrics_endpoint_set && !loaded.sources.contains("enable_metrics")) {
    c.enable_metrics = true;
  } else if (metrics_endpoint_set && !c.enable_metrics) {
    loaded.notes.push_back("enable_metrics is false, so metrics_port and metrics_bind_address are unused: "
                           "/metrics is not served");
  }
  if (c.log_format != "text" && c.log_format != "json") {
    throw std::invalid_argument("log_format must be text or json");
  }
  c.log_emoji = Lower(c.log_emoji);
  if (c.log_emoji != "auto" && c.log_emoji != "always" && c.log_emoji != "never") {
    throw std::invalid_argument("log_emoji must be auto, always or never, not '" + c.log_emoji + "'");
  }
  if (c.rbac_store_uri == "memory") {
    throw std::invalid_argument(
        "rbac_store_uri must be a PostgreSQL connection string or a DuckDB file (memory is for tests only)");
  }
  CheckStoreFileIsItsOwn(c);
  if (std::error_code ec; !c.token_issuer_ca_file.empty() && !std::filesystem::is_regular_file(PathFromUtf8(c.token_issuer_ca_file), ec)) {
    throw std::invalid_argument("token_issuer_ca_file: no such file: " + c.token_issuer_ca_file);
  }
  if (!c.token_auto_provision_issuer.empty() && !c.token_auto_provision_users) {
    throw std::invalid_argument("token_auto_provision_issuer needs token_auto_provision_users");
  }
  if (c.token_auto_provision_users) {
    if (c.rbac_store_uri.empty()) {
      throw std::invalid_argument("token_auto_provision_users needs rbac_store_uri (access control)");
    }
    // As the server finds its keys (main.cc): a PEM key, a JWKS, or the issuer's OpenID
    // configuration (an issuer and an audience).
    if (c.token_signature_verify_cert_path.empty() && c.token_jwks_uri.empty() &&
        (c.token_allowed_issuer.empty() || c.token_allowed_audience.empty())) {
      throw std::invalid_argument(
          "token_auto_provision_users needs a way to verify sign-in tokens: "
          "token_signature_verify_cert_path, token_jwks_uri, or token_allowed_issuer with "
          "token_allowed_audience");
    }
    if (c.token_auto_provision_issuer.empty()) c.token_auto_provision_issuer = c.token_allowed_issuer;
    if (c.token_auto_provision_issuer.empty()) {
      throw std::invalid_argument(
          "token_auto_provision_users needs token_auto_provision_issuer or token_allowed_issuer: "
          "only one issuer's tokens provision users");
    }
    if (!c.token_allowed_issuer.empty() && c.token_auto_provision_issuer != c.token_allowed_issuer) {
      throw std::invalid_argument("token_auto_provision_issuer '" + c.token_auto_provision_issuer +
                                  "' is not token_allowed_issuer '" + c.token_allowed_issuer +
                                  "', the only issuer whose tokens sign in, so it would provision no one");
    }
  }
  if (!c.rbac_opa_url.empty() && c.rbac_store_uri.empty()) {
    throw std::invalid_argument("rbac_opa_url needs rbac_store_uri (access control)");
  }
  if (c.rbac_opa_timeout_ms < 0) {
    throw std::invalid_argument("rbac_opa_timeout_ms must not be negative");
  }
  if (c.rbac_store_timeout_seconds < 1 || c.rbac_store_timeout_seconds > 300) {
    throw std::invalid_argument("rbac_store_timeout_seconds must be from 1 to 300");
  }
  if (c.rbac_store_startup_timeout_seconds < 0 || c.rbac_store_startup_timeout_seconds > 3600) {
    throw std::invalid_argument("rbac_store_startup_timeout_seconds must be from 0 to 3600");
  }
  if (c.rbac_max_snapshot_age_seconds < 0) {
    throw std::invalid_argument("rbac_max_snapshot_age_seconds must not be negative");
  }
  if (c.rbac_opa_timeout_ms == 0) {
    c.rbac_opa_timeout_ms = 2000;  // 0: the default
  }
  ValidateRanger(c);
  for (const auto& [name, level] : {std::pair{"log_level", c.log_level},
                                    {"query_log_level", c.query_log_level},
                                    {"auth_log_level", c.auth_log_level},
                                    {"session_log_level", c.session_log_level}}) {
    if (!IsLevel(level)) throw std::invalid_argument(std::string(name) + " must be debug, info, warning or error");
  }
  // memory_limit reaches DuckDB as a setting value, never as SQL, but anything beyond a
  // size or percentage is refused all the same.
  static const std::regex kMemoryLimit("^[0-9]+(\\.[0-9]+)?\\s*[a-zA-Z%]*$");
  if (!c.memory_limit.empty() && !std::regex_match(c.memory_limit, kMemoryLimit)) {
    if (c.duckdb.contains("memory_limit")) throw std::invalid_argument("invalid value for duckdb.memory_limit");
    throw std::invalid_argument("Invalid memory_limit '" + c.memory_limit +
                                "': use a size such as 8GB or 512MiB, or a percentage such as 75%");
  }
  if (!c.cluster_id.empty() && !IsUuid(c.cluster_id)) {
    throw std::invalid_argument("cluster_id must be a UUID, not '" + c.cluster_id + "'");
  }
  // One spelling everywhere: certificates' identities are read in lower case, and a UUID
  // written in upper case (macOS uuidgen prints it so) names the same cluster.
  std::transform(c.cluster_id.begin(), c.cluster_id.end(), c.cluster_id.begin(),
                 [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  ValidateCluster(c);
  if (c.max_header_bytes == 0) c.max_header_bytes = 16 * 1024;
  if (c.max_header_bytes < 1024) throw std::invalid_argument("max_header_bytes must be at least 1024");
  if (c.max_result_partitions < 1 || c.max_result_partitions > 256) {
    throw std::invalid_argument("max_result_partitions must be from 1 to 256");
  }
  if (c.max_ingest_message_bytes < 1) throw std::invalid_argument("max_ingest_message_bytes must be positive");
  if (c.result_batch_rows < 1) throw std::invalid_argument("result_batch_rows must be positive");
  if (c.max_sessions < 0 || c.session_idle_timeout < 0 || c.idle_in_transaction_session_timeout < 0 ||
      c.shutdown_grace_period_seconds < 0 || c.max_concurrent_statements < 0) {
    throw std::invalid_argument(
        "max_sessions, session_idle_timeout, idle_in_transaction_session_timeout, "
        "shutdown_grace_period_seconds and max_concurrent_statements cannot be negative");
  }
  if (c.max_sql_nesting < 0 || c.max_sql_nesting > 100000) {
    throw std::invalid_argument("max_sql_nesting must be from 0 (automatic) to 100000, not " +
                                std::to_string(c.max_sql_nesting));
  }
  if (c.max_joined_tables < 0 || c.max_joined_tables > 100000) {
    throw std::invalid_argument("max_joined_tables must be from 0 (no limit) to 100000, not " +
                                std::to_string(c.max_joined_tables));
  }
  if (c.result_retention_seconds < 1 || c.result_retention_seconds > 30 * 24 * 3600) {
    throw std::invalid_argument("result_retention_seconds must be from 1 to 2592000 (30 days), not " +
                                std::to_string(c.result_retention_seconds));
  }
  if (c.health_check_interval_seconds < 1) {
    throw std::invalid_argument("health_check_interval_seconds must be at least 1");
  }
  c.health_check_staleness_seconds = EffectiveHealthCheckStaleness(c);
  if (c.capture_query_profile != "off" && c.capture_query_profile != "standard" &&
      c.capture_query_profile != "detailed") {
    throw std::invalid_argument("capture_query_profile must be off, standard or detailed, not '" +
                                c.capture_query_profile + "'");
  }
  if (!c.instance_tag.empty()) {
    boost::system::error_code ec;
    const auto tag = boost::json::parse(c.instance_tag, ec);
    if (ec || !tag.is_object()) {
      throw std::invalid_argument("Invalid JSON for instance_tag: it must be a JSON object, not '" + c.instance_tag + "'");
    }
  }
}

}  // namespace

Loaded LoadConfig(int argc, char** argv) {
  Loaded loaded;
  DuckSettings duck_flags;
  std::map<std::string, std::string> flags;
  for (int i = 1; i < argc; i++) {
    std::string arg = argv[i];
    if (arg == "--help" || arg == "-h") { loaded.action = Action::kHelp; return loaded; }
    if (arg == "--version") { loaded.action = Action::kVersion; return loaded; }
    if (arg == "--print-duckdb-version") { loaded.action = Action::kPrintDuckDBVersion; return loaded; }
    if (arg == "--print-options-json") { loaded.action = Action::kPrintOptionsJson; return loaded; }
    if (arg == "--licenses") { loaded.action = Action::kLicenses; return loaded; }
    // A self-check of outbound HTTPS (the trust store a container really has).
    if (arg == "--verify-tls" || arg.starts_with("--verify-tls=")) {
      loaded.action = Action::kVerifyTls;
      if (arg != "--verify-tls") {
        loaded.verify_tls_url = arg.substr(13);
      } else if (i + 1 < argc) {
        loaded.verify_tls_url = argv[i + 1];
      }
      if (loaded.verify_tls_url.empty()) throw std::invalid_argument("--verify-tls needs a URL");
      return loaded;
    }
    std::optional<std::string> inline_value;
    if (const auto eq = arg.find('='); eq != std::string::npos && arg.starts_with("--")) {
      inline_value = arg.substr(eq + 1);
      arg = arg.substr(0, eq);
    }
    if (arg == "--verify-audit-log") {
      if (!inline_value && i + 1 >= argc) throw std::invalid_argument("--verify-audit-log needs a file");
      loaded.action = Action::kVerifyAuditLog;
      loaded.audit_log = inline_value ? *inline_value : argv[++i];
      continue;
    }
    if (arg == "--verify-audit-log-partial") {
      loaded.audit_log_partial = true;
      continue;
    }
    // Decides a credential as /chargewire/v1/auth/token would, with the rest of the
    // configuration (the store, the keys, the administrator), writing nothing.
    if (arg == "--verify-credentials") {
      loaded.action = Action::kVerifyCredentials;
      continue;
    }
    if (arg == "--config") {
      if (!inline_value && i + 1 >= argc) throw std::invalid_argument("--config needs a file");
      loaded.config.config_file = inline_value ? *inline_value : argv[++i];
      continue;
    }
    if (arg == "--duckdb") {
      if (!inline_value && i + 1 >= argc) throw std::invalid_argument("--duckdb needs setting=value");
      DuckAssignment(duck_flags, inline_value ? *inline_value : argv[++i]);
      continue;
    }
    const Option* option = FindByFlag(arg);
    // --no-NAME: a boolean option's false (--no-banner).
    if (option == nullptr && arg.starts_with("--no-")) {
      const Option* negated = FindByFlag("--" + arg.substr(5));
      if (negated != nullptr && negated->kind == Kind::kBool) {
        if (inline_value) throw std::invalid_argument(arg + " takes no value");
        flags[negated->name] = "false";
        continue;
      }
    }
    if (option == nullptr) throw std::invalid_argument("unknown option " + arg);
    if (inline_value) {
      flags[option->name] = *inline_value;
    } else if (option->kind == Kind::kBool &&
               (i + 1 >= argc || std::string(argv[i + 1]).rfind("-", 0) == 0)) {
      flags[option->name] = "true";  // a bare boolean flag
    } else {
      if (i + 1 >= argc) throw std::invalid_argument(arg + " needs a value");
      flags[option->name] = argv[++i];
    }
  }

  if (loaded.config.config_file.empty()) {
    loaded.config.config_file = Env("HARDCHARGER_CONFIG").value_or("");
  }
  const auto yaml = loaded.config.config_file.empty() ? std::map<std::string, std::string>{}
                                                      : ReadYaml(loaded.config.config_file, loaded.config.duckdb);

  for (const auto& option : Options()) {
    std::optional<std::string> value;
    std::string source;
    if (auto flag = flags.find(option.name); flag != flags.end()) {
      value = flag->second;
      source = "flag";
      if (option.name == "admin_password") {
        loaded.notes.push_back("--admin-password is visible in process listings; prefer HARDCHARGER_ADMIN_PASSWORD");
      }
      if (option.name == "trusted_proxy_secret") {
        loaded.notes.push_back(
            "--trusted-proxy-secret is visible in process listings; prefer HARDCHARGER_TRUSTED_PROXY_SECRET");
      }
      if (option.name == "rbac_ranger_password" || option.name == "rbac_ranger_audit_password") {
        loaded.notes.push_back(Flag(option.name) + " is visible in process listings; prefer " + EnvName(option.name));
      }
    } else if (auto env = Env(EnvName(option.name))) {
      value = env;
      source = "env " + EnvName(option.name);
    } else if (auto from_file = yaml.find(option.name); from_file != yaml.end()) {
      value = from_file->second;
      source = "file";
    }
    if (value) {
      option.set(loaded.config, *value);
      loaded.sources[option.name] = source;
    }
  }

  // HARDCHARGER_NO_BANNER, the environment's spelling of --no-banner (below a flag, above
  // the file, as HARDCHARGER_BANNER).
  if (auto no_banner = Env("HARDCHARGER_NO_BANNER"); no_banner && !flags.contains("banner")) {
    if (Env("HARDCHARGER_BANNER")) {
      throw std::invalid_argument("set HARDCHARGER_BANNER or HARDCHARGER_NO_BANNER, not both");
    }
    loaded.config.banner = !ParseBool("HARDCHARGER_NO_BANNER", *no_banner);
    loaded.sources["banner"] = "env HARDCHARGER_NO_BANNER";
  }

  if (loaded.action == Action::kVerifyAuditLog) {
    return loaded;  // checks a log file; nothing to serve
  }
  for (const auto& [name, value] : DuckEnvironment()) loaded.config.duckdb[name] = value;
  for (const auto& [name, value] : duck_flags) loaded.config.duckdb[name] = value;
  ValidateDuckSettings(loaded);
  // A local cluster fills in the cluster options (and mints its certificates) before they are
  // checked; only a server that serves starts one.
  if (loaded.config.local_cluster != 0 && loaded.action == Action::kServe) PrepareLocalCluster(loaded);
  Validate(loaded);
  return loaded;
}

std::vector<std::string> LocalClusterForwardedFlags(const Config& config) {
  // Who the node is, how it is reached and trusted, and where its files are: the local
  // cluster's own, never this server's.
  static const std::vector<std::string> kNodeOwn = {
      "cluster_id", "cluster_enabled", "cluster_node_name", "cluster_port", "cluster_advertise_url",
      "cluster_client_url", "cluster_ca_cert", "cluster_cert", "cluster_key", "cluster_identity_source",
      "cluster_crl_file", "cluster_peers", "cluster_insecure_peers", "cluster_role", "cluster_exchange_port",
      "cluster_spill_directory"};
  const Config defaults;
  std::vector<std::string> out;
  for (const auto& option : Options()) {
    const bool tuning = option.name.starts_with("cluster_") || option.name == "allow_unsigned_extensions";
    if (!tuning || std::find(kNodeOwn.begin(), kNodeOwn.end(), option.name) != kNodeOwn.end()) continue;
    const std::string value = option.get(config);
    if (value != option.get(defaults)) out.push_back(Flag(option.name) + "=" + value);
  }
  return out;
}

std::vector<std::string> LocalClusterOptionVariables() {
  std::vector<std::string> out = {"HARDCHARGER_CONFIG", "HARDCHARGER_NO_BANNER"};
  for (const auto& option : Options()) out.push_back(EnvName(option.name));
  return out;
}

std::string Usage() {
  std::ostringstream out;
  out << "usage: hardcharger-server [--config FILE] [options]\n\n"
      << "Every option can also be set as an environment variable (HARDCHARGER_<NAME>) or\n"
      << "as a key in the YAML config file. Precedence: flag, environment, file, default.\n\n";
  for (const auto& option : Options()) {
    out << "  " << Flag(option.name) << "\n      " << option.help << "  [" << EnvName(option.name) << "]\n";
  }
  out << "\n  Every boolean option also takes --no-NAME for false (--no-banner, --no-web-ui), and\n"
      << "  HARDCHARGER_NO_BANNER=true is the environment's --no-banner.\n"
      << "\n  --verify-tls URL  (fetch URL over HTTPS with the system's CA bundle, then exit)\n"
      << "  --verify-audit-log FILE [--verify-audit-log-partial]\n"
      << "      check the access-control audit records in a JSON log and exit (0: intact)\n"
      << "  --verify-credentials  (with the server's configuration: read one JSON credential, as a client\n"
      << "      sends it to /chargewire/v1/auth/token, on stdin; decide it as the server would, writing\n"
      << "      only a refused password's sign-in record; print one JSON line; exit 0 verified, 1 refused,\n"
      << "      2 bad input, 3 undecided)\n"
      << "  --print-options-json  (every option, with its flag, variable, YAML key and default, as JSON)\n"
      << "  --licenses  (the third-party software in this binary and its embedded web UI, and their licences)\n"
      << "  --version, --print-duckdb-version, --help\n";
  return out.str();
}

std::string OptionsJson() {
  static const std::map<Kind, std::string> kTypes = {
      {Kind::kString, "string"}, {Kind::kInt, "integer"}, {Kind::kBool, "boolean"}, {Kind::kList, "list"}};
  const Config defaults;
  boost::json::array options;
  std::string group;
  for (const auto& option : Options()) {
    for (const auto& [first, name] : Groups()) {
      if (first == option.name) group = name;
    }
    options.push_back(boost::json::object{
        {"name", option.name},
        {"group", group},
        {"flag", Flag(option.name)},
        {"env", EnvName(option.name)},
        {"yaml_key", option.name},
        {"type", kTypes.at(option.kind)},
        {"default", option.get(defaults)},
        {"description", option.help},
    });
    if (option.name == "duckdb") {
      auto& setting = options.back().as_object();
      setting["repeatable"] = true;
      setting["env_prefix"] = "HARDCHARGER_DUCKDB_";
      setting["yaml_mapping"] = true;
      // Desktop can reject credentials and server-managed settings before
      // saving the public list, without maintaining another deny list.
      boost::json::array names;
      for (const auto& option_name : duckdb::DBConfig::GetOptionNames()) {
        try {
          const auto& name = option_name.GetIdentifierName();
          (void)DuckSettingName(name);
          names.emplace_back(name);
        } catch (const std::invalid_argument&) {
          continue;
        }
      }
      setting["setting_names"] = std::move(names);
    }
  }
  boost::json::object out{
      {"config_file", boost::json::object{{"flag", "--config"}, {"env", "HARDCHARGER_CONFIG"}}},
      {"precedence", boost::json::array{"flag", "env", "file", "default"}},
      {"options", options},
  };
  return boost::json::serialize(out) + "\n";
}

int64_t SqlNestingLimit(const Config& config) {
  if (config.max_sql_nesting > 0) return config.max_sql_nesting;
  return std::clamp<int64_t>(static_cast<int64_t>(kStatementThreadStackBytes / 4096), 32, 1000);
}

}  // namespace hardcharger
