// hardcharger-server: the server. See `hardcharger-server --help` for configuration.

#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string_view>
#include <thread>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#elif defined(__linux__)
#include <unistd.h>
#include <cerrno>
#endif

#include <arrow/scalar.h>
#include <arrow/table.h>

#include "audit.hpp"
#include "auth.hpp"
#include "authz/authz.hpp"
#include "authz/store.hpp"
#include "cluster.hpp"
#include "cluster_memory.hpp"
#include "local_cluster.hpp"
#include "exchange_stage.hpp"
#include "write_orphans.hpp"
#include "config.hpp"
#include "duckdb_sql.hpp"
#include "embedding.hpp"
#include "engine.hpp"
#include "http_client.hpp"
#include "identity_provider.hpp"
#include "instance_info.hpp"
#include "jwks.hpp"
#include "logging.hpp"
#include "login_guard.hpp"
#include "authz/password.hpp"
#include "oauth.hpp"
#include "platform.hpp"
#include "redact.hpp"
#include "runtime.hpp"
#include "startup_banner.hpp"
#include "third_party_notices.hpp"
#include "tokens.hpp"
#include "verify_credentials.hpp"
#include "version.hpp"
#include "chargewire/server.hpp"
#include "chargewire/stop_signals.hpp"
#include "web_relay.hpp"
#include "web_ui.hpp"

namespace hc = hardcharger;

namespace {

// Below this many open files after raising the soft limit, startup warns: the hard limit
// itself is low.
constexpr uint64_t kLowOpenFileLimit = 8192;

// --licenses writes the embedded notices byte for byte, the same on every platform as the
// THIRD_PARTY_NOTICES.md beside the binary: stdout in text mode (Windows) would turn each
// \n into \r\n.
void WriteExactly(std::string_view text) {
#ifdef _WIN32
  std::fflush(stdout);
  _setmode(_fileno(stdout), _O_BINARY);
#endif
  std::fwrite(text.data(), 1, text.size(), stdout);
  std::fflush(stdout);
}

// The serving TLS certificate's notAfter as Unix time (NaN without TLS): read when the
// collectors are installed, and again whenever the TLS context is rebuilt (a client CRL
// reload loads the certificate chain again too; on_crl_reload below).
std::atomic<double> g_tls_certificate_not_after = NAN;

chargewire::ServerOptions ServerOptionsFrom(const hc::Config& config) {
  chargewire::ServerOptions options;
  options.host = config.host;
  options.port = static_cast<uint16_t>(config.port);
  options.health_port = static_cast<uint16_t>(config.health_port);
  if (!config.tls_cert.empty()) {
    chargewire::TlsOptions tls;
    tls.certificate_chain_file = config.tls_cert;
    tls.private_key_file = config.tls_key;
    tls.client_ca_file = config.mtls_ca_cert;
    tls.require_client_certificate = config.mtls_require_client_cert;
    tls.client_crl_file = config.mtls_crl_file;
    tls.allow_missing_ca_crls = config.mtls_crl_allow_missing_ca_crls;
    tls.client_identity_source = chargewire::ParseClientIdentitySource(config.mtls_identity_source);
    tls.require_identity_match = config.mtls_require_identity_match;
    tls.on_crl_reload = [certificate = config.tls_cert](bool ok, const std::string& message) {
      // A successful (re)load built a new TLS context from the certificate file as it is now.
      if (ok) g_tls_certificate_not_after = hc::CertificateNotAfterSeconds(certificate);
      hc::Log(ok ? hc::LogLevel::kInfo : hc::LogLevel::kError, message, {{"component", "tls"}});
    };
    options.tls = std::move(tls);
  }
  options.max_header_bytes = static_cast<std::size_t>(config.max_header_bytes);
  options.max_result_partitions = static_cast<std::size_t>(config.max_result_partitions);
  options.max_ingest_message_bytes = static_cast<std::size_t>(config.max_ingest_message_bytes);
  options.token_lifetime = std::chrono::seconds(config.token_lifetime_seconds);
  options.result_ttl = std::chrono::seconds(config.result_retention_seconds);
  // 0 means "never": a session then lives until it is closed.
  options.session_idle_timeout = config.session_idle_timeout > 0
                                     ? std::chrono::seconds(config.session_idle_timeout)
                                     : std::chrono::seconds(std::chrono::hours(24 * 365 * 10));
  // The engine supplies each session's idle-in-transaction timeout too (the setting
  // below, which SET [GLOBAL] hardcharger.idle_in_transaction_session_timeout changes);
  // this is what the SDK applies when the engine has no answer.
  options.idle_in_transaction_timeout = std::chrono::seconds(config.idle_in_transaction_session_timeout);
  // The engine supplies each session's default timeout (query_timeout_seconds, which
  // SET [GLOBAL] hardcharger.query_timeout changes).
  options.default_statement_timeout = std::chrono::milliseconds(0);
  options.cors_allowed_origins = config.cors_origins;
  // Validated at startup (config.cc): only the address recorded for the client changes.
  for (const auto& proxy : config.trusted_proxies) options.trusted_proxies.push_back(chargewire::ParseIpNetwork(proxy));
  // Or by a secret the proxy adds. The header is always taken out of requests (a relay to
  // another server must never pass it on), set or not.
  options.trusted_proxy_secret = config.trusted_proxy_secret;
  options.trusted_proxy_secret_header = hc::kTrustedProxySecretHeader;
  options.on_proxy_secret_mismatch = [](const std::string& peer) {
    // Once an hour: a proxy with a stale secret sends it on every request.
    static std::atomic<int64_t> last{0};
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t seen = last.load();
    if (seen != 0 && now - seen < 3600) return;
    if (!last.compare_exchange_strong(seen, now)) return;
    hc::Log(hc::LogLevel::kWarning,
            std::string("a request carried ") + hc::kTrustedProxySecretHeader +
                " with a value that is not trusted_proxy_secret: its forwarding headers are ignored and the "
                "connection's address is the client's. Check the proxy's secret (repeats are not logged for an hour)",
            {{"peer", peer}});
  };
  // Certificate refusals (a replayed bound token, another identity's sign-in, a revoked
  // certificate, an unknown identity): a security warning and an audit record each.
  // The SDK rate-limits them per source: a summary (suppressed > 0) stands for the
  // refusals it didn't report one by one, so the audit stays truthful about volume.
  options.on_security_event = [](const chargewire::SecurityEvent& event) {
    hc::LogFields fields{{"kind", "authentication"}, {"status", "denied"},
                         {"code", event.code},       {"user", event.user},
                         {"token_id", event.token_id}, {"certificate_thumbprint", event.presented_thumbprint},
                         {"certificate_subject", event.certificate_subject}, {"peer", event.peer},
                         {"request_id", event.request_id}, {"error", event.detail}};
    // The peer came from a trusted proxy's forwarding header: the connection's own address too.
    if (!event.proxy.empty()) fields.emplace_back("proxy", event.proxy);
    if (event.suppressed > 0) fields.emplace_back("suppressed", std::to_string(event.suppressed));
    const bool handshake = event.code == "client_certificate_refused";
    hc::Log(hc::LogLevel::kWarning,
            event.suppressed > 0 ? "security: refusals from one source, summarized"
                                 : "security: refused " + event.code,
            fields);
    hc::Audit(hc::LogLevel::kWarning,
              event.suppressed > 0 ? "client certificate refusals summarized"
              : handshake          ? "the TLS handshake refused a client certificate"
                                   : "client certificate check refused a request",
              std::move(fields));
  };
  if (config.web_ui) {
    options.plain_handler = [](const chargewire::PlainRequest& request) {
      return hc::ServeWebUi(hc::EmbeddedWebUiFiles(), request);
    };
  }
  return options;
}

// A URL for the log: never its credentials (scheme://user:password@host/...).
std::string RedactUrl(const std::string& url) {
  const auto scheme_end = url.find("://");
  const auto at = url.find('@');
  if (scheme_end == std::string::npos || at == std::string::npos ||
      at > url.find('/', scheme_end + 3)) {
    return url;
  }
  return url.substr(0, scheme_end + 3) + "***@" + url.substr(at + 1);
}

// Browser sign-in (Chargewire §4.3) on the main port: the SDK serves the flows and the
// callback; this provider talks to the identity provider. The redirect URI to register
// with it is <oauth_base_url>/chargewire/v1/auth/oauth/callback (oauth_redirect_uri overrides).
std::shared_ptr<hc::OAuthBrowserSignIn> MakeBrowserSignIn(const hc::Config& c, const hc::IdentityProvider& provider,
                                                          std::shared_ptr<hc::Authenticator> authenticator) {
  if (c.oauth_client_id.empty()) return nullptr;
  if (c.token_allowed_issuer.empty() || c.token_allowed_audience.empty()) {
    throw std::runtime_error("oauth_client_id needs token_allowed_issuer and token_allowed_audience");
  }
  if (provider.endpoints.authorization_endpoint.empty() || provider.endpoints.token_endpoint.empty()) {
    throw std::runtime_error("the issuer's OpenID configuration has no authorization_endpoint or token_endpoint");
  }
  std::string base = !c.oauth_base_url.empty()
                         ? c.oauth_base_url
                         : std::string(c.tls_cert.empty() ? "http" : "https") + "://localhost:" + std::to_string(c.port);
  while (base.ends_with('/')) base.pop_back();
  hc::OAuthBrowserSignIn::Options options;
  options.client_id = c.oauth_client_id;
  options.client_secret = c.oauth_client_secret;
  options.scopes = c.oauth_scopes;
  options.redirect_uri = !c.oauth_redirect_uri.empty() ? c.oauth_redirect_uri : base + "/chargewire/v1/auth/oauth/callback";
  options.instance_id = c.oauth_instance_id;
  options.provider_name = c.oauth_provider_name;
  if (!c.oauth_base_url.empty()) {
    // scheme://host[:port] of the configured public URL.
    const auto scheme_end = base.find("://");
    const auto path = scheme_end == std::string::npos ? std::string::npos : base.find('/', scheme_end + 3);
    options.public_origin = base.substr(0, path);
  }
  options.authorization_endpoint = provider.endpoints.authorization_endpoint;
  options.token_endpoint = provider.endpoints.token_endpoint;
  options.ca_file = c.token_issuer_ca_file;
  options.sign_in = [authenticator](std::string_view id_token) { return authenticator->ExchangeToken(id_token); };
  hc::Log(hc::LogLevel::kInfo, "browser sign-in is on (register this redirect URI with the identity provider)",
          {{"redirect_uri", options.redirect_uri}, {"provider", c.oauth_provider_name}});
  return std::make_shared<hc::OAuthBrowserSignIn>(std::move(options));
}

double ParseBytes(const std::string& text) {
  // DuckDB prints sizes such as "12.8 GiB" or "512.0 MiB".
  double number = 0;
  std::size_t used = 0;
  try {
    number = std::stod(text, &used);
  } catch (const std::exception&) {
    return NAN;
  }
  std::string unit = text.substr(used);
  unit.erase(0, unit.find_first_not_of(' '));
  static const std::map<std::string, double> kUnits = {
      {"", 1},      {"bytes", 1}, {"B", 1},       {"KiB", 1024.0},     {"MiB", 1048576.0}, {"GiB", 1073741824.0},
      {"TiB", 1099511627776.0},   {"KB", 1e3},  {"MB", 1e6},         {"GB", 1e9},        {"TB", 1e12}};
  auto it = kUnits.find(unit);
  return it == kUnits.end() ? NAN : number * it->second;
}

// Whether the last run of this database's server ended without a clean stop: a marker
// beside the database file says "running" while a server runs and "clean" after it
// stops. Only the process that can write the database (DuckDB lets one) keeps it; a
// read-only or in-memory server reports NaN.
class ExitMarker {
 public:
  explicit ExitMarker(const hc::Config& config) {
    if (config.read_only || config.database.empty() || config.database == ":memory:") return;
    path_ = config.database + ".hardcharger-metrics-state";
    std::ifstream in(hc::PathFromUtf8(path_));
    std::string line;
    bool was_running = false;
    while (std::getline(in, line)) {
      if (line == "state=running") was_running = true;
      if (line.starts_with("unclean_exits=")) unclean_exits_ = std::atoll(line.c_str() + 14);
    }
    if (was_running) unclean_exits_++;
    last_unclean_ = was_running ? 1.0 : 0.0;
    Write("running");
  }
  void Clean() {
    if (!path_.empty()) Write("clean");
  }
  double last_unclean() const { return last_unclean_; }
  double unclean_exits() const { return path_.empty() ? NAN : static_cast<double>(unclean_exits_); }

