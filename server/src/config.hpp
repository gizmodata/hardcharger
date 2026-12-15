// Hardcharger's configuration: every option has one canonical name, used as the YAML
// key, the command-line flag (--name-with-dashes) and the environment variable
// (HARDCHARGER_NAME), and no other names.
//
// Precedence: flag, then environment, then the YAML file, then the default.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace hardcharger {

struct LocalClusterPlan;  // local_cluster.hpp

// The request header a reverse proxy carries trusted_proxy_secret in. Always removed from a
// request before anything reads it.
inline constexpr const char* kTrustedProxySecretHeader = "X-Hardcharger-Proxy-Secret";

inline constexpr int64_t kInitialBloomMaxBytes = 4LL << 20;
inline constexpr int64_t kMaxBloomBytes = 64LL << 20;
inline constexpr int64_t kDefaultBloomMaxBytes = kMaxBloomBytes;
// bitstring_agg permits at most one billion bits. 64 MiB is the largest
// power-of-two filter the current SQL builder can represent.
inline constexpr bool ValidBloomMaxBytes(int64_t bytes) { return bytes >= 8192 && bytes <= kMaxBloomBytes; }

struct Config {
  // Listener
  std::string host = "0.0.0.0";
  int64_t port = 31337;
  int64_t health_port = 0;  // plaintext /health listener; 0 = none
  int64_t max_header_bytes = 16 * 1024;  // larger request headers get 431
  int64_t max_result_partitions = 32;    // most partitions a client may have a result split into
  int64_t max_ingest_message_bytes = 64 * 1024 * 1024;  // wire/expanded bytes per ingest IPC message
  bool web_ui = false;  // serve the embedded web UI at /ui on this listener
  // The web UI may connect to other Hardcharger servers through this one (its Add server;
  // the relay under /ui/v1/remotes). Off: the UI works with this server alone.
  bool web_ui_remote_servers = true;
  // Reverse proxies (CIDRs, or single addresses) whose X-Forwarded-For / Forwarded headers
  // name the client in logs, audit, sessions and the per-address sign-in bound; never
  // used for authentication or TLS. Empty: trust none.
  std::vector<std::string> trusted_proxies;
  // A secret a reverse proxy adds in kTrustedProxySecretHeader: a request carrying it is read
  // as from a trusted proxy, whatever its address. Never logged or listed.
  std::string trusted_proxy_secret;

  // TLS
  std::string tls_cert;   // PEM certificate chain; with tls_key, turns TLS on
  std::string tls_key;    // PEM private key
  std::string mtls_ca_cert;  // PEM CA client certificates are verified against (mutual TLS)
  bool mtls_require_client_cert = true;  // false: clients without a certificate may connect
  // Offer the client_certificate grant (sign in with the certificate, no password). Off:
  // client certificates only admit connections.
  bool mtls_certificate_sign_in = false;
  // With mtls_crl_file every CA of a chain needs a CRL; true lets a CA above the leaf go without.
  bool mtls_crl_allow_missing_ca_crls = false;
  std::string mtls_crl_file;  // PEM CRLs, checked at the handshake; reloaded when it changes
  // Where the client_certificate grant takes a certificate's identity from: san_email,
  // san_uri (e.g. SPIFFE IDs) or subject_cn.
  std::string mtls_identity_source = "san_email";
  // Certificate identities that sign in as the administrator (with or without access
  // control); case-insensitive. Under access control, any other identity must be a store
  // user (CREATE USER, a password optional).
  std::vector<std::string> mtls_admin_identities;
  // A password or token sign-in over a client certificate must be for its identity.
  bool mtls_require_identity_match = false;

  // Database
  std::string database = ":memory:";
  bool read_only = false;
  std::string memory_limit;     // DuckDB memory_limit, e.g. "8GB"
  std::string storage_version;  // DuckDB storage version for new databases
  bool allow_unsigned_extensions = false;
  std::string init_sql_commands;       // run at startup, before the file
  std::string init_sql_commands_file;  // a SQL file run at startup
  // Where every new session starts (its current catalog and schema) unless the client's
  // session options say otherwise. Checked at startup, after the init SQL; with neither
  // set, an init SQL that ends in USE x.y sets them (engine.cc).
  std::string default_catalog;
  std::string default_schema;
  int64_t result_batch_rows = 122880;  // rows per Arrow batch in results (a DuckDB row group)

