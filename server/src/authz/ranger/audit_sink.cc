#include "authz/ranger/audit_sink.hpp"

#include <boost/json.hpp>
#include <ctime>
#include <fstream>
#include <random>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "logging.hpp"
#include "platform.hpp"

namespace hardcharger::authz::ranger {

namespace json = boost::json;

namespace {

constexpr int64_t kOutageLogEveryMs = 30 * 1000;

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string TrimSlash(std::string url) {
  while (!url.empty() && url.back() == '/') url.pop_back();
  return url;
}

// 2026-12-07T09:30:00.123Z, as Ranger's audit schema stores evtTime.
std::string IsoTime(int64_t ms) {
  const std::time_t seconds = static_cast<std::time_t>(ms / 1000);
  const std::tm utc = UtcTime(seconds);
  // Room for every int the fields could hold (GCC's -Wformat-truncation counts that, not real dates).
  char text[80];
  std::snprintf(text, sizeof(text), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", utc.tm_year + 1900, utc.tm_mon + 1,
                utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec, static_cast<int>(ms % 1000));
  return text;
}

// The URL without any user:password@ it holds, for the log.
std::string LoggableUrl(const std::string& url) {
  const auto scheme = url.find("://");
  const size_t start = scheme == std::string::npos ? 0 : scheme + 3;
  const auto at = url.find('@', start);
  const auto slash = url.find('/', start);
  if (at == std::string::npos || (slash != std::string::npos && at > slash)) return url;
  return url.substr(0, start) + "***@" + url.substr(at + 1);
}

std::string RandomPrefix() {
  std::random_device device;
  std::mt19937_64 generator((static_cast<uint64_t>(device()) << 32) ^ device());
  char text[17];
  std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(generator()));
  return text;
}

// A status the destination may answer differently later (an outage, credentials or a collection
// not there yet): the batch is kept. Any other 4xx refuses the documents themselves.
bool Retryable(int status) {
  return status == 0 || status >= 500 || status == 401 || status == 403 || status == 404 || status == 408 ||
         status == 409 || status == 429;
}

}  // namespace

std::unique_ptr<RangerAuditSink> RangerAuditSink::Start(AuditSinkOptions options, Poster poster) {
  if (options.url.empty()) throw std::invalid_argument("the Ranger audit URL is empty");
  if (options.batch_size == 0) throw std::invalid_argument("the Ranger audit batch size must be positive");
  if (options.queue_capacity == 0) throw std::invalid_argument("the Ranger audit queue capacity must be positive");
  if (options.timeout.count() <= 0) throw std::invalid_argument("the Ranger audit timeout must be positive");
  if (options.flush_interval.count() < 0)
    throw std::invalid_argument("the Ranger audit flush interval cannot be negative");
  if (!options.username.empty() && options.username.find(':') != std::string::npos) {
    throw std::invalid_argument("the Ranger audit user name cannot hold ':'");
  }
  if (!poster) {
    poster = [](const std::string& url, const std::string& body, const std::string& type, const HttpRequestOptions& o) {
      return HttpPost(url, body, type, o);
    };
  }
  std::unique_ptr<RangerAuditSink> sink(new RangerAuditSink(std::move(options), std::move(poster)));
  if (sink->options_.flush_interval.count() > 0) {
    sink->sender_ = std::thread([raw = sink.get()] { raw->SendLoop(); });
  }
  return sink;
}

RangerAuditSink::RangerAuditSink(AuditSinkOptions options, Poster poster)
    : options_(std::move(options)), poster_(std::move(poster)), id_prefix_(RandomPrefix()) {
  request_options_.tls = options_.tls;
  request_options_.timeout = options_.timeout;
  if (!options_.username.empty()) {
    request_options_.headers.emplace_back("Authorization", BasicAuthorization(options_.username, options_.password));
  }
  const std::string base = TrimSlash(options_.url);
  post_url_ = options_.destination == AuditDestination::kSolr ? base + "/update?commitWithin=5000" : base + "/_bulk";
  if (!options_.spool_dir.empty()) {
    std::error_code ignored;
    const auto size = std::filesystem::file_size(SpoolFile(options_.spool_dir, options_.service_name), ignored);
    if (!ignored) spool_bytes_ = size;
  }
}