 private:
  void Write(const char* state) {
    std::ofstream out(hc::PathFromUtf8(path_), std::ios::trunc);
    out << "state=" << state << "\nunclean_exits=" << unclean_exits_ << "\n";
  }
  std::string path_;
  int64_t unclean_exits_ = 0;
  double last_unclean_ = NAN;
};

// Every column of the first row of `sql`, as text ("" for NULL); empty for no row.
std::vector<std::string> QueryRow(duckdb_v2_connection_handle connection, std::string_view sql) {
  auto table = chargewire_duckdb::QueryArrow(connection, sql)->ToTable();
  std::vector<std::string> row;
  if (!table.ok() || (*table)->num_rows() == 0) return row;
  for (const auto& column : (*table)->columns()) {
    auto scalar = column->GetScalar(0);
    row.push_back(scalar.ok() && (*scalar)->is_valid ? (*scalar)->ToString() : std::string());
  }
  return row;
}

// A file's size in bytes: 0 when it doesn't exist (no WAL yet), NaN when it can't be read.
double FileBytes(const std::string& path) {
  std::error_code ec;
  const auto bytes = std::filesystem::file_size(hc::PathFromUtf8(path), ec);
  if (!ec) return static_cast<double>(bytes);
  return ec == std::errc::no_such_file_or_directory ? 0 : NAN;
}

void InstallCollectors(hc::Runtime& runtime, hc::Backend& backend, const ExitMarker& marker) {
  auto connection = std::make_shared<chargewire_duckdb::Connection>();
  chargewire_duckdb::Call([&](auto* err) { return duckdb_v2_connection_create(backend.instance(), connection->out(), err); });
  auto mutex = std::make_shared<std::mutex>();
  g_tls_certificate_not_after = hc::CertificateNotAfterSeconds(runtime.config.tls_cert);
  // Neither changes while the server runs. The main database's file is the one DuckDB
  // opened (its path in duckdb_databases(); none for an in-memory database), and only a
  // local one has a size to read. Attached catalogs don't count, as in GizmoSQL 1.x.
  const double process_start = hc::ProcessStartTimeSeconds();
  std::string database_path;
  try {
    database_path = chargewire_duckdb::QueryText(
        connection->get(), "SELECT path FROM duckdb_databases() WHERE database_name = current_database()");
  } catch (const std::exception&) {
    database_path = runtime.config.database;
  }
  if (database_path == ":memory:" || database_path.find("://") != std::string::npos) database_path.clear();
  runtime.metrics.AddCollector([&runtime, &backend, &marker, connection, mutex, process_start,
                                database_path](std::vector<hc::Sample>& out) {
    const auto begin = std::chrono::steady_clock::now();
    const auto now = std::chrono::system_clock::now();
    // Measurements that couldn't be taken are left out, never reported as 0 (1.x's rule).
    auto gauge = [&out](const char* name, double value) {
      if (!std::isnan(value)) out.push_back({name, {}, value});
    };
    out.push_back({"hardcharger_build_info",
                   {{"version", hc::kVersion},
                    {"duckdb_version", backend.duckdb_version()}, {"server", "hardcharger"}},
                   1});
    out.push_back({"hardcharger_up_seconds", {}, std::chrono::duration<double>(now - runtime.started_at).count()});
    int64_t running = 0, idle = 0, in_transaction = 0, aborted = 0;
    runtime.sessions.ForEach([&](hc::Session& s) {
      if (s.killed()) return;
      if (s.running()) {
        running++;
      } else if (s.transaction() == chargewire::TransactionState::kOpen) {
        in_transaction++;
      } else if (s.transaction() == chargewire::TransactionState::kAborted) {
        aborted++;
      } else {
        idle++;
      }
    });
    out.push_back({"hardcharger_sessions", {{"state", "active"}}, static_cast<double>(running)});
    out.push_back({"hardcharger_sessions", {{"state", "idle"}}, static_cast<double>(idle)});
    out.push_back({"hardcharger_sessions", {{"state", "idle_in_transaction"}}, static_cast<double>(in_transaction)});
    out.push_back({"hardcharger_sessions", {{"state", "idle_in_transaction_aborted"}}, static_cast<double>(aborted)});
    out.push_back({"hardcharger_session_limit", {}, static_cast<double>(runtime.config.max_sessions)});
    out.push_back({"hardcharger_statements_active", {}, static_cast<double>(running)});
    out.push_back({"hardcharger_concurrency_limit", {}, static_cast<double>(runtime.admission.Limit())});
    out.push_back({"hardcharger_queue_depth", {{"state", "active"}}, static_cast<double>(runtime.admission.ActiveCount())});
    out.push_back({"hardcharger_queue_depth", {{"state", "queued"}}, static_cast<double>(runtime.admission.QueuedCount())});
    out.push_back({"hardcharger_draining", {}, runtime.draining ? 1.0 : 0.0});
    out.push_back({"hardcharger_health_check_status", {}, runtime.health && runtime.health->Healthy() ? 1.0 : 0.0});
    out.push_back({"process_resident_memory_bytes", {}, hc::ResidentMemoryBytes()});
    out.push_back({"hardcharger_last_exit_unclean", {}, marker.last_unclean()});
    out.push_back({"hardcharger_unclean_exits_total", {}, marker.unclean_exits()});
    if (runtime.config.enable_instrumentation) {
      const hc::InstrumentationStats& instr = runtime.instrumentation_stats;
      out.push_back({"hardcharger_instrumentation_queue_depth", {}, static_cast<double>(instr.queued.load())});
      out.push_back({"hardcharger_instrumentation_dropped_total", {}, static_cast<double>(instr.dropped.load())});
      out.push_back({"hardcharger_instrumentation_failed_total", {}, static_cast<double>(instr.failed.load())});
    }
    gauge("hardcharger_health_check_duration_seconds", runtime.health ? runtime.health->LastDurationSeconds() : NAN);
    gauge("hardcharger_tls_certificate_expiry_seconds", g_tls_certificate_not_after.load());
    gauge("process_start_time_seconds", process_start);
    gauge("process_open_fds", hc::ProcessOpenFds());
    gauge("process_threads", hc::ProcessThreads());
    const int64_t host_memory = hc::PhysicalMemoryBytes();
    gauge("hardcharger_host_memory_bytes", host_memory > 0 ? static_cast<double>(host_memory) : NAN);
    const unsigned cpus = std::thread::hardware_concurrency();
    gauge("hardcharger_host_cpus", cpus > 0 ? static_cast<double>(cpus) : NAN);
    // Read on every collection: a pod's limits can be resized in place.
    const hc::CGroupLimits cgroup = hc::ReadCGroupLimits();
    gauge("hardcharger_cgroup_memory_limit_bytes", cgroup.memory_limit_bytes);
    gauge("hardcharger_cgroup_cpu_quota_cores", cgroup.cpu_quota_cores);
    if (!database_path.empty()) {
      gauge("hardcharger_database_file_bytes", FileBytes(database_path));
      gauge("hardcharger_wal_bytes", FileBytes(database_path + ".wal"));
    }
    // DuckDB's own numbers, on this collector's connection: catalog functions and settings
    // only, nothing that reads data or waits on a client's statement. Each query fails on
    // its own, so a broken temp directory doesn't blank the memory gauges.
    bool ok = true;
    double limit = NAN, usage = NAN, temporary = NAN, threads = NAN, spill_files = NAN, spill_bytes = NAN;
    {
      std::lock_guard lock(*mutex);
      try {
        const auto row = QueryRow(connection->get(),
                                  "SELECT current_setting('memory_limit'), current_setting('threads')::DOUBLE, "
                                  "coalesce(sum(temporary_storage_bytes), 0)::DOUBLE FROM duckdb_memory()");
        if (row.size() != 3) throw std::runtime_error("no settings row");
        limit = ParseBytes(row[0]);
        threads = std::stod(row[1]);
        temporary = std::stod(row[2]);
        // duckdb_memory() reads its tags one after another. A busy pool can reuse the
        // same bytes under a different tag between reads; the engine tracks its total separately.
        usage = static_cast<double>(hc::EngineMemoryUsageBytes(backend.instance()));
      } catch (const std::exception&) {
        ok = false;
      }
      try {
        const auto row = QueryRow(
            connection->get(), "SELECT count(*)::DOUBLE, coalesce(sum(size), 0)::DOUBLE FROM duckdb_temporary_files()");
        if (row.size() != 2) throw std::runtime_error("no temporary files row");
        spill_files = std::stod(row[0]);
        spill_bytes = std::stod(row[1]);
      } catch (const std::exception&) {
        ok = false;
      }
    }
    out.push_back({"hardcharger_duckdb_memory_limit_bytes", {}, limit});
    out.push_back({"hardcharger_duckdb_memory_usage_bytes", {}, usage});
    gauge("hardcharger_duckdb_threads", threads);
    gauge("hardcharger_duckdb_temp_storage_bytes", temporary);
    gauge("hardcharger_duckdb_spill_files", spill_files);
    gauge("hardcharger_duckdb_spill_bytes", spill_bytes);
    out.push_back({"hardcharger_metrics_collection_success", {}, ok ? 1.0 : 0.0});
    out.push_back({"hardcharger_metrics_last_collection_success_seconds", {},
                   ok ? std::chrono::duration<double>(now.time_since_epoch()).count() : NAN});
    out.push_back({"hardcharger_metrics_collection_duration_seconds", {},
                   std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count()});
  });
}

bool IsBoundClusterNode(const chargewire::AppRequest& request) {
  if (!request.principal || request.principal->role != "admin" || request.principal->certificate_thumbprint.empty()) return false;
  const auto* node = request.principal->claims.if_contains("cluster_node");
  return node && node->is_string() && !node->as_string().empty();
}

}  // namespace