  // Authentication
  std::string admin_username = "hardcharger";
  std::string admin_password;  // required
  std::string secret_key;    // signs access tokens; random (per process) if unset
  int64_t token_lifetime_seconds = 86400;
  bool allow_cross_instance_tokens = false;  // tokens from other replicas of this cluster
  std::string token_signature_verify_cert_path;  // PEM key/cert for signed sign-in tokens
  std::string token_allowed_issuer;
  std::string token_allowed_audience;
  std::string token_default_role;  // for sign-in tokens without a role claim
  std::string token_groups_claim = "groups";  // sign-in token claim with the user's groups
  std::vector<std::string> token_authorized_emails = {"*"};  // globs, case-insensitive
  // An identity provider's keys: this JWKS, else the one
  // token_allowed_issuer's OpenID configuration names (with an audience and no PEM key).
  std::string token_jwks_uri;
  // CA certificates (PEM) trusted, in addition to the system's, for the HTTPS calls to the
  // identity provider (OpenID discovery, JWKS, the OAuth token endpoint), and for nothing else.
  std::string token_issuer_ca_file;
  // Under access control: a verified sign-in token (not an administrator's) whose user the
  // store lacks creates it, with no grants, when the token's issuer is
  // token_auto_provision_issuer (default: token_allowed_issuer).
  bool token_auto_provision_users = false;
  std::string token_auto_provision_issuer;

  // Browser sign-in through the identity provider (Chargewire §4.3), on the main port.
  std::string oauth_client_id;  // set: browser sign-in is offered
  std::string oauth_client_secret;
  std::string oauth_scopes = "openid profile email";
  std::string oauth_base_url;       // the server's public URL; empty: http(s)://localhost:<port>
  std::string oauth_redirect_uri;   // empty: <base url>/chargewire/v1/auth/oauth/callback
  std::string oauth_instance_id;    // routes a shared proxy's callbacks: state = <id>.<random>
  std::string oauth_provider_name;  // shown to people ("Sign in with ..."); empty: none
  int64_t oauth_max_flows = 10000;  // sign-ins in progress at once

  // Failed password sign-ins (login_guard.hpp)
  int64_t login_lockout_threshold = 5;        // failures of one (user, address) that lock it; 0: never
  int64_t login_lockout_seconds = 900;
  int64_t login_failure_window_seconds = 900;  // a counter forgets this long after its last failure
  int64_t login_user_backoff_after = 5;       // per-user delay after this many failures; 0: none
  int64_t login_address_backoff_after = 20;   // per-address delay after this many failures; 0: none
  int64_t login_backoff_base_seconds = 1;
  int64_t login_backoff_max_seconds = 30;     // 0: no delays
  int64_t login_known_address_days = 30;      // a recent success's address skips the delays; 0: none

  // Passwords set with CREATE USER / ALTER USER (authz/password.hpp)
  int64_t password_min_length = 12;
  int64_t password_min_character_classes = 0;  // of lower, upper, digit, other (0-4)
  int64_t password_max_age_days = 0;            // 0: never expires
  int64_t password_temporary_max_age_hours = 72;  // a temporary password's lifetime; 0: no limit

  // Sessions
  int64_t max_sessions = 0;  // non-admin sessions at once; 0 = unlimited
  int64_t session_idle_timeout = 900;  // seconds; 0 = never
  // Seconds a session may hold a transaction open with nothing running and no request
  // before it is ended and the transaction rolled back (PostgreSQL's
  // idle_in_transaction_session_timeout); 0 = never. SET [GLOBAL]
  // hardcharger.idle_in_transaction_session_timeout changes it at runtime.
  int64_t idle_in_transaction_session_timeout = 0;
  // How long a retained result (Chargewire §6.5) can be read again, from its statement's end.
  int64_t result_retention_seconds = 3600;