RangerAuditSink::~RangerAuditSink() { Stop(); }

std::filesystem::path RangerAuditSink::SpoolFile(const std::filesystem::path& dir, const std::string& service) {
  std::string safe;
  for (char c : service) {
    const bool keep =
        (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    safe += keep ? c : '_';
  }
  return dir / ("ranger-audit-" + safe + ".jsonl");
}

std::string RangerAuditSink::Document(const AuditEvent& event, const AuditSinkOptions& options, const std::string& id,
                                      uint64_t seq_num) {
  std::string resource;
  std::string resource_type;
  for (const auto& [name, value] : event.resource.parts) {
    resource += (resource.empty() ? "" : "/") + value;
    resource_type = "@" + name;
  }
  json::object doc{{"id", id},
                   {"access", event.access_type},
                   {"action", event.action},
                   {"enforcer", "ranger-acl"},
                   {"agent", "hardcharger"},
                   {"agentHost", options.agent_host},
                   {"repo", options.service_name},
                   {"reqUser", event.user},
                   {"resource", resource},
                   {"resType", resource_type},
                   {"result", event.allowed ? 1 : 0},
                   {"policy", event.policy_id},
                   {"evtTime", IsoTime(event.event_time_ms)},
                   {"logType", "RangerAudit"},
                   {"seq_num", seq_num},
                   {"event_count", 1},
                   {"event_dur_ms", 0}};
  if (event.policy_id >= 0) doc["policyVersion"] = event.policy_version;
  if (event.repo_type >= 0) doc["repoType"] = event.repo_type;
  if (!event.session_id.empty()) doc["sess"] = event.session_id;
  if (!event.client_ip.empty()) doc["cliIP"] = event.client_ip;
  if (!event.request_data.empty()) doc["reqData"] = event.request_data;
  if (!event.reason.empty()) doc["reason"] = event.reason;
  if (!options.cluster_name.empty()) doc["cluster"] = options.cluster_name;
  return json::serialize(doc);
}

void RangerAuditSink::Submit(AuditEvent event) {
  {
    MutexLock lock(queue_mutex_);
    if (stopped_ || queue_.size() >= options_.queue_capacity) {
      dropped_++;
      return;
    }
    queue_.push_back(std::move(event));
    if (queue_.size() < options_.batch_size) return;
  }
  queue_cv_.notify_one();
}

void RangerAuditSink::SendLoop() {
  UniqueMutexLock lock(queue_mutex_);
  while (!stopping_) {
    queue_cv_.wait_for(lock.native(), options_.flush_interval, [this]() HC_REQUIRES(queue_mutex_) {
      return stopping_ || queue_.size() >= options_.batch_size;
    });
    if (stopping_) break;
    lock.Unlock();
    Flush();
    lock.Lock();
  }
}

bool RangerAuditSink::Flush() {
  MutexLock send(send_mutex_);
  std::string error;
  // The spool first: what was not taken before goes before what came since.
  bool taken = SendSpool(error);
  while (true) {
    std::vector<AuditEvent> events;
    {
      MutexLock lock(queue_mutex_);
      while (!queue_.empty() && events.size() < options_.batch_size) {
        events.push_back(std::move(queue_.front()));
        queue_.pop_front();
      }
    }
    if (events.empty()) break;
    std::vector<std::string> documents;
    documents.reserve(events.size());
    for (const auto& event : events) {
      documents.push_back(Document(event, options_, id_prefix_ + "-" + std::to_string(seq_num_), seq_num_));
      seq_num_++;
    }
    // While the spool is not empty, or the destination did not take the last batch: straight to
    // the spool (in order), without waiting on another timeout per batch.
    if (!taken) {
      Spool(documents);
      continue;
    }
    std::string post_error;
    taken = Post(documents, post_error);
    if (!taken) {
      error = post_error;
      Spool(documents);
    }
  }
  NoteAnswer(taken, error);
  return taken;
}

bool RangerAuditSink::Post(const std::vector<std::string>& documents, std::string& error) {
  std::string body;
  std::string content_type;
  if (options_.destination == AuditDestination::kSolr) {
    body = "[";
    for (size_t i = 0; i < documents.size(); i++) body += (i ? "," : "") + documents[i];
    body += "]";
    content_type = "application/json";
  } else {
    for (const auto& document : documents) {
      const auto id = json::parse(document).as_object().at("id").as_string();
      body += json::serialize(json::object{{"index", json::object{{"_id", id}}}}) + "\n" + document + "\n";
    }
    content_type = "application/x-ndjson";
  }
  HttpResponse response;
  try {
    response = poster_(post_url_, body, content_type, request_options_);
  } catch (const std::exception& e) {
    post_failures_++;
    error = e.what();
    return false;
  }
  if (response.status < 200 || response.status >= 300) {
    post_failures_++;
    error = "HTTP " + std::to_string(response.status);
    if (Retryable(response.status)) return false;
    // The destination refuses these documents: sending them again would be refused again.
    dropped_ += documents.size();
    Log(LogLevel::kWarning, "the Ranger audit store refused a batch of audit events; they are dropped",
        {{"ranger_service", options_.service_name},
         {"status", std::to_string(response.status)},
         {"events", std::to_string(documents.size())}});
    return true;
  }
  if (options_.destination == AuditDestination::kElasticsearch) {
    // _bulk answers 200 with a status per document.
    uint64_t refused = 0;
    bool retry = false;
    try {
      const auto answer = json::parse(response.body).as_object();
      if (const auto* errors = answer.if_contains("errors"); errors && errors->is_bool() && errors->as_bool()) {
        for (const auto& item : answer.at("items").as_array()) {
          const auto& result = item.as_object().begin()->value().as_object();
          const int status = static_cast<int>(result.at("status").to_number<int64_t>());
          if (status >= 200 && status < 300) continue;
          if (Retryable(status))
            retry = true;
          else
            refused++;
        }
      }
    } catch (const std::exception& e) {
      post_failures_++;
      error = std::string("unreadable _bulk answer: ") + e.what();
      return false;
    }
    if (retry) {
      // Sent again whole: the ids make the ones already stored a no-op.
      post_failures_++;
      error = "some documents were not stored (retryable)";
      return false;
    }
    if (refused > 0) {
      dropped_ += refused;
      Log(LogLevel::kWarning, "the Ranger audit store refused audit events; they are dropped",
          {{"ranger_service", options_.service_name}, {"events", std::to_string(refused)}});
    }
    sent_ += documents.size() - refused;
    return true;
  }
  sent_ += documents.size();
  return true;
}

void RangerAuditSink::Spool(const std::vector<std::string>& documents) {
  if (options_.spool_dir.empty()) {
    dropped_ += documents.size();
    return;
  }
  const auto file = SpoolFile(options_.spool_dir, options_.service_name);
  try {
    std::filesystem::create_directories(options_.spool_dir);
    const bool fresh = !std::filesystem::exists(file);
    if (fresh) {
      // Owner-only before anything goes in: events name users and quote statements.
      std::ofstream(file, std::ios::binary).close();
      std::filesystem::permissions(file, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                   std::filesystem::perm_options::replace);
    }
    std::ofstream out(file, std::ios::binary | std::ios::app);
    uint64_t written = 0;
    for (const auto& document : documents) {
      if (spool_bytes_ + document.size() + 1 > options_.spool_max_bytes) {
        dropped_++;
        continue;
      }
      out << document << '\n';
      spool_bytes_ += document.size() + 1;
      written++;
    }
    out.close();
    if (!out) throw std::runtime_error("cannot write " + file.string());
    spooled_ += written;
  } catch (const std::exception& e) {
    dropped_ += documents.size();
    Log(LogLevel::kWarning, "cannot spool Ranger audit events; they are dropped",
        {{"file", file.string()}, {"error", e.what()}});
  }
}

bool RangerAuditSink::SendSpool(std::string& error) {
  if (options_.spool_dir.empty() || spool_bytes_ == 0) return true;
  const auto file = SpoolFile(options_.spool_dir, options_.service_name);
  std::vector<std::string> lines;
  {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
      spool_bytes_ = 0;
      return true;
    }
    for (std::string line; std::getline(in, line);) {
      if (!line.empty()) lines.push_back(std::move(line));
    }
  }
  size_t next = 0;
  while (next < lines.size()) {
    const size_t end = std::min(lines.size(), next + options_.batch_size);
    std::vector<std::string> batch(lines.begin() + static_cast<std::ptrdiff_t>(next),
                                   lines.begin() + static_cast<std::ptrdiff_t>(end));
    if (!Post(batch, error)) break;
    next = end;
  }
  std::error_code ignored;
  if (next == lines.size()) {
    std::filesystem::remove(file, ignored);
    spool_bytes_ = 0;
    return true;
  }
  if (next == 0) return false;
  // Keep what was not sent, in one step.
  const auto temporary = file.string() + ".tmp-" + std::to_string(ProcessId());
  try {
    std::ofstream(temporary, std::ios::binary | std::ios::trunc).close();
    std::filesystem::permissions(temporary, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::replace);
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    uint64_t bytes = 0;
    for (size_t i = next; i < lines.size(); i++) {
      out << lines[i] << '\n';
      bytes += lines[i].size() + 1;
    }
    out.close();
    if (!out) throw std::runtime_error("cannot write " + temporary);
    std::filesystem::rename(temporary, file);
    spool_bytes_ = bytes;
  } catch (const std::exception& e) {
    // The whole spool stays: what was sent is sent again later, and stored once (ids).
    std::filesystem::remove(temporary, ignored);
  }
  return false;
}

