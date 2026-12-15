#include "metrics.hpp"

#include <cmath>
#include <format>
#include <set>

namespace hardcharger {

namespace {

const std::vector<double>& DurationBounds() {
  static const std::vector<double> bounds = {0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5,
                                             1,     2.5,  5,     10,   30,  60,   300};
  return bounds;
}

std::string Escape(std::string_view text, bool label) {
  std::string out;
  for (char c : text) {
    if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (c == '"' && label) out += "\\\"";
    else out += c;
  }
  return out;
}

std::string FormatValue(double value) {
  if (std::isnan(value)) return "NaN";
  if (std::isinf(value)) return value > 0 ? "+Inf" : "-Inf";
  if (value == std::floor(value) && std::fabs(value) < 1e15) return std::format("{}", static_cast<int64_t>(value));
  return std::format("{}", value);
}

std::string FamilyOf(std::string_view name) {
  for (std::string_view suffix : {"_bucket", "_count", "_sum"}) {
    if (name.ends_with(suffix)) {
      const std::string base(name.substr(0, name.size() - suffix.size()));
      if (Family(base).type == "histogram") return base;
    }
  }
  return std::string(name);
}

}  // namespace

std::string_view StatementKindName(StatementKind kind) {
  switch (kind) {
    case StatementKind::kRead: return "read";
    case StatementKind::kWrite: return "write";
    case StatementKind::kDdl: return "ddl";
    case StatementKind::kOther: return "other";
  }
  return "other";
}

StatementKind ClassifyStatement(DUCKDB_V2_STATEMENT_TYPE type) {
  switch (type) {
    case DUCKDB_V2_STATEMENT_TYPE_SELECT:
    case DUCKDB_V2_STATEMENT_TYPE_EXPLAIN:
    case DUCKDB_V2_STATEMENT_TYPE_RELATION:
      return StatementKind::kRead;
    case DUCKDB_V2_STATEMENT_TYPE_INSERT:
    case DUCKDB_V2_STATEMENT_TYPE_UPDATE:
    case DUCKDB_V2_STATEMENT_TYPE_DELETE:
    case DUCKDB_V2_STATEMENT_TYPE_MERGE_INTO:
    case DUCKDB_V2_STATEMENT_TYPE_COPY:
    case DUCKDB_V2_STATEMENT_TYPE_COPY_DATABASE:
      return StatementKind::kWrite;
    case DUCKDB_V2_STATEMENT_TYPE_CREATE:
    case DUCKDB_V2_STATEMENT_TYPE_CREATE_FUNC:
    case DUCKDB_V2_STATEMENT_TYPE_ALTER:
    case DUCKDB_V2_STATEMENT_TYPE_DROP:
    case DUCKDB_V2_STATEMENT_TYPE_ATTACH:
    case DUCKDB_V2_STATEMENT_TYPE_DETACH:
      return StatementKind::kDdl;
    default:
      return StatementKind::kOther;
  }
}

std::string_view ClassifyStatementError(std::string_view message) {
  if (message.starts_with("Out of Memory Error")) return "out_of_memory";
  if (message.starts_with("IO Error")) return "io";
  if (message.starts_with("Catalog Error")) return "catalog";
  if (message.starts_with("Parser Error")) return "syntax";
  if (message.starts_with("Permission denied") || message.starts_with("Permission Error")) return "permission";
  if (message.starts_with("INTERRUPT Error")) return "cancelled";
  return "other";
}

FamilyInfo Family(std::string_view name) {
  static const std::map<std::string_view, FamilyInfo> kFamilies = {
      {"hardcharger_statements_total", {"counter", "Client statements finished, by status."}},
      {"hardcharger_statement_errors_total", {"counter", "Failed client statements, by error class."}},
      {"hardcharger_statement_duration_seconds", {"histogram", "Client statement run time, by kind."}},
      {"hardcharger_sessions_opened_total", {"counter", "Client sessions opened."}},
      {"hardcharger_sessions_reaped_total", {"counter", "Client sessions ended for being idle or killed."}},
      {"hardcharger_queue_rejected_total", {"counter", "Statements the queue refused or timed out."}},
      {"hardcharger_queue_admin_bypass_total", {"counter", "Statements that skipped the queue."}},
      {"hardcharger_queue_wait_seconds", {"histogram", "Time statements waited in the queue."}},
      {"hardcharger_build_info", {"gauge", "Server build: version, DuckDB version."}},
      {"hardcharger_up_seconds", {"gauge", "Seconds since the server started."}},
      {"hardcharger_sessions", {"gauge", "Open client sessions, by state."}},
      {"hardcharger_session_limit", {"gauge", "max_sessions (0: unlimited)."}},
      {"hardcharger_statements_active", {"gauge", "Statements running now."}},
      {"hardcharger_concurrency_limit", {"gauge", "max_concurrent_statements (0: no queue)."}},
      {"hardcharger_queue_depth", {"gauge", "Statements holding or waiting for a queue slot."}},
      {"hardcharger_draining", {"gauge", "1 while the server shuts down."}},
      {"hardcharger_health_check_status", {"gauge", "1 when the health check passes."}},
      {"hardcharger_rbac_store_up", {"gauge", "1 when the access-control store answered its last poll."}},
      {"hardcharger_rbac_snapshot_age_seconds",
       {"gauge", "Seconds since the access-control store last answered: the age of the grants in force."}},
      {"hardcharger_ranger_policies_held",
       {"gauge", "1 when Apache Ranger policies are held (from Ranger Admin or the policy cache)."}},
      {"hardcharger_ranger_policy_age_seconds",
       {"gauge", "Seconds since Ranger Admin last answered every download (+Inf: never)."}},
      {"hardcharger_ranger_policy_version", {"gauge", "Ranger policy version in force (-1: none)."}},
      {"hardcharger_ranger_audit_events_total",
       {"counter", "Audit events for Ranger's audit store, by result (sent, spooled, dropped)."}},
      {"hardcharger_ranger_audit_post_failures_total",
       {"counter", "Requests to Ranger's audit store that failed or were refused."}},
      {"hardcharger_ranger_audit_queued", {"gauge", "Audit events waiting in memory to be sent."}},
      {"hardcharger_ranger_audit_spool_bytes", {"gauge", "Bytes of audit events waiting in the spool."}},
      {"hardcharger_login_failures_total", {"counter", "Password sign-ins refused for a wrong user name or password."}},
      {"hardcharger_login_throttled_total",
       {"counter",
        "Password sign-ins refused before the check (locked pair, per-user or per-address delay), by reason."}},
      {"hardcharger_login_locks_total", {"counter", "(user, client address) pairs this server locked."}},
      {"hardcharger_login_locks_active", {"gauge", "(user, client address) pairs locked now."}},
      {"hardcharger_metrics_collection_success", {"gauge", "1 when the last collection succeeded."}},
      {"hardcharger_metrics_last_collection_success_seconds",
       {"gauge", "Unix time of the last successful collection."}},
      {"hardcharger_duckdb_memory_limit_bytes", {"gauge", "DuckDB memory_limit in bytes."}},
      {"hardcharger_duckdb_memory_usage_bytes",
       {"gauge", "Bytes charged to DuckDB's buffer pool, including pending reservations."}},
      {"hardcharger_duckdb_threads", {"gauge", "DuckDB threads setting."}},
      {"hardcharger_duckdb_temp_storage_bytes",
       {"gauge", "Temporary storage DuckDB holds for evicted buffers, from duckdb_memory()."}},
      {"hardcharger_duckdb_spill_files", {"gauge", "DuckDB's temporary (spill) files now."}},
      {"hardcharger_duckdb_spill_bytes", {"gauge", "Size of DuckDB's temporary (spill) files now."}},
      {"hardcharger_database_file_bytes", {"gauge", "Size of the main database file (absent in memory)."}},
      {"hardcharger_wal_bytes", {"gauge", "Size of the main database's write-ahead log (0: none)."}},
      {"hardcharger_health_check_duration_seconds", {"gauge", "How long the last health check took."}},
      {"hardcharger_tls_certificate_expiry_seconds",
       {"gauge", "Unix time the serving TLS certificate expires (absent without TLS)."}},
      {"hardcharger_host_memory_bytes", {"gauge", "Physical memory of the host."}},
      {"hardcharger_host_cpus", {"gauge", "Logical CPUs of the host."}},
      {"hardcharger_cgroup_memory_limit_bytes", {"gauge", "The container's memory limit (absent: none)."}},
      {"hardcharger_cgroup_cpu_quota_cores", {"gauge", "The container's CPU quota in cores (absent: none)."}},
      {"hardcharger_metrics_collection_duration_seconds", {"gauge", "How long the last collection took."}},
      {"process_resident_memory_bytes", {"gauge", "Resident memory of the server process."}},
      {"process_start_time_seconds", {"gauge", "Unix time the server process started."}},
      {"process_open_fds", {"gauge", "Open file descriptors of the server process."}},
      {"process_threads", {"gauge", "Operating-system threads of the server process."}},
      {"hardcharger_last_exit_unclean",
       {"gauge", "1 if the last run on this database did not stop cleanly (NaN: unknown)."}},
      {"hardcharger_unclean_exits_total", {"counter", "Runs on this database that did not stop cleanly."}},
      {"hardcharger_instrumentation_queue_depth", {"gauge", "Instrumentation records waiting to be written."}},
      {"hardcharger_instrumentation_dropped_total",
       {"counter", "Instrumentation records never written: the queue was full, or left at the shutdown deadline."}},
      {"hardcharger_instrumentation_failed_total", {"counter", "Instrumentation records whose write failed."}},
  };
  auto it = kFamilies.find(name);
  return it == kFamilies.end() ? FamilyInfo{"gauge", ""} : it->second;
}

void Metrics::Histogram::Observe(double value) {
  if (counts.empty()) counts.assign(bounds.size() + 1, 0);
  std::size_t i = 0;
  while (i < bounds.size() && value > bounds[i]) i++;
  counts[i]++;
  sum += value;
  count++;
}

Metrics::Metrics() { queue_wait_.bounds = DurationBounds(); }

void Metrics::RecordStatement(StatementKind kind, std::string_view status, std::string_view error_class,
                              double seconds) {
  if (!enabled_) return;
  MutexLock lock(mutex_);
  counters_[{"hardcharger_statements_total", {{"status", std::string(status)}}}] += 1;
  if (status == "error") {
    counters_[{"hardcharger_statement_errors_total", {{"class", std::string(error_class)}}}] += 1;
  }
  auto& histogram = durations_[{{"kind", std::string(StatementKindName(kind))}}];
  if (histogram.bounds.empty()) histogram.bounds = DurationBounds();
  histogram.Observe(seconds);
}

void Metrics::CountSessionOpened() {
  if (!enabled_) return;
  MutexLock lock(mutex_);
  counters_[{"hardcharger_sessions_opened_total", {}}] += 1;
}

void Metrics::CountSessionReaped() {
  if (!enabled_) return;
  MutexLock lock(mutex_);
  counters_[{"hardcharger_sessions_reaped_total", {}}] += 1;
}

void Metrics::CountQueueRejected() {
  if (!enabled_) return;
  MutexLock lock(mutex_);
  counters_[{"hardcharger_queue_rejected_total", {}}] += 1;
}

void Metrics::CountQueueBypass() {
  if (!enabled_) return;
  MutexLock lock(mutex_);
  counters_[{"hardcharger_queue_admin_bypass_total", {}}] += 1;
}

void Metrics::ObserveQueueWait(double seconds) {
  if (!enabled_) return;
  MutexLock lock(mutex_);
  queue_wait_.Observe(seconds);
}

void Metrics::AddCollector(std::function<void(std::vector<Sample>&)> collector) {
  MutexLock lock(mutex_);
  collectors_.push_back(std::move(collector));
}

std::vector<Sample> Metrics::Snapshot() const {
  std::vector<Sample> samples;
  std::vector<std::function<void(std::vector<Sample>&)>> collectors;
  {
    MutexLock lock(mutex_);
    // Families that start at zero, so a scrape shows them before the first event.
    for (const char* status : {"ok", "error", "cancelled"}) {
      auto key = std::make_pair(std::string("hardcharger_statements_total"), Labels{{"status", status}});
      samples.push_back({key.first, key.second, counters_.contains(key) ? counters_.at(key) : 0});
    }
    for (const auto& [key, value] : counters_) {
      if (key.first == "hardcharger_statements_total") continue;
      samples.push_back({key.first, key.second, value});
    }
    for (const char* name : {"hardcharger_sessions_opened_total", "hardcharger_sessions_reaped_total",
                             "hardcharger_queue_rejected_total", "hardcharger_queue_admin_bypass_total"}) {
      if (!counters_.contains({name, {}})) samples.push_back({name, {}, 0});
    }
    auto histogram = [&](const std::string& name, const Labels& labels, const Histogram& h) {
      uint64_t cumulative = 0;
      for (std::size_t i = 0; i <= h.bounds.size(); i++) {
        cumulative += h.counts.empty() ? 0 : h.counts[i];
        Labels with = labels;
        with["le"] = i < h.bounds.size() ? FormatValue(h.bounds[i]) : "+Inf";
        samples.push_back({name + "_bucket", with, static_cast<double>(cumulative)});
      }
      samples.push_back({name + "_sum", labels, h.sum});
      samples.push_back({name + "_count", labels, static_cast<double>(h.count)});
    };
    for (const auto& [labels, h] : durations_) histogram("hardcharger_statement_duration_seconds", labels, h);
    histogram("hardcharger_queue_wait_seconds", {}, queue_wait_);
    collectors = collectors_;
  }
  for (const auto& collect : collectors) collect(samples);
  return samples;
}

std::string Metrics::Render() const {
  const auto samples = Snapshot();
  std::string out;
  std::set<std::string> described;
  // Group samples by family, keeping the first appearance order.
  std::vector<std::string> order;
  std::map<std::string, std::vector<const Sample*>> by_family;
  for (const auto& sample : samples) {
    const std::string family = FamilyOf(sample.name);
    if (!by_family.contains(family)) order.push_back(family);
    by_family[family].push_back(&sample);
  }
  for (const auto& family : order) {
    const FamilyInfo info = Family(family);
    if (!info.help.empty()) out += "# HELP " + family + " " + Escape(info.help, false) + "\n";
    out += "# TYPE " + family + " " + std::string(info.type) + "\n";
    for (const Sample* sample : by_family[family]) {
      out += sample->name;
      if (!sample->labels.empty()) {
        out += "{";
        bool first = true;
        for (const auto& [key, value] : sample->labels) {
          out += (first ? "" : ",") + key + "=\"" + Escape(value, true) + "\"";
          first = false;
        }
        out += "}";
      }
      out += " " + FormatValue(sample->value) + "\n";
    }
  }
  return out;
}

}  // namespace hardcharger