  // Statements
  int64_t query_timeout_seconds = 0;  // 0 = none
  // The deepest nesting a statement may have (DuckDB's max_expression_depth, which sessions
  // cannot raise past it). 0 = what the statement threads' 8 MB stacks take: 1000.
  int64_t max_sql_nesting = 0;
  // The most tables one FROM clause may join (and eight times that, all of a statement's FROM
  // clauses together); 0: no limit. DuckDB's join-order search is not interrupted by a
  // timeout or a cancel: 64 keeps it well under a second (README; hc-v214-notes join-cap).
  int64_t max_joined_tables = 64;
  // DuckDB's autocomplete functions (sql_auto_complete, sql_tokenize, check_peg_parser,
  // duckdb_format_sql), for administrators: off, they are refused to everyone (parse_guard.hpp).
  bool enable_sql_auto_complete = false;
  bool print_queries = true;
  int64_t max_concurrent_statements = 0;  // 0 = no queue
  int64_t max_queued_statements = -1;     // -1 = 8 x concurrency; 0 = unbounded
  int64_t max_queue_wait = -1;            // seconds; -1 = 300; 0 = forever
  bool admin_bypass_queue_default = true;

  // Guards
  bool block_sensitive_paths = true;
  std::vector<std::string> sensitive_paths;  // operator-protected paths, on top of the built-ins
  bool block_unredacted_secrets = true;

  // Role-based access control. A store turns it on.
  std::string rbac_store_uri;       // PostgreSQL connection string or URI of the grant store
  std::string rbac_opa_url;         // Open Policy Agent decision URL also asked; empty: none
  int64_t rbac_opa_timeout_ms = 2000;
  // Apache Ranger decides data access when rbac_ranger_url and rbac_ranger_service_name are
  // set (the native store keeps users, tenants and system privileges); unset: the native
  // store decides everything, as before.
  std::string rbac_ranger_url;           // Ranger Admin, e.g. https://ranger.example:6182
  std::string rbac_ranger_service_name;  // the service instance holding the policies
  std::string rbac_ranger_cluster_name;
  std::string rbac_ranger_username;  // Basic auth to Ranger Admin
  std::string rbac_ranger_password;
  std::string rbac_ranger_ca_file;
  std::string rbac_ranger_client_cert;  // mTLS to Ranger Admin
  std::string rbac_ranger_client_key;
  int64_t rbac_ranger_poll_interval_ms = 30000;
  int64_t rbac_ranger_timeout_ms = 10000;
  std::string rbac_ranger_cache_dir;               // the last good download, for a restart while Admin is down
  int64_t rbac_ranger_max_policy_age_seconds = 0;  // 0 = no limit
  bool rbac_ranger_native_roles_as_ranger_roles = false;
  std::string rbac_ranger_audit_url;  // Solr collection or Elasticsearch index; empty: no audit to Ranger
  std::string rbac_ranger_audit_type = "solr";
  std::string rbac_ranger_audit_username;
  std::string rbac_ranger_audit_password;
  std::string rbac_ranger_audit_ca_file;
  std::string rbac_ranger_audit_client_cert;
  std::string rbac_ranger_audit_client_key;
  int64_t rbac_ranger_audit_batch_size = 500;
  int64_t rbac_ranger_audit_flush_ms = 1000;
  int64_t rbac_ranger_audit_queue_capacity = 100000;
  std::string rbac_ranger_audit_spool_dir;  // empty: events the store does not take are dropped
  int64_t rbac_ranger_audit_spool_max_mb = 256;
  int64_t rbac_store_timeout_seconds = 10;     // longest one store round trip may take
  int64_t rbac_store_startup_timeout_seconds = 60;  // retry opening the store at startup this long; 0 = once
  int64_t rbac_max_snapshot_age_seconds = 0;   // store down: refuse store users after this; 0 = never
  bool rbac_store_shared = false;              // several clusters may share the store
  std::string audit_chain_key;      // seals access-control audit records (HMAC-SHA256)