void RangerAuditSink::NoteAnswer(bool answered, const std::string& error) {
  const int64_t now = NowMs();
  if (answered) {
    if (!up_) {
      Log(LogLevel::kInfo, "the Ranger audit store takes audit events again",
          {{"ranger_service", options_.service_name}});
    }
    up_ = true;
    return;
  }
  if (up_ || now - outage_logged_ms_ >= kOutageLogEveryMs) {
    Log(LogLevel::kWarning,
        options_.spool_dir.empty() ? "the Ranger audit store does not take audit events; they are dropped"
                                   : "the Ranger audit store does not take audit events; they are spooled",
        {{"ranger_service", options_.service_name},
         {"url", LoggableUrl(options_.url)},
         {"error", error},
         {"dropped", std::to_string(dropped_.load())}});
    outage_logged_ms_ = now;
  }
  up_ = false;
}

void RangerAuditSink::Stop() {
  std::lock_guard<std::mutex> stop(stop_mutex_);
  {
    MutexLock lock(queue_mutex_);
    if (stopped_) return;
    stopping_ = true;
  }
  queue_cv_.notify_all();
  if (sender_.joinable() && sender_.get_id() != std::this_thread::get_id()) sender_.join();
  Flush();
  MutexLock lock(queue_mutex_);
  stopped_ = true;
  dropped_ += queue_.size();  // submitted while the last flush ran
  queue_.clear();
}

AuditStats RangerAuditSink::stats() const {
  AuditStats stats;
  stats.sent = sent_.load();
  stats.dropped = dropped_.load();
  stats.spooled = spooled_.load();
  stats.post_failures = post_failures_.load();
  stats.spool_bytes = spool_bytes_.load();
  MutexLock lock(queue_mutex_);
  stats.queued = queue_.size();
  return stats;
}

}  // namespace hardcharger::authz::ranger