#include <boost/asio.hpp>
#include <boost/beast.hpp>

#include <chrono>
#include <thread>

#include "platform.hpp"

namespace hardcharger {

namespace {
namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;
}  // namespace

class MetricsEndpoint::Impl {
 public:
  Impl(const Metrics& metrics, const std::string& address, uint16_t port)
      : metrics_(metrics), acceptor_(io_, tcp::endpoint(asio::ip::make_address(address), port), kListenerReusesAddress) {}

  uint16_t port() const { return acceptor_.local_endpoint().port(); }

  void Start() {
    Accept();
    thread_ = std::thread([this] { io_.run(); });
  }

  void Stop() {
    io_.stop();
    if (thread_.joinable()) thread_.join();
  }

 private:
  void Accept() {
    acceptor_.async_accept([this](boost::system::error_code ec, tcp::socket socket) {
      if (ec) return;
      // The one io_context thread owns this count. Bound the sockets and
      // response buffers held by clients that aren't ready to read or write.
      if (active_ < kMaxClients) {
        ++active_;
        asio::co_spawn(io_, Serve(std::move(socket)), [this](std::exception_ptr) { --active_; });
      }
      Accept();
    });
  }

  // One request per connection. Never wait synchronously on a scraper:
  // another client and Stop() both need the same event loop to make progress.
  asio::awaitable<void> Serve(tcp::socket socket) {
    beast::tcp_stream stream(std::move(socket));
    stream.expires_after(std::chrono::seconds(10));
    beast::flat_buffer buffer;
    http::request_parser<http::empty_body> parser;
    co_await http::async_read_header(stream, buffer, parser, asio::use_awaitable);
    const auto& request = parser.get();
    http::response<http::string_body> response;
    response.version(request.version());
    response.keep_alive(false);
    const std::string_view target(request.target().data(), request.target().size());
    if (request.method() == http::verb::get && (target == "/metrics" || target.starts_with("/metrics?"))) {
      response.result(http::status::ok);
      response.set(http::field::content_type, "text/plain; version=0.0.4; charset=utf-8");
      response.body() = metrics_.Render();
    } else {
      response.result(http::status::not_found);
      response.set(http::field::content_type, "text/plain; charset=utf-8");
      response.body() = "not found: this port serves /metrics\n";
    }
    response.prepare_payload();
    co_await http::async_write(stream, response, asio::use_awaitable);
    boost::system::error_code ec;
    stream.socket().shutdown(tcp::socket::shutdown_send, ec);
  }

  static constexpr std::size_t kMaxClients = 32;
  std::size_t active_ = 0;
  const Metrics& metrics_;
  asio::io_context io_;
  tcp::acceptor acceptor_;
  std::thread thread_;
};

MetricsEndpoint::MetricsEndpoint(const Metrics& metrics, std::string address, uint16_t port)
    : impl_(std::make_unique<Impl>(metrics, address, port)), port_(impl_->port()) {}

MetricsEndpoint::~MetricsEndpoint() { Stop(); }

void MetricsEndpoint::Start() { impl_->Start(); }

void MetricsEndpoint::Stop() {
  if (impl_) impl_->Stop();
}

}  // namespace hardcharger