  // Cluster: this deployment's identity, and the node-to-node listener through which the
  // replicas of one cluster see each other (membership now; distributed queries later).
  std::string cluster_id;  // a UUID shared by a cluster's replicas; empty if unset
  bool cluster_enabled = true;  // false: retain settings but start no cluster listener or membership
  std::string cluster_node_name;  // this node's stable name in the cluster; empty: the host name
  int64_t cluster_port = 0;       // the node-to-node listener; 0: this server joins no cluster
  std::string cluster_advertise_url;  // how peers reach this node; empty: https://<host name>:<cluster_port>
  // The base URL clients reach this node's client port at (https://host:port/chargewire):
  // a client that asks for it then reads this node's share of a distributed scan here,
  // straight from the node. Empty: its shares go through the coordinator.
  std::string cluster_client_url;
  std::string cluster_ca_cert;    // PEM CA that every node certificate chains to
  std::string cluster_cert;       // this node's certificate chain (PEM): SAN URI hardcharger://<cluster_id>/<node>
  std::string cluster_key;        // its private key (PEM)
  std::string cluster_crl_file;   // PEM CRLs for node certificates; empty: none
  // Where a node certificate carries the node's identity: san_uri (hardcharger://<cluster_id>/<node>,
  // what cluster-cert writes) or subject_cn (the node's name as the CN, what tools that
  // cannot write a URI SAN, Helm's genSignedCert among them, can issue).
  std::string cluster_identity_source = "san_uri";
  bool cluster_insecure_peers = false;      // development: a plaintext cluster port, trust by secret_key alone
  std::vector<std::string> cluster_peers;   // static membership: the other nodes' cluster URLs
  std::string cluster_role = "both";        // coordinator | worker | both
  // A cluster on this machine for trying distributed queries (local_cluster.hpp): this server
  // and local_cluster - 1 workers it starts as child processes. 0: off.
  int64_t local_cluster = 0;
  std::string local_cluster_directory;  // empty: beside the database (or under the temp directory)
  // What --local-cluster decided at load time (ports, certificates, shares); null when off.
  std::shared_ptr<const LocalClusterPlan> local_cluster_plan;
  int64_t cluster_heartbeat_seconds = 2;    // how often a node records itself and reads the others
  int64_t cluster_exchange_port = 0;        // the exchange connections' port (0: any free one)
  // How exchanged rows travel: direct (node-to-node connections), object_store (through
  // cluster_exchange_location; the nodes never connect to each other) or auto (object_store
  // when some node can't reach another's exchange port, else direct).
  std::string cluster_exchange_mode = "direct";
  std::string cluster_exchange_location;     // s3://, gs://, azure:// URL prefix or a local directory
  int64_t cluster_exchange_object_wait_seconds = 300;    // a consumer's wait for the producing stage
  int64_t cluster_exchange_object_retention_hours = 24;  // the sweeper removes statement prefixes older than this
  std::string cluster_distribution = "auto";  // auto | off | force: whether statements run across the nodes
  int64_t cluster_exchange_bloom_max_bytes = kDefaultBloomMaxBytes;
  int64_t cluster_distribution_admission_timeout = 300;  // seconds across worker waits, zero disables the limit
  // A cap on the staged rows a node holds for distributed statements; past it they spill to
  // Arrow files in the server's private scratch directory (or under cluster_spill_directory).
  // 0: no cap of their own (they live in the engine's buffer pool, under the memory limit).
  int64_t cluster_stage_memory_bytes = 0;
  std::string cluster_spill_directory;  // parent for private spill directories; empty: server scratch
  // A node drops a result stream another node asked for once that node has taken none of
  // it for this long: its reader is taken for gone. A reader that is only held back takes a
  // little of each stream a quarter of this apart (MergedStreams, sql_functions.cc).
  int64_t cluster_stream_idle_seconds = 60;
  // A node that others wait for and that does not answer on its cluster port, or sends
  // nothing (no rows, no heartbeat) on its exchange connections, for this long is given up.
  int64_t cluster_node_timeout_seconds = 30;
  // The files the nodes write for a distributed INSERT or CREATE TABLE AS that never commits
  // (its coordinator died) are removed once they are this old; a write that takes longer than
  // half of it to write its files fails rather than commit (write_orphans.hpp).
  int64_t cluster_write_orphan_lease_seconds = 86400;