int main(int argc, char** argv) {
  chargewire::InitializeProcess();  // first: before anything uses OpenSSL
  // UTF-8 arguments on Windows too (a spill directory or database path with "é").
  std::vector<std::string> arguments = hc::Utf8Arguments(argc, argv);
  std::vector<char*> utf8_argv;
  for (auto& argument : arguments) utf8_argv.push_back(argument.data());
  utf8_argv.push_back(nullptr);
  argc = static_cast<int>(arguments.size());
  argv = utf8_argv.data();
  hc::Loaded loaded;
  try {
    loaded = hc::LoadConfig(argc, argv);
  } catch (const std::exception& e) {
    std::cerr << "hardcharger-server: " << e.what() << "\n\n" << hc::Usage();
    hc::embedding::Failed(e.what());
    return 2;
  }
  switch (loaded.action) {
    case hc::Action::kHelp:
      std::cout << hc::Usage();
      return 0;
    case hc::Action::kPrintOptionsJson:
      std::cout << hc::OptionsJson();
      return 0;
    case hc::Action::kLicenses: {
      // THIRD_PARTY_NOTICES.md (embedded at build time), then the embedded web UI's own.
      WriteExactly(hc::ThirdPartyNotices());
      if (const auto ui = hc::EmbeddedWebUiFileContent(hc::EmbeddedWebUiFiles(), "third-party-notices.txt")) {
        WriteExactly("\n\n");
        WriteExactly(*ui);
      }
      return 0;
    }
    case hc::Action::kVersion:
      std::cout << "Hardcharger " << hc::kVersion << "\n";
      return 0;
    case hc::Action::kPrintDuckDBVersion: {
      duckdb_v2_str version{};
      duckdb_v2_library_version(&version, nullptr);
      std::cout << std::string(version.ptr, version.len) << "\n";
      return 0;
    }
    case hc::Action::kVerifyAuditLog: {
      std::ifstream in(hc::PathFromUtf8(loaded.audit_log));
      if (!in) {
        std::cerr << "cannot read " << loaded.audit_log << "\n";
        return 1;
      }
      const auto report =
          hc::VerifyAuditLog(in, loaded.config.audit_chain_key, loaded.audit_log_partial);
      for (const auto& chain : report.chains) std::cout << "chain " << chain << "\n";
      for (const auto& problem : report.problems) std::cout << "PROBLEM: " << problem << "\n";
      if (report.records == 0) std::cout << "PROBLEM: no access-control audit records found\n";
      std::cout << report.records << " audit records, " << (report.ok() ? "intact" : "NOT intact")
                << "\n";
      return report.ok() ? 0 : 1;
    }
    case hc::Action::kVerifyTls: {
      const auto bundle = hc::FindSystemCaCertFile();
      std::cout << "verify-tls: CA bundle " << bundle.value_or(
#ifdef _WIN32
                                                     "(the Windows certificate store; or set SSL_CERT_FILE)"
#else
                                                     "(none found; set SSL_CERT_FILE)"
#endif
                                                     ) << "\n";
      try {
        const hc::HttpResponse response = hc::HttpGet(loaded.verify_tls_url);
        std::cout << "verify-tls: OK " << loaded.verify_tls_url << " -> HTTP " << response.status << "\n";
        return 0;
      } catch (const std::exception& e) {
        std::cout << "verify-tls: FAILED " << e.what() << "\n";
        return 1;
      }
    }
    case hc::Action::kVerifyCredentials:
      return hc::VerifyCredentials(loaded.config, std::cin, std::cout);
    case hc::Action::kServe:
      break;
  }
  const hc::Config& config = loaded.config;
  if (config.web_ui && hc::EmbeddedWebUiFiles().empty()) {
    std::cerr << "hardcharger-server: web_ui is on, but this build has no web UI "
                 "(build with -DHARDCHARGER_WEB_UI=<hardcharger-ui tarball>)\n";
    hc::embedding::Failed("web_ui is on, but this build has no web UI");
    return 2;
  }

  // Before any thread starts, so only stop_signals.Wait() below sees the stop requests
  // (SIGINT/SIGTERM; on Windows, the console's Ctrl+C/Ctrl+Break/close/shutdown events;
  // embedded in an app, the app's stop requests: embedding.hpp).
  hc::embedding::Stop stop_signals;
  try {
    hc::ConfigureLogging(config.log_level, config.log_format, config.log_file, config.log_emoji);
    const std::string instance_id = hc::RandomUuid();
    hc::LogFields identity = {{"instance_id", instance_id}};
    if (!config.cluster_id.empty()) identity.emplace_back("cluster_id", config.cluster_id);
    hc::SetDefaultLogFields(identity);
    // A parent that started this server with its stdin on a pipe stops it by closing the pipe,
    // which the kernel does when the parent dies (the desktop app, issue #28). The thread blocks
    // in a read until then; it is never joined, and a request made before the signal thread
    // waits is kept (StopRequests counts them). It starts once logging is configured: its log
    // line read the level while ConfigureLogging wrote it when stdin was already at its end
    // (a ThreadSanitizer report in 2.7.0's gate).
    if (config.stop_on_stdin_close) {
      std::thread([&stop_signals] {
#ifdef __linux__
        // A blocking fgetc holds stdin's FILE lock. On glibc versions that
        // acquire it during exit, SIGTERM then hangs while the parent keeps
        // the pipe open. This thread is the pipe's sole reader.
        char buffer[256];
        ssize_t n;
        do {
          n = ::read(STDIN_FILENO, buffer, sizeof(buffer));
        } while (n > 0 || (n < 0 && errno == EINTR));
#else
        while (std::fgetc(stdin) != EOF) {
        }
#endif
        hc::Log(hc::LogLevel::kInfo, "standard input closed; stopping (stop_on_stdin_close)");
        stop_signals.Wake();
      }).detach();
    }
    for (const auto& note : loaded.notes) {
      hc::Log(hc::LogLevel::kInfo, note);
    }
    // --local-cluster: the workers start now, beside this server's own startup; they stop
    // with it (local_cluster.hpp), and on their own if it dies.
    std::unique_ptr<hc::LocalCluster> local_cluster;
    if (config.local_cluster_plan) {
      local_cluster = std::make_unique<hc::LocalCluster>(config.local_cluster_plan);
      local_cluster->StartAll();
    }
    // Before DuckDB opens anything: a scan of a DuckLake table with many files holds more
    // open than the 1024 that containers and services start with (issue #8).
    if (const auto files = hc::RaiseOpenFileLimit()) {
      const auto text = [](uint64_t n) {
        return n == hc::OpenFileLimit::kUnlimited ? std::string("unlimited") : std::to_string(n);
      };
      if (files->after != files->before) {
        hc::Log(hc::LogLevel::kInfo, "raised the open-file limit",
                {{"from", text(files->before)}, {"to", text(files->after)}});
      }
      if (files->after < kLowOpenFileLimit) {
        hc::Log(hc::LogLevel::kWarning,
                "the open-file limit is low: queries over many files (DuckLake tables with many "
                "partitions) can fail with \"Too many open files\"; raise the hard limit (ulimit -Hn, "
                "docker run --ulimit nofile=1048576:1048576, systemd LimitNOFILE=)",
                {{"limit", text(files->after)}, {"hard", text(files->hard)}});
      }
    }
    // Role-based access control: the store is opened (and must be reachable) before
    // anything else.
    std::shared_ptr<hc::authz::AccessControl> access;
    // Access control's background work stops on every way out of this block, exceptions
    // included, before anything it uses is torn down (the normal path stops it earlier).
    struct StopAccessControl {
      std::shared_ptr<hc::authz::AccessControl>& access;
      ~StopAccessControl() {
        if (access) access->Shutdown();
      }
    } stop_access_control{access};
    if (!config.rbac_store_uri.empty()) {
      hc::authz::Options options;
      options.store_uri = config.rbac_store_uri;
      options.administrator_name = config.admin_username;
      options.certificate_administrators = config.mtls_admin_identities;
      options.policy_service_url = config.rbac_opa_url;
      options.policy_service_timeout = std::chrono::milliseconds(config.rbac_opa_timeout_ms);
      options.store_timeout = std::chrono::seconds(config.rbac_store_timeout_seconds);
      options.store_startup_timeout = std::chrono::seconds(config.rbac_store_startup_timeout_seconds);
      options.cluster_id = config.cluster_id;
      options.store_shared = config.rbac_store_shared;
      // This server as a holder of per-server names on a store servers share: stable across
      // restarts, never the per-start instance id. With a database file, an id kept next to it
      // (<database>.holder-id: the file holds its objects, wherever it is served from); else a
      // cluster node, its cluster and node name; else (in memory) its host and port. Two
      // running servers with one identity are refused (RbacStore::RegisterHolder).
      if (!config.database.empty() && config.database != ":memory:" && config.database.rfind("md:", 0) != 0 &&
          !config.read_only) {
        const std::filesystem::path id_path = config.database + ".holder-id";
        std::ifstream in(id_path);
        std::string id;
        if (in && std::getline(in, id) && id.size() >= 8) {
          options.server_holder = "db:" + id;
        } else {
          id = hc::RandomUuid();
          std::ofstream out(id_path, std::ios::trunc);
          out << id << "\n";
          if (out.flush()) options.server_holder = "db:" + id;
        }
      }
      if (options.server_holder.empty() && !config.cluster_node_name.empty()) {
        options.server_holder = "node:" + config.cluster_id + "/" + config.cluster_node_name;
      }
      if (options.server_holder.empty()) options.server_holder = hc::HostName() + ":" + std::to_string(config.port);
      // A cluster node whose membership is this store: several servers use it by design.
      options.cluster_mode = config.cluster_port > 0 && config.cluster_peers.empty();
      options.max_snapshot_age = std::chrono::seconds(config.rbac_max_snapshot_age_seconds);
      options.password_min_length = config.password_min_length;
      options.password_min_character_classes = config.password_min_character_classes;
      options.password_max_age_days = config.password_max_age_days;
      options.password_temporary_max_age_hours = config.password_temporary_max_age_hours;
      if (!config.rbac_ranger_url.empty()) {
        // Apache Ranger decides data access (opt-in; Validate checked the options).
        hc::authz::Options::Ranger ranger;
        ranger.url = config.rbac_ranger_url;
        ranger.service_name = config.rbac_ranger_service_name;
        ranger.cluster_name = config.rbac_ranger_cluster_name;
        ranger.username = config.rbac_ranger_username;
        ranger.password = config.rbac_ranger_password;
        ranger.ca_file = config.rbac_ranger_ca_file;
        ranger.client_cert_file = config.rbac_ranger_client_cert;
        ranger.client_key_file = config.rbac_ranger_client_key;
        ranger.poll_interval = std::chrono::milliseconds(config.rbac_ranger_poll_interval_ms);
        ranger.timeout = std::chrono::milliseconds(config.rbac_ranger_timeout_ms);
        ranger.cache_dir = config.rbac_ranger_cache_dir;
        ranger.max_policy_age = std::chrono::seconds(config.rbac_ranger_max_policy_age_seconds);
        ranger.native_roles_as_ranger_roles = config.rbac_ranger_native_roles_as_ranger_roles;
        ranger.audit_url = config.rbac_ranger_audit_url;
        ranger.audit_type = config.rbac_ranger_audit_type;
        ranger.audit_username = config.rbac_ranger_audit_username;
        ranger.audit_password = config.rbac_ranger_audit_password;
        ranger.audit_ca_file = config.rbac_ranger_audit_ca_file;
        ranger.audit_client_cert_file = config.rbac_ranger_audit_client_cert;
        ranger.audit_client_key_file = config.rbac_ranger_audit_client_key;
        ranger.audit_batch_size = static_cast<size_t>(config.rbac_ranger_audit_batch_size);
        ranger.audit_flush_interval = std::chrono::milliseconds(config.rbac_ranger_audit_flush_ms);
        ranger.audit_queue_capacity = static_cast<size_t>(config.rbac_ranger_audit_queue_capacity);
        ranger.audit_spool_dir = config.rbac_ranger_audit_spool_dir;
        ranger.audit_spool_max_bytes = static_cast<uint64_t>(config.rbac_ranger_audit_spool_max_mb) * 1024 * 1024;
        options.ranger = std::move(ranger);
      }
      // Access-control audit records form a hash chain from here on.
      hc::StartAuditChain(config.audit_chain_key);
      access = std::make_shared<hc::authz::AccessControl>(options);
      hc::Log(hc::LogLevel::kInfo,
              "role-based access control is on: users, roles and grants come from the store; "
              "sign-in token roles other than admin, and catalog_access claims, grant nothing",
              {{"store", access->store_description()}});
      if (!access->store_cluster_id().empty() && config.cluster_id.empty()) {
        hc::Log(hc::LogLevel::kWarning,
                "the access control store belongs to a cluster, and this server has no cluster_id: "
                "set cluster_id to the store's so another cluster can't open it by mistake",
                {{"store_cluster_id", access->store_cluster_id()}});
      } else if (config.rbac_store_shared && !access->store_cluster_id().empty() &&
                 access->store_cluster_id() != config.cluster_id) {
        hc::Log(hc::LogLevel::kWarning,
                "rbac_store_shared: this cluster shares the access control store, and its users, roles and "
                "grants, with another cluster",
                {{"store_cluster_id", access->store_cluster_id()}, {"cluster_id", config.cluster_id}});
      }
      if (!config.rbac_opa_url.empty()) {
        hc::Log(hc::LogLevel::kInfo,
                "access control also asks the policy service (statements are refused when it "
                "does not answer)",
                {{"url", RedactUrl(config.rbac_opa_url)}});
      }
      if (!config.rbac_ranger_url.empty()) {
        const auto health = access->ranger_health();
        hc::Log(hc::LogLevel::kInfo,
                "Apache Ranger decides data access: object and column privileges, row filters and masks "
                "come from its policies; object GRANT/REVOKE and row and masking policy DDL are refused",
                {{"url", RedactUrl(config.rbac_ranger_url)},
                 {"service", config.rbac_ranger_service_name},
                 {"policies_held", health && health->policies_held ? "true" : "false"},
                 {"audit", config.rbac_ranger_audit_url.empty()
                               ? std::string("off")
                               : config.rbac_ranger_audit_type + " " + RedactUrl(config.rbac_ranger_audit_url)}});
        if (health && !health->policies_held) {
          hc::Log(hc::LogLevel::kWarning,
                  "no Ranger policies are held yet (Ranger Admin did not answer, and there is no policy cache): "
                  "store users are refused until it answers",
                  {{"service", config.rbac_ranger_service_name}});
        }
        if (config.rbac_ranger_cache_dir.empty()) {
          hc::Log(hc::LogLevel::kWarning,
                  "rbac_ranger_cache_dir is not set: a restart while Ranger Admin is down refuses store users "
                  "until it answers");
        }
      }
    } else {
      // Without a store, the same plan check holds every principal but the
      // administrator to a non-administrator's limits, checked on each statement's own
      // plan (nested SQL included), enforces sign-in tokens' catalog_access rules
      // (per-catalog permissions) and keeps the server's own catalogs
      // (instrumentation, logs) out of non-administrators' sight.
      hc::authz::Options options;
      options.administrator_name = config.admin_username;
      options.catalog_rules_only = true;
      access = std::make_shared<hc::authz::AccessControl>(options);
    }

    std::string secret_key = config.secret_key;
    if (secret_key.empty()) {
      secret_key = hc::RandomSecretKey();
      hc::Log(hc::LogLevel::kWarning,
              "no secret_key: access tokens are valid on this process only, until it restarts");
    }
    hc::Runtime runtime(config, instance_id);
    runtime.local_cluster = local_cluster.get();
    runtime.exchange_bloom_max_bytes = config.cluster_exchange_bloom_max_bytes;
    if (config.enable_metrics) runtime.metrics.Enable();
    // Sign-in and tokens deal with the store's users; rules-only access control has none.
    const auto store_access = access && !access->catalog_rules_only() ? access : nullptr;
    if (store_access) {
      // How the access-control store is doing: whether its last poll answered, and the age of
      // the grants this server holds (seconds since it last did).
      runtime.metrics.AddCollector([store_access](std::vector<hc::Sample>& out) {
        const auto health = store_access->store_health();
        out.push_back({"hardcharger_rbac_store_up", {}, health.up ? 1.0 : 0.0});
        out.push_back({"hardcharger_rbac_snapshot_age_seconds", {}, health.snapshot_age_seconds});
        // Apache Ranger, when it decides data access: its policy download and its audit.
        if (const auto ranger = store_access->ranger_health()) {
          out.push_back({"hardcharger_ranger_policies_held", {}, ranger->policies_held ? 1.0 : 0.0});
          out.push_back({"hardcharger_ranger_policy_age_seconds", {}, ranger->policy_age_seconds});
          out.push_back({"hardcharger_ranger_policy_version", {}, static_cast<double>(ranger->policy_version)});
        }
        if (const auto audit = store_access->ranger_audit_stats()) {
          out.push_back(
              {"hardcharger_ranger_audit_events_total", {{"result", "sent"}}, static_cast<double>(audit->sent)});
          out.push_back(
              {"hardcharger_ranger_audit_events_total", {{"result", "spooled"}}, static_cast<double>(audit->spooled)});
          out.push_back(
              {"hardcharger_ranger_audit_events_total", {{"result", "dropped"}}, static_cast<double>(audit->dropped)});
          out.push_back(
              {"hardcharger_ranger_audit_post_failures_total", {}, static_cast<double>(audit->post_failures)});
          out.push_back({"hardcharger_ranger_audit_queued", {}, static_cast<double>(audit->queued)});
          out.push_back({"hardcharger_ranger_audit_spool_bytes", {}, static_cast<double>(audit->spool_bytes)});
        }
      });
      runtime.rbac_versions = [store_access] {
        const auto versions = store_access->store_versions();
        return hc::Runtime::RbacVersions{versions.schema_version, versions.data_version, versions.loaded_data_version};
      };
    }
    auto tokens = std::make_shared<hc::JwtTokenService>(
        secret_key, std::chrono::seconds(config.token_lifetime_seconds), instance_id,
        config.allow_cross_instance_tokens, hc::ParseLogLevel(config.auth_log_level), store_access);
    if (config.cluster_port != 0 && !config.cluster_id.empty()) tokens->BindToCluster(config.cluster_id);
    if (store_access) {
      // CREATE SCOPED TOKEN signs with the server's key. A weak reference: the token service
      // holds this access control, and a strong one back would keep both alive for good.
      store_access->SetScopedTokenSigner(
          [weak_tokens = std::weak_ptr<hc::JwtTokenService>(tokens)](
              const std::string& user, const std::string& scope_id, int64_t expires_at,
              const std::string& certificate_thumbprint) {
            const auto signer = weak_tokens.lock();
            if (!signer) {
              throw chargewire::Error(chargewire::ErrorCode::kServerDraining,
                                      "the server is stopping: it no longer signs tokens");
            }
            return signer->IssueScoped(user, scope_id, expires_at, certificate_thumbprint);
          });
    }
    // The limits on failed password sign-ins, shared through the store's records with the
    // other replicas (memory only without a store). Stopped on every way out of this block.
    auto login_guard = std::make_shared<hc::LoginGuard>(hc::LoginGuardSettingsFrom(config), instance_id,
                                                        hc::StoreLoginEvents(store_access));
    struct StopLoginGuard {
      std::shared_ptr<hc::LoginGuard>& guard;
      ~StopLoginGuard() {
        if (guard) guard->Stop();
      }
    } stop_login_guard{login_guard};
    if (std::string problem = login_guard->Load(); !problem.empty()) {
      hc::Log(hc::LogLevel::kWarning,
              "login guard: the access control store's sign-in records can't be read; counting failed sign-ins "
              "from now on",
              {{"error", problem}});
    }
    login_guard->Start();
    runtime.login_guard = login_guard;
    if (store_access) {
      store_access->SetSignInSummaries([guard = std::weak_ptr<hc::LoginGuard>(login_guard)](const std::string& user) {
        hc::authz::SignInSummary out;
        if (auto g = guard.lock()) {
          const auto summary = g->ForUser(user);
          out.last_sign_in_ms = summary.last_sign_in_ms;
          out.failed_sign_ins = summary.failures;
          out.last_failed_sign_in_ms = summary.last_failure_ms;
        }
        return out;
      });
      // ALTER USER ... REPLACE '<current>': limited and counted like a sign-in of the user from
      // the session's client address (its latest request's, trusted_proxies applied).
      store_access->SetPasswordAttempts([guard = std::weak_ptr<hc::LoginGuard>(login_guard), &runtime](
                                            const std::string& user, const std::string& session_id)
                                            -> std::unique_ptr<hc::authz::PasswordAttempt> {
        auto g = guard.lock();
        if (!g) return nullptr;
        std::string address;
        if (runtime.server != nullptr) {
          for (const auto& activity : runtime.server->Sessions()) {
            if (activity.session_id == session_id) address = activity.client_address;
          }
        }
        return hc::GuardPasswordAttempt(std::move(g), user, address);
      });
    }
    runtime.metrics.AddCollector([guard = std::weak_ptr<hc::LoginGuard>(login_guard)](std::vector<hc::Sample>& out) {
      auto g = guard.lock();
      if (!g) return;
      const auto counts = g->counts();
      out.push_back({"hardcharger_login_failures_total", {}, static_cast<double>(counts.failures)});
      out.push_back({"hardcharger_login_locks_total", {}, static_cast<double>(counts.locks)});
      out.push_back({"hardcharger_login_throttled_total", {{"reason", "locked"}},
                     static_cast<double>(counts.throttled_locked)});
      out.push_back({"hardcharger_login_throttled_total", {{"reason", "user_backoff"}},
                     static_cast<double>(counts.throttled_user)});
      out.push_back({"hardcharger_login_throttled_total", {{"reason", "address_backoff"}},
                     static_cast<double>(counts.throttled_address)});
      out.push_back({"hardcharger_login_locks_active", {}, static_cast<double>(counts.active_locks)});
    });
    if (config.password_min_length < 8) {
      hc::Log(hc::LogLevel::kWarning,
              "password_min_length is below 8: short passwords fall to guessing quickly; 12 or more is recommended",
              {{"setting", "password_min_length"}, {"value", std::to_string(config.password_min_length)},
               {"recommended_minimum", "12"}});
    }
    {
      // The administrator's password is the operator's (not checked like a store user's), so
      // one the policy would refuse is only a warning.
      hc::authz::PasswordPolicy policy{config.password_min_length, config.password_min_character_classes, 0, 0};
      if (!config.admin_password.empty() && !hc::authz::CheckPasswordPolicy(config.admin_password, policy).ok()) {
        hc::Log(hc::LogLevel::kWarning,
                "the administrator's password is weaker than the password policy asks of store users "
                "(password_min_length, password_min_character_classes): choose a longer one");
      }
    }
    auto backend = std::make_shared<hc::Backend>(runtime, access);
    const hc::IdentityProvider provider = hc::DiscoverIdentityProvider(config);
    auto client_tokens = std::make_shared<hc::PortTokens>(tokens, hc::PortTokens::Listener::kClient);
    auto authenticator = std::make_shared<hc::Authenticator>(
        config, store_access, [client_tokens](std::string_view token) { return client_tokens->Validate(token); },
        provider.jwks, login_guard);
    backend->StartHealthCheck();

    std::unique_ptr<hc::MetricsEndpoint> metrics_endpoint;
    std::unique_ptr<ExitMarker> exit_marker;
    if (config.enable_metrics) {
      exit_marker = std::make_unique<ExitMarker>(config);
      InstallCollectors(runtime, *backend, *exit_marker);
      if (config.metrics_port != 0) {
        metrics_endpoint = std::make_unique<hc::MetricsEndpoint>(runtime.metrics, config.metrics_bind_address,
                                                                 static_cast<uint16_t>(config.metrics_port));
        metrics_endpoint->Start();
      }
    }

    // The membership and the exchange (made further down, with the cluster port) outlive both
    // servers, so they are declared before them: the servers' sessions are destroyed with the
    // servers, after "stopped", and what a session still holds then points into these (an
    // exchange stage's release locks the exchange service; a peer link given back locks its
    // peer's pool). Declared after them, they went first, and a stage session that no client
    // had closed (its asking node had stopped) aborted the node at exit: "mutex lock failed:
    // Invalid argument". Both are made from `runtime` and their options alone.
    std::unique_ptr<hc::ClusterRegistry> cluster;
    std::unique_ptr<hc::ExchangeService> exchange_service;

    chargewire::ServerOptions server_options = ServerOptionsFrom(config);
    // The web UI's contract and its relay to other servers (web_relay.hpp), on the UI's
    // own origin; the Relay outlives the server.
    std::unique_ptr<hc::web::Relay> relay;
    if (config.web_ui) {
      hc::web::RelayOptions relay_options;
      relay_options.local_server = true;
      relay_options.remote_servers = config.web_ui_remote_servers;
      relay_options.version = hc::kVersion;
      relay_options.log = [](bool warning, const std::string& message, const hc::web::RelayLogFields& fields) {
        hc::LogFields out{{"component", "web_ui"}};
        for (const auto& field : fields) out.push_back(field);
        hc::Log(warning ? hc::LogLevel::kWarning : hc::LogLevel::kInfo, message, out);
      };
      relay = std::make_unique<hc::web::Relay>(std::move(relay_options));
      server_options.app_endpoints = relay->Endpoints();
    }
    // Statements a node holds for another node's client (pass-through scans, Chargewire
    // §6.2): registered over the cluster port, read over this one.
    auto aliases = chargewire::MakeAliasRegistry();
    server_options.aliases = aliases;
    server_options.browser_sign_in = MakeBrowserSignIn(config, provider, authenticator);
    server_options.max_browser_sign_ins = static_cast<std::size_t>(config.oauth_max_flows);
    // The client port takes no token minted for the cluster's own work (PortTokens).
    chargewire::Server server(std::move(server_options), backend, authenticator, client_tokens);
    // For the SQL functions that see and cancel sessions; nothing calls them before Start(),
    // and every engine thread has stopped before `server` goes.
    runtime.server = &server;
    // The cluster port (cluster.hpp): a second Chargewire server on which only the cluster's
    // nodes connect, with node certificates chained to the cluster CA (or, for development,
    // in plaintext on the shared secret key), and the membership that runs over it.
    std::unique_ptr<chargewire::Server> cluster_server;
    // A start that fails further down (a port taken, a membership store that refuses) unwinds
    // through here with the cluster port already answering the other nodes. It stops first, and
    // its sessions with it: they use the membership and the exchange, which go after both servers.
    struct ClusterPortStop {
      std::unique_ptr<chargewire::Server>& port;
      ~ClusterPortStop() {
        try {
          if (port) port->Stop();
        } catch (...) {  // NOLINT(bugprone-empty-catch): the node is stopping on another error
        }
      }
    } cluster_port_stop{cluster_server};
    // Set once `server` and `cluster_server` are gone (this is declared after both). A session
    // end that access control asks for after that reaches neither: the ender below is
    // cleared before they go, and the clearing waits for a call under way.
    auto servers_gone = std::make_shared<std::atomic<bool>>(false);
    struct MarkServersGone {
      std::shared_ptr<std::atomic<bool>> gone;
      ~MarkServersGone() { *gone = true; }
    } mark_servers_gone{servers_gone};
    if (store_access) {
      // A session access control ends (the user's password changed, the user was dropped or
      // disabled, a scoped token revoked) ends in the server too: it leaves the listings now.
      // No cancel first: the session's guard already stopped what it ran, and the statement
      // still running may be the session's own change of its password, whose answer must reach
      // its client before the session goes (once_answered). The store's poller asks this
      // until access control stops, which on a start that fails is after these servers go.
      store_access->SetSessionEnder(
          [&runtime, servers_gone](const std::string& id, const chargewire::Error& why) {
            hc::test_hooks::BeforeSessionEnder();
            if (*servers_gone) {
              hc::Log(hc::LogLevel::kError, "access control ended a session after the servers stopped",
                      {{"session_id", id}});
              return;
            }
            runtime.sessions.Kill(id);
            for (chargewire::Server* server : {runtime.server, runtime.cluster_server}) {
              if (server != nullptr && server->EndSession(id, why, /*once_answered=*/true)) break;
            }
          });
    }
    // Cleared before the servers go, on every way out of this block (declared after them).
    struct ClearSessionEnder {
      std::shared_ptr<hc::authz::AccessControl> access;
      ~ClearSessionEnder() {
        if (access) access->SetSessionEnder(nullptr);
      }
    } clear_session_ender{store_access};
    if (config.cluster_enabled && config.cluster_port != 0) {
      const bool node_certificates = !config.cluster_insecure_peers;
      chargewire::ServerOptions cluster_options = ServerOptionsFrom(config);
      cluster_options.port = static_cast<uint16_t>(config.cluster_port);
      // A local cluster's nodes talk over loopback, whatever `host` opens to clients.
      if (config.local_cluster_plan) cluster_options.host = "127.0.0.1";
      cluster_options.health_port = 0;
      cluster_options.browser_sign_in = nullptr;
      cluster_options.plain_handler = nullptr;
      cluster_options.cors_allowed_origins.clear();
      cluster_options.trusted_proxies.clear();
      cluster_options.tls.reset();
      cluster_options.aliases = aliases;
      cluster_options.serve_as_aliases = true;  // only the nodes submit here
      cluster_options.write_timeout = std::chrono::seconds(config.cluster_stream_idle_seconds);
      // The cluster port's statements are mostly stage parts that wait on other nodes' rows: a
      // thread each, holding no CPU while it waits. Chargewire's default (two per core) let one
      // TPC-DS statement's parts take every thread of a 4-CPU node, and the parts they waited for
      // queued behind them until the statement timed out (q58, q88). The planner keeps a
      // statement's parts on a node below this (kMaxStagePartsPerNode).
      cluster_options.engine_threads = hc::ClusterPortEngineThreads();
      if (node_certificates) {
        chargewire::TlsOptions tls;
        tls.certificate_chain_file = config.cluster_cert;
        tls.private_key_file = config.cluster_key;
        tls.client_ca_file = config.cluster_ca_cert;
        tls.require_client_certificate = true;
        tls.client_crl_file = config.cluster_crl_file;
        tls.client_identity_source = config.cluster_identity_source == "subject_cn"
                                         ? chargewire::ClientIdentitySource::kSubjectCn
                                         : chargewire::ClientIdentitySource::kSanUri;
        tls.on_crl_reload = [](bool ok, const std::string& message) {
          hc::Log(ok ? hc::LogLevel::kInfo : hc::LogLevel::kError, message, {{"component", "cluster-tls"}});
        };
        cluster_options.tls = std::move(tls);
        // A peer's poll of this node (hc::kMemberPath): its row, answered on an I/O thread, never
        // queued behind the statements on the engine threads. Only for a node of this cluster: a
        // token the nodes mint for each other (ClusterOptions::mint_token, checked on the I/O
        // thread against this cluster's secret key) that names a node, sent over the port's
        // mutual TLS, bound to the certificate the connection shows. A certificate the CA signed
        // for anyone else, or another cluster's node, is refused: 401 without a valid token of
        // this cluster's, 403 with one that is not a node's certificate-bound poll token.
        chargewire::AppEndpoint member;
        member.prefix = hc::kMemberPath;
        member.requires_token = true;
        member.handler = [&runtime](chargewire::AppRequest& request) -> boost::asio::awaitable<chargewire::AppResponse> {
          chargewire::AppResponse response;
          response.content_type = "application/json";
          if (request.path != hc::kMemberPath || (request.method != "GET" && request.method != "HEAD") ||
              runtime.cluster == nullptr) {
            response.status = 404;
            response.body = R"({"error":"not_found"})";
            co_return response;
          }
          // Bound to a certificate (Chargewire checked the connection showed it): only a node's poll token.
          if (!IsBoundClusterNode(request)) {
            response.status = 403;
            response.body = R"({"error":"forbidden","detail":"only a node of this cluster may read its member row"})";
            co_return response;
          }
          response.headers.emplace_back("Cache-Control", "no-store");
          response.body = runtime.cluster->SelfMemberJson();
          co_return response;
        };
        cluster_options.app_endpoints.push_back(std::move(member));
      }
      chargewire::AppEndpoint admission;
      admission.prefix = std::string(hc::kAdmissionPath) + "/";
      admission.requires_token = true;
      admission.handler = [&runtime, node_certificates](chargewire::AppRequest& request) -> boost::asio::awaitable<chargewire::AppResponse> {
        chargewire::AppResponse response;
        response.content_type = "application/json";
        response.headers.emplace_back("Cache-Control", "no-store");
        const auto* node = request.principal ? request.principal->claims.if_contains("cluster_node") : nullptr;
        if (!request.principal || request.principal->role != "admin" || !node || !node->is_string() || node->as_string().empty() ||
            (node_certificates && !IsBoundClusterNode(request))) {
          response.status = 403;
        } else if (request.method != "POST" || !runtime.cluster) {
          response.status = 404;
        } else if (!node_certificates && request.path == hc::kDevelopmentMemberPath) {
          response.body = runtime.cluster->SelfMemberJson();
        } else if (request.path == hc::kExchangeAddressPath && runtime.exchange) {
          const std::string address = runtime.config.cluster_exchange_mode == "object_store" ? "" : runtime.exchange->network().endpoint();
          response.body = boost::json::serialize(boost::json::object{{"endpoint", address}});
        } else if (request.path.starts_with(hc::kStageSpecPath)) {
          response.status = 404;
          const auto hash = request.path.substr(std::string_view(hc::kStageSpecPath).size());
          if (runtime.exchange && hash.size() == 64) {
            try {
              response.body = runtime.exchange->PostedSpec(hash, true);
              response.status = 200;
            } catch (const chargewire::Error&) {
              // The coordinator already retired the attempt.
            }
          }
        } else {
          hc::AdmissionBlock blocked;
          response.status = runtime.cluster->AdmissionRequest(std::string(node->as_string()), request.path, &blocked);
          // Older coordinators match the v1 response body byte for byte.
          if (response.status == 202)
            response.headers.emplace_back("Hardcharger-Admission-Wait",
                                          blocked.resource + ":" + std::to_string(blocked.ahead));
          response.body = R"({"admission":1})";
        }
        co_return response;
      };
      cluster_options.app_endpoints.push_back(std::move(admission));
      if (config.cluster_identity_source == "subject_cn" && !config.cluster_insecure_peers) {
        hc::Log(hc::LogLevel::kInfo,
                "cluster_identity_source is subject_cn: every certificate the cluster CA signed is a node of "
                "this cluster, so the CA must be this cluster's alone",
                {{"cluster_ca_cert", config.cluster_ca_cert}});
      }
      auto cluster_authenticator = std::make_shared<hc::ClusterAuthenticator>(
          config.cluster_id, config.admin_username, authenticator, node_certificates,
          config.cluster_identity_source == "subject_cn");
      auto cluster_tokens = std::make_shared<hc::PortTokens>(tokens, hc::PortTokens::Listener::kCluster);
      cluster_server = std::make_unique<chargewire::Server>(std::move(cluster_options), backend, cluster_authenticator, cluster_tokens);
      runtime.cluster_server = cluster_server.get();

      hc::ClusterOptions membership;
      membership.cluster_id = config.cluster_id;
      membership.node_name = config.cluster_node_name.empty() ? hc::HostName() : config.cluster_node_name;
      membership.advertise_url = config.cluster_advertise_url.empty()
                                     ? std::string(node_certificates ? "https://" : "http://") + hc::HostName() + ":" +
                                           std::to_string(config.cluster_port)
                                     : config.cluster_advertise_url;
      membership.client_url = config.cluster_client_url;
      membership.role = config.cluster_role;
      membership.heartbeat = std::chrono::seconds(config.cluster_heartbeat_seconds);
      membership.node_timeout = std::chrono::seconds(config.cluster_node_timeout_seconds);
      // Membership lives in the access-control store when that is PostgreSQL (a DuckDB file
      // or memory store serves one server, and can't hold a cluster).
      const std::string& store_uri = config.rbac_store_uri;
      if (!store_uri.empty() && store_uri != "memory" && !store_uri.starts_with("duckdb:") &&
          hc::authz::RbacStore::DuckDBFile(store_uri).empty()) {
        membership.store_uri = store_uri;
      }
      membership.store_timeout = std::chrono::seconds(config.rbac_store_timeout_seconds);
      membership.peers = config.cluster_peers;
      membership.tls = node_certificates;
      membership.ca_cert = config.cluster_ca_cert;
      membership.cert = config.cluster_cert;
      membership.key = config.cluster_key;
      membership.crl_file = config.cluster_crl_file;
      membership.identity_is_cn = config.cluster_identity_source == "subject_cn";
      membership.mint_token = [tokens, admin = config.admin_username, node = membership.node_name] {
        chargewire::Principal principal;
        principal.name = admin;
        principal.role = "admin";
        principal.auth_method = "cluster";
        principal.claims["cluster_node"] = node;
        return tokens->Issue(principal).token;
      };
      if (node_certificates) {
        membership.mint_member_token = [tokens, admin = config.admin_username, node = membership.node_name](const std::string& thumbprint) {
          chargewire::Principal principal;
          principal.name = admin;
          principal.role = "admin";
          principal.auth_method = "cluster";
          principal.claims["cluster_node"] = node;
          principal.certificate_thumbprint = thumbprint;
          return tokens->Issue(principal).token;
        };
      }
      membership.secret_key = secret_key;
      membership.hardcharger_version = hc::kVersion;
      membership.duckdb_version = backend->duckdb_version();
      membership.hostname = hc::HostName();
      membership.threads = runtime.instance_info.cpu_count;
      // What the engine has on this node: the memory limit less the streams' part of it
      // (cluster_memory.hpp), which is what plans are costed against.
      membership.memory_limit_bytes = hc::MemoryLimitBytes(config.memory_limit.empty() ? "80%" : config.memory_limit,
                                                           runtime.instance_info.memory_total_bytes);
      if (runtime.node_memory.engine > 0) membership.memory_limit_bytes = runtime.node_memory.engine;
      // A node's share, not the machine's: the threads and memory limit its engine runs with,
      // as its init SQL or a later SET GLOBAL left them (a local cluster's nodes, a node given
      // threads or memory_limit below the machine's).
      membership.resources = [&runtime]() -> std::optional<std::pair<int32_t, int64_t>> {
        const auto instance = runtime.engine_instance;
        if (instance == nullptr) return std::nullopt;
        return std::pair{hc::EngineThreads(instance), hc::EngineMemoryLimitBytes(instance)};
      };
      // The exchange's node-to-node connections (exchange_net.hpp): their own port, the same node certificates.
      {
        hc::exchange::NetworkOptions net;
        net.cluster_id = config.cluster_id;
        net.node_name = membership.node_name;
        net.instance_id = runtime.instance_id;
        net.tls = node_certificates;
        net.ca_cert = config.cluster_ca_cert;
        net.cert = config.cluster_cert;
        net.key = config.cluster_key;
        net.names_only = config.cluster_identity_source == "subject_cn";
        net.crl_file = config.cluster_crl_file;  // as on the cluster port, reloaded when it changes
        net.secret_key = secret_key;
        net.bind_host = config.local_cluster_plan ? "127.0.0.1" : config.host;
        net.port = static_cast<uint16_t>(config.cluster_exchange_port);
        // What peers dial: the host of the node's cluster URL.
        std::string host = membership.advertise_url;
        if (const auto scheme = host.find("://"); scheme != std::string::npos) host = host.substr(scheme + 3);
        if (const auto slash = host.find('/'); slash != std::string::npos) host = host.substr(0, slash);
        if (const auto at = host.rfind('@'); at != std::string::npos) host = host.substr(at + 1);
        if (!host.empty() && host.front() == '[') host = host.substr(0, host.find(']') + 1);
        else if (const auto colon = host.rfind(':'); colon != std::string::npos) host = host.substr(0, colon);
        net.advertise_host = host;
        net.peer_timeout = std::chrono::seconds(config.cluster_node_timeout_seconds);
        net.log = [](bool warning, const std::string& message, const std::vector<std::pair<std::string, std::string>>& fields) {
          hc::LogFields out{{"component", "exchange"}};
          for (const auto& f : fields) out.push_back(f);
          hc::Log(warning ? hc::LogLevel::kWarning : hc::LogLevel::kInfo, message, out);
        };
        exchange_service = std::make_unique<hc::ExchangeService>(runtime, std::move(net));
        runtime.exchange = exchange_service.get();
      }
      cluster = std::make_unique<hc::ClusterRegistry>(runtime, std::move(membership));
      runtime.cluster = cluster.get();
      runtime.distribution = config.cluster_distribution == "off" ? 0 : config.cluster_distribution == "force" ? 2 : 1;
      // The stages a node holds live in the engine's buffer pool, under its memory limit
      // (cluster_memory.hpp); with a cap of their own (cluster_stage_memory_bytes), what is
      // past it spills to a directory of the node's own.
      {
        const hc::NodeMemory& memory = runtime.node_memory;
        if (memory.limit <= 0) runtime.stages.SetMemoryLimit(config.cluster_stage_memory_bytes);  // an engine without a limit
        const std::string stages_dir = runtime.stages.directory();
        hc::Log(hc::LogLevel::kInfo, "cluster stages",
                {{"memory_bytes", std::to_string(runtime.stages.memory_bytes())}, {"spill_dir", stages_dir},
                 {"node_memory_limit_bytes", std::to_string(memory.limit)},
                 {"engine_memory_limit_bytes", std::to_string(memory.engine)},
                 {"stream_memory_bytes", std::to_string(memory.streams)}});
      }
      // A fragment runs on another node as the user who asked: a token of theirs that every
      // node accepts, unbound from this connection's certificate, never a node's.
      // It names this node (and this process of it) as the one whose work the session does: a node that
      // sees this one gone ends the sessions this one opened there (hc::kCoordinatorClaim).
      runtime.mint_token = [tokens, node = cluster->options().node_name, instance = runtime.instance_id](const chargewire::Principal& who) {
        chargewire::Principal principal = who;
        principal.certificate_thumbprint.clear();
        principal.claims.erase("token_id");
        principal.claims.erase("cluster_node");
        if (principal.claims.contains(hc::kOriginSessionClaim) && !principal.claims.contains(hc::kAdmissionClaim)) {
          principal.claims[hc::kAdmissionClaim] = "forwarded";
        }
        principal.claims[hc::kCoordinatorClaim] = boost::json::object{{"node", node}, {"instance", instance}};
        return tokens->Issue(principal).token;
      };
      if (!node_certificates) {
        hc::Log(hc::LogLevel::kWarning,
                "cluster_insecure_peers: the cluster port is plaintext and any holder of secret_key is a node. "
                "For development only; give the nodes certificates (cluster_ca_cert, cluster_cert, cluster_key)");
      }
    }
    // A node joins the cluster before it takes a client: its cluster port first (the
    // registry replays the cluster's objects through it), then membership, then clients.
    if (cluster_server) {
      // A node that exchanges only through object storage opens no exchange port at all: it needs no inbound
      // connection from the other nodes (it says no exchange endpoint, so direct exchanges can't pick it).
      if (config.cluster_exchange_mode != "object_store") {
        exchange_service->Start();  // throws when its port can't be had: the node doesn't start
      } else {
        exchange_service->StartReaper();  // the leases of what other nodes opened here
      }
      cluster_server->Start();
      cluster->Start();  // throws when the membership store refuses: the node doesn't start
    }
    // The files of distributed writes that never committed (write_orphans.hpp), swept by the
    // first live node.
    std::unique_ptr<hc::WriteOrphanSweeper> write_sweeper;
    if (cluster) {
      write_sweeper = std::make_unique<hc::WriteOrphanSweeper>(
          runtime, backend->instance(), std::chrono::seconds(config.cluster_write_orphan_lease_seconds));
      write_sweeper->Start();
    }
    server.Start();
    // Addresses a person can open: on a wildcard bind (0.0.0.0, ::), localhost and this
    // machine's name (with TLS, the certificate's name), never the bind address itself.
    const bool tls = !config.tls_cert.empty();
    const std::vector<std::string> bases =
        hc::UsableBaseUrls(config.host, server.port(), tls,
                           tls ? hc::CertificateDnsNames(config.tls_cert) : std::vector<std::string>{}, hc::HostName());
    auto urls = [&](std::string_view path) {
      std::vector<std::string> out;
      for (const auto& base : bases) out.push_back(base + std::string(path));
      return out;
    };
    // The first as url, any others as also (comma-separated); listen is the bind address.
    auto url_fields = [&](std::string_view path) {
      const std::vector<std::string> all = urls(path);
      hc::LogFields fields{{"url", all.front()}};
      std::string also;
      for (std::size_t i = 1; i < all.size(); ++i) also += (also.empty() ? "" : ",") + all[i];
      if (!also.empty()) fields.emplace_back("also", also);
      return fields;
    };
    if (config.banner) {
      hc::WriteToTextLog(hc::Banner({.version = hc::kVersion,
                                     .chargewire_version = hc::kChargewireVersion,
                                     .duckdb_version = backend->duckdb_version(),
                                     .label = config.web_ui ? "UI" : "Chargewire",
                                     .urls = config.web_ui ? urls("/ui/") : urls("/chargewire")}));
    }
    hc::LogFields ready{{"version", hc::kVersion}, {"duckdb", backend->duckdb_version()}};
    for (auto& field : url_fields("/chargewire")) ready.push_back(std::move(field));
    const bool v6 = config.host.find(':') != std::string::npos && !config.host.starts_with('[');
    ready.emplace_back("listen", (v6 ? "[" + config.host + "]" : config.host) + ":" + std::to_string(server.port()));
    // "off": metrics are off; "none": metrics in SQL only (metrics_port 0).
    ready.emplace_back("metrics_port", metrics_endpoint ? std::to_string(metrics_endpoint->port())
                                       : config.enable_metrics ? "none" : "off");
    ready.emplace_back("browser_sign_in", config.oauth_client_id.empty() ? "off" : "on");
    ready.emplace_back("database", config.database);
    if (cluster) {
      ready.emplace_back("cluster_port", std::to_string(cluster_server->port()));
      ready.emplace_back("detected_cpus", std::to_string(std::thread::hardware_concurrency()));
      ready.emplace_back("cluster_port_engine_threads", std::to_string(hc::ClusterPortEngineThreads()));
      ready.emplace_back("cluster_node", cluster->options().node_name);
      ready.emplace_back("cluster_membership", cluster->mode());
      ready.emplace_back("exchange_endpoint", exchange_service->network().endpoint());
    }
    for (const auto& [name, value] : runtime.duckdb_startup) {
      ready.emplace_back("duckdb." + name, hc::RedactCredentials(value));
    }
    hc::LogSuccess("Hardcharger is ready", ready);
    if (config.web_ui) {
      hc::LogFields ui = url_fields("/ui/");
      ui.emplace_back("version", std::string(hc::EmbeddedWebUiVersion()));
      ui.emplace_back("remote_servers", config.web_ui_remote_servers ? "on" : "off");
      hc::Log(hc::LogLevel::kInfo, "the web UI is on", ui);
    }
    hc::embedding::Ready(server.port());
    hc::test_hooks::AfterReady();

    // First signal: with graceful_shutdown, drain (finish running work, refuse new work)
    // for up to shutdown_grace_period_seconds, both live-adjustable with SET GLOBAL;
    // otherwise stop at once. A second signal always stops at once.
    std::atomic<bool> exiting = false;
    std::thread watcher;
    // Both listeners stop together (the cluster port's sessions are the other nodes').
    auto stop_servers = [&server, cluster = cluster_server.get()] {
      if (cluster != nullptr) cluster->Stop();
      server.Stop();
    };
    std::thread signals([&] {
      stop_signals.Wait();
      if (exiting) return;
      if (!runtime.graceful_shutdown) {
        hc::Log(hc::LogLevel::kInfo, "stopping (graceful_shutdown is off)");
        stop_servers();
        return;
      }
      runtime.draining = true;
      hc::Log(hc::LogLevel::kInfo, "draining; signal again to stop now",
              {{"shutdown_grace_period_seconds", std::to_string(runtime.shutdown_grace_period_seconds.load())}});
      server.Drain(std::chrono::hours(24 * 365));
      if (cluster_server) cluster_server->Drain(std::chrono::hours(24 * 365));
      const auto started = std::chrono::steady_clock::now();
      // The watcher outlives this thread (a second signal stops the server here and this
      // thread returns, while the watcher runs until main() sets `exiting`), so it takes
      // nothing from this frame by reference: `started` is copied, and the rest are
      // main()'s, which joins both threads before they go. Reading `started` by reference
      // after this thread had gone aborted the server under AddressSanitizer
      // (stack-use-after-return) now and then on a forced stop.
      watcher = std::thread([&exiting, &runtime, &stop_servers, started] {
        while (!exiting) {
          const int64_t grace = runtime.shutdown_grace_period_seconds.load();
          if (grace > 0 && std::chrono::steady_clock::now() - started >= std::chrono::seconds(grace)) {
            hc::Log(hc::LogLevel::kInfo, "grace period over; stopping");
            stop_servers();
            return;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
      });
      stop_signals.Wait();
      if (exiting) return;
      hc::Log(hc::LogLevel::kInfo, "stopping now");
      stop_servers();
    });

    server.Wait();
    if (cluster_server) {
      cluster_server->Stop();
      cluster_server->Wait();
    }
    if (write_sweeper) write_sweeper->Stop();
    if (cluster) cluster->Stop();  // records this node as gone while the store is still reachable
    if (local_cluster) local_cluster->StopAll();
    if (exchange_service) exchange_service->Stop();
    // Wake the signal thread (it may still wait for a signal) so nothing outlives the server.
    exiting = true;
    stop_signals.Wake();
    signals.join();
    if (watcher.joinable()) watcher.join();
    login_guard->Stop();             // its last records reach the store first
    if (access) access->Shutdown();  // the store poller, before the engine and DuckDB go
    if (metrics_endpoint) metrics_endpoint->Stop();
    if (exit_marker) exit_marker->Clean();
    backend->StopHealthCheck();
    backend->StopInstrumentation();
    hc::LogSuccess("stopped");
  } catch (const hc::InitSqlError& e) {
    // (Its message is loggable as it is: engine.cc built it from the masked statement.)
    hc::LogFatal(e.what());
    hc::embedding::Failed(e.what());
    return 1;
  } catch (const std::exception& e) {
    // The last resort, for whatever escaped the code that should have handled it: such an
    // error may quote a connection string (the store's, an ATTACH's) or a credential, so it
    // gets the redaction the store's and the engine's errors get (and so does the app that
    // embeds the server).
    std::vector<std::string> hidden = {config.rbac_store_uri};
    for (const auto& [name, value] : config.duckdb) hidden.push_back(value);
    const std::string error = hc::RedactCredentials(e.what(), hidden);
    hc::LogFatal(error);
    hc::embedding::Failed(error);
    return 1;
  }
  return 0;
}