  // Operations
  std::string log_level = "info";  // debug, info, warning, error
  std::string log_format = "text";  // text or json
  std::string log_file;  // empty: stderr; "-": stdout
  std::string log_emoji = "auto";  // auto (a UTF-8 terminal), always or never; never in JSON
  bool banner = true;  // the startup banner, in a text log
  std::string query_log_level = "info";
  std::string auth_log_level = "info";
  std::string session_log_level = "info";
  bool graceful_shutdown = true;  // drain on the first stop signal
  bool stop_on_stdin_close = false;  // a parent that holds stdin open stops the server by dying
  int64_t shutdown_grace_period_seconds = 300;  // 0 = wait for running work forever
  std::string health_check_query = "SELECT 1";
  int64_t health_check_interval_seconds = 5;
  int64_t health_check_staleness_seconds = 0;  // 0 = 3 x interval
  std::vector<std::string> cors_origins;

  // Instrumentation 
  bool enable_instrumentation = false;
  std::string instrumentation_db_path;  // empty: hardcharger_instrumentation.db next to the database
  std::string instrumentation_catalog;  // a catalog the init SQL attaches, instead of the file
  std::string instrumentation_schema = "main";

  // Catalog logging : every log line also goes to a
  // `logs` table, in its own DuckDB file or in a catalog the init SQL attaches.
  bool enable_catalog_logging = false;
  std::string log_catalog_db_path;  // empty: hardcharger_logs.db next to the database
  std::string log_catalog;          // an attached catalog (DuckLake, PostgreSQL) instead
  std::string log_schema = "main";
  std::string instance_tag;  // JSON object recorded with this instance
  std::string capture_query_profile = "off";  // off, standard or detailed

  // Metrics 
  bool enable_metrics = false;
  int64_t metrics_port = 9091;  // 0 = no HTTP endpoint
  std::string metrics_bind_address = "0.0.0.0";

  std::string config_file;  // the YAML file the rest came from, if any
  // Built-in DuckDB settings by canonical name. memory_limit also supplies the
  // existing node budget, so it goes to the engine only once.
  std::map<std::string, std::string> duckdb;
};

// What an option left at its automatic value resolves to. The runtime and
// hardcharger_settings() both use these, so a reported default is the value in force.
inline int64_t EffectiveMaxQueueWait(int64_t configured) { return configured < 0 ? 300 : configured; }
inline int64_t EffectiveHealthCheckStaleness(const Config& config) {
  return config.health_check_staleness_seconds == 0 ? 3 * config.health_check_interval_seconds
                                                    : config.health_check_staleness_seconds;
}

// What the command line asked for besides configuration.
enum class Action { kServe, kHelp, kVersion, kPrintDuckDBVersion, kVerifyAuditLog, kVerifyTls,
                    kVerifyCredentials, kPrintOptionsJson, kLicenses };

struct Loaded {
  Config config;
  Action action = Action::kServe;
  std::string verify_tls_url;  // kVerifyTls: the URL to fetch
  std::vector<std::string> notes;  // logged at startup
  std::string audit_log;           // kVerifyAuditLog: the log file to check
  bool audit_log_partial = false;  // ... which may begin inside a chain (a rotated log)
  // Where each option that was set came from: "flag", "env HARDCHARGER_X", "file", ...
  std::map<std::string, std::string> sources;
};

// Reads flags, environment and the YAML file named by --config / HARDCHARGER_CONFIG.
// Throws std::invalid_argument with a message for the user on any bad input.
Loaded LoadConfig(int argc, char** argv);

std::string Usage();

// For a local cluster's workers (local_cluster.hpp): the flags (--name=value) of the cluster
// tuning options this configuration sets to other than their defaults, which every node of a
// cluster should agree on; and every option's environment variable name (HARDCHARGER_NAME),
// plus HARDCHARGER_CONFIG and HARDCHARGER_NO_BANNER, none of which a worker inherits.
std::vector<std::string> LocalClusterForwardedFlags(const Config& config);
std::vector<std::string> LocalClusterOptionVariables();

// Every option as JSON (name, group, flag, env, yaml_key, type, default, description), for
// generated documentation: --print-options-json.
std::string OptionsJson();

// The deepest nesting a statement may have on this server: max_sql_nesting, or, left at 0,
// what the stack of the threads that run statements takes at 4 KB a level, at most DuckDB's
// own default: 1000 with their 8 MB (kStatementThreadStackBytes) on every platform. DuckDB
// recurses once per level of a statement's nesting.
int64_t SqlNestingLimit(const Config& config);

}  // namespace hardcharger
