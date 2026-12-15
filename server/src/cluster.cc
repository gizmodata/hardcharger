#include "cluster.hpp"
#include "http_client.hpp"

#include <arrow/api.h>
#include <arrow/util/byte_size.h>
#include <duckdb_v2.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <system_error>
#include <thread>
#include <tuple>

#include "authz/store.hpp"
#include "cluster_objects.hpp"
#include "chargewire/client.hpp"
#include "duckdb_sql.hpp"
#include "duckdb_v2.hpp"
#include "logging.hpp"
#include "redact.hpp"
#include "runtime.hpp"
#include "sessions.hpp"
#include "sql_text.hpp"
#include "tokens.hpp"
#include "platform.hpp"

namespace hardcharger {

using chargewire::Error;
using chargewire::ErrorCode;

namespace {

constexpr std::string_view kScheme = "hardcharger://";
// The store catalog's name inside the private instance, and the schema the table lives in.
constexpr const char* kStore = "cluster_store";
constexpr const char* kSchema = "hardcharger_cluster";
// Keep briefly for diagnosis, then retire stale process instances (checked every 5 heartbeats). A
// returning node upserts its membership again and retires its own earlier instances at once;
// configured peers remain in the peer list.
constexpr const char* kForgetAfter = "5 minutes";

std::string Lower(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
  return text;
}

// A peer's URL as a client connects to it: scheme://host[:port][/...].
struct PeerAddress {
  bool tls = false;
  std::string host;
  uint16_t port = 0;
};

std::optional<PeerAddress> ParsePeerUrl(const std::string& url) {
  PeerAddress address;
  std::string rest;
  if (url.starts_with("https://")) {
    address.tls = true;
    rest = url.substr(8);
  } else if (url.starts_with("http://")) {
    rest = url.substr(7);
  } else {
    return std::nullopt;
  }
  if (const auto slash = rest.find('/'); slash != std::string::npos) rest.resize(slash);
  std::string port_text;
  if (rest.starts_with('[')) {  // [v6]:port
    const auto close = rest.find(']');
    if (close == std::string::npos) return std::nullopt;
    address.host = rest.substr(1, close - 1);
    if (close + 1 < rest.size()) {
      if (rest[close + 1] != ':') return std::nullopt;
      port_text = rest.substr(close + 2);
    }
  } else if (const auto colon = rest.rfind(':'); colon != std::string::npos) {
    address.host = rest.substr(0, colon);
    port_text = rest.substr(colon + 1);
  } else {
    address.host = rest;
  }
  if (address.host.empty()) return std::nullopt;
  if (port_text.empty()) {
    address.port = address.tls ? 443 : 80;
  } else {
    int port = 0;
    const auto [end, ec] = std::from_chars(port_text.data(), port_text.data() + port_text.size(), port);
    if (ec != std::errc() || end != port_text.data() + port_text.size() || port < 1 || port > 65535) {
      return std::nullopt;
    }
    address.port = static_cast<uint16_t>(port);
  }
  return address;
}

// ---- Reading Arrow rows by column name, tolerant of types ----

class Row {
 public:
  Row(const arrow::RecordBatch& batch, int64_t index) : batch_(batch), index_(index) {}

  std::string Text(const char* column) const {
    const auto scalar = Scalar(column);
    if (!scalar || !scalar->is_valid) return {};
    if (scalar->type->id() == arrow::Type::STRING || scalar->type->id() == arrow::Type::LARGE_STRING) {
      return std::string(std::static_pointer_cast<arrow::BaseBinaryScalar>(scalar)->view());
    }
    return scalar->ToString();
  }
  std::optional<int64_t> Int(const char* column) const {
    const auto scalar = Scalar(column);
    if (!scalar || !scalar->is_valid) return std::nullopt;
    if (arrow::is_integer(scalar->type->id())) {
      return std::static_pointer_cast<arrow::Int64Scalar>(
                 scalar->CastTo(arrow::int64()).ValueOr(std::make_shared<arrow::Int64Scalar>()))
          ->value;
    }
    int64_t value = 0;
    const std::string text = scalar->ToString();
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc()) return std::nullopt;
    return value;
  }
  std::optional<double> Double(const char* column) const {
    const auto scalar = Scalar(column);
    if (!scalar || !scalar->is_valid) return std::nullopt;
    if (scalar->type->id() == arrow::Type::DOUBLE) return std::static_pointer_cast<arrow::DoubleScalar>(scalar)->value;
    if (scalar->type->id() == arrow::Type::FLOAT) return std::static_pointer_cast<arrow::FloatScalar>(scalar)->value;
    if (arrow::is_integer(scalar->type->id())) return static_cast<double>(Int(column).value_or(0));
    try {
      return std::stod(scalar->ToString());
    } catch (const std::exception&) {
      return std::nullopt;
    }
  }
  std::optional<bool> Bool(const char* column) const {
    const auto scalar = Scalar(column);
    if (!scalar || !scalar->is_valid) return std::nullopt;
    if (scalar->type->id() == arrow::Type::BOOL) return std::static_pointer_cast<arrow::BooleanScalar>(scalar)->value;
    return Lower(scalar->ToString()) == "true";
  }
  std::optional<std::chrono::system_clock::time_point> Time(const char* column) const {
    const auto scalar = Scalar(column);
    if (!scalar || !scalar->is_valid || scalar->type->id() != arrow::Type::TIMESTAMP) return std::nullopt;
    const auto& type = static_cast<const arrow::TimestampType&>(*scalar->type);
    const int64_t value = std::static_pointer_cast<arrow::TimestampScalar>(scalar)->value;
    using namespace std::chrono;
    switch (type.unit()) {
      case arrow::TimeUnit::SECOND: return system_clock::time_point(duration_cast<system_clock::duration>(seconds(value)));
      case arrow::TimeUnit::MILLI: return system_clock::time_point(duration_cast<system_clock::duration>(milliseconds(value)));
      case arrow::TimeUnit::MICRO: return system_clock::time_point(duration_cast<system_clock::duration>(microseconds(value)));
      case arrow::TimeUnit::NANO: return system_clock::time_point(duration_cast<system_clock::duration>(nanoseconds(value)));
    }
    return std::nullopt;
  }

 private:
  std::shared_ptr<arrow::Scalar> Scalar(const char* column) const {
    const int field = batch_.schema()->GetFieldIndex(column);
    if (field < 0) return nullptr;
    auto scalar = batch_.column(field)->GetScalar(index_);
    return scalar.ok() ? *scalar : nullptr;
  }

  const arrow::RecordBatch& batch_;
  int64_t index_;
};

ClusterMember MemberFromRow(const Row& row) {
  ClusterMember member;
  member.cluster_id = row.Text("cluster_id");
  member.instance_id = row.Text("instance_id");
  member.node_name = row.Text("node_name");
  member.url = row.Text("url");
  member.client_url = row.Text("client_url");
  member.role = row.Text("role");
  member.state = row.Text("state");
  member.hardcharger_version = row.Text("hardcharger_version");
  member.duckdb_version = row.Text("duckdb_version");
  member.hostname = row.Text("hostname");
  member.started_at = row.Time("started_at");
  member.heartbeat_at = row.Time("heartbeat_at");
  member.heartbeat_age_seconds = row.Double("heartbeat_age_seconds");
  if (auto v = row.Int("threads")) member.threads = static_cast<int32_t>(*v);
  member.memory_limit_bytes = row.Int("memory_limit_bytes");
  if (auto v = row.Int("fragment_slots")) member.fragment_slots = static_cast<int32_t>(*v);
  if (auto v = row.Int("running_fragments")) member.running_fragments = static_cast<int32_t>(*v);
  return member;
}

std::string TimestampLiteral(std::chrono::system_clock::time_point time) { return SqlTimestamp(time); }

std::string IntOrNull(std::optional<int64_t> value) { return value ? std::to_string(*value) : "NULL"; }

}  // namespace

// ---- The member endpoint ----

namespace {
int64_t Micros(std::chrono::system_clock::time_point time) {
  return std::chrono::duration_cast<std::chrono::microseconds>(time.time_since_epoch()).count();
}
}  // namespace

std::string MemberJson(const ClusterMember& member) {
  boost::json::object out{{"cluster_id", member.cluster_id}, {"instance_id", member.instance_id},
                          {"node_name", member.node_name}, {"url", member.url}, {"client_url", member.client_url},
                          {"role", member.role}, {"state", member.state},
                          {"hardcharger_version", member.hardcharger_version}, {"duckdb_version", member.duckdb_version},
                          {"hostname", member.hostname}};
  if (member.started_at) out["started_at_us"] = Micros(*member.started_at);
  if (member.heartbeat_at) out["heartbeat_at_us"] = Micros(*member.heartbeat_at);
  if (member.threads) out["threads"] = *member.threads;
  if (member.memory_limit_bytes) out["memory_limit_bytes"] = *member.memory_limit_bytes;
  if (member.fragment_slots) out["fragment_slots"] = *member.fragment_slots;
  if (member.running_fragments) out["running_fragments"] = *member.running_fragments;
  return boost::json::serialize(out);
}

ClusterMember MemberFromJson(const boost::json::value& json) {
  const auto* object = json.if_object();
  if (!object) throw std::runtime_error("the member endpoint answered something other than a JSON object");
  auto text = [&](const char* key) -> std::string {
    const auto* value = object->if_contains(key);
    if (!value) return {};
    if (!value->is_string()) throw std::runtime_error(std::string("the member endpoint's ") + key + " is not a string");
    return std::string(value->as_string());
  };
  auto number = [&](const char* key) -> std::optional<int64_t> {
    const auto* value = object->if_contains(key);
    if (!value || value->is_null()) return std::nullopt;
    if (!value->is_int64()) throw std::runtime_error(std::string("the member endpoint's ") + key + " is not an integer");
    return value->as_int64();
  };
  ClusterMember member;
  member.cluster_id = text("cluster_id");
  member.instance_id = text("instance_id");
  member.node_name = text("node_name");
  member.url = text("url");
  member.client_url = text("client_url");
  member.role = text("role");
  member.state = text("state");
  member.hardcharger_version = text("hardcharger_version");
  member.duckdb_version = text("duckdb_version");
  member.hostname = text("hostname");
  if (auto v = number("started_at_us")) member.started_at = std::chrono::system_clock::time_point(std::chrono::microseconds(*v));
  if (auto v = number("heartbeat_at_us")) member.heartbeat_at = std::chrono::system_clock::time_point(std::chrono::microseconds(*v));
  member.heartbeat_age_seconds = 0;  // its own row, as it answers now
  if (auto v = number("threads")) member.threads = static_cast<int32_t>(*v);
  member.memory_limit_bytes = number("memory_limit_bytes");
  if (auto v = number("fragment_slots")) member.fragment_slots = static_cast<int32_t>(*v);
  if (auto v = number("running_fragments")) member.running_fragments = static_cast<int32_t>(*v);
  if (member.cluster_id.empty() || member.node_name.empty() || member.instance_id.empty()) {
    throw std::runtime_error("the member endpoint's answer names no cluster, node or instance");
  }
  return member;
}

std::string ClusterRegistry::SelfMemberJson() const { return MemberJson(Self()); }

int ClusterPortEngineThreads() {
  return std::max(128, 16 * static_cast<int>(std::thread::hardware_concurrency()));
}

int ClusterRegistry::AdmissionRequest(const std::string& owner, std::string_view path, AdmissionBlock* blocked) {
  const std::string prefix = std::string(kAdmissionPath) + "/";
  if (!path.starts_with(prefix)) return 404;
  path.remove_prefix(prefix.size());
  const auto slash = path.find('/');
  if (slash == std::string_view::npos) return 400;
  const auto action = path.substr(0, slash);
  path.remove_prefix(slash + 1);
  const auto count = path.find('/');
  if (count != 36) return 400;
  const std::string id(path.substr(0, count));
  path.remove_prefix(count + 1);
  int slots = 0;
  const auto [end, error] = std::from_chars(path.data(), path.data() + path.size(), slots);
  if (error != std::errc{} || end != path.data() + path.size()) return 400;
  return UpdatePartBudget({owner, id}, action, slots, nullptr, blocked);
}

int ClusterRegistry::UpdatePartBudget(const ClusterPartBudget::Key& key, std::string_view action, int slots,
                                      GatherRecovery* recovery, AdmissionBlock* blocked) {
  if (action != "acquire") return part_budget_.Update(key, action, slots);
  int64_t bytes = options_.memory_limit_bytes.value_or(0);
  int32_t threads = options_.threads;
  if (options_.resources) {
    if (const auto live = options_.resources()) std::tie(threads, bytes) = *live;
  }
  return part_budget_.Update(key, action, slots, ClusterPartBudget::Clock::now(),
                             ClusterPartBudget::MemoryCapacity(bytes, threads), key.first == options_.node_name,
                             recovery, blocked);
}

namespace {

// Owns partial acquisitions too. Every accepted reservation is renewed until the
// attempt ends (including while waiting at a later node). Each node fences its
// own workers if the coordinator dies or can no longer reach it.
class PartReservations {
 public:
  using Request = std::function<int(const std::string&, std::string_view, int, GatherRecovery*, AdmissionBlock*)>;
  explicit PartReservations(Request request) : request_(std::move(request)) {}
  // Unlike the worker sessions' pins this one uses memory only. The local
  // DuckDB reducer and streaming result live in the coordinator's own session.
  std::shared_ptr<void> coordinator_pin;
  ~PartReservations() {
    {
      std::lock_guard lock(mutex_);
      finished_ = true;
    }
    changed_.notify_all();
    if (renewer_.joinable()) renewer_.join();
    for (const auto& node : contacted_) {
      try {
        request_(node, "release", 0, nullptr, nullptr);
      } catch (const std::exception&) {
        // This node's monotonic lease reclaims its idle slots.
      }
    }
  }

  void Acquire(const std::map<std::string, int>& parts, std::stop_token stop, GatherRecovery* recovery,
               AdmissionWait& wait) {
    // map order is the same on every coordinator. No work starts while holding
    // only a prefix, so a waiter can never need a node earlier than one it holds.
    for (const auto& [node, slots] : parts) {
      if (!slots) continue;
      contacted_.push_back(node);
      std::optional<AdmissionBlock> previous;
      auto last = AdmissionWait::Clock::now();
      auto check_wait = [&] {
        if (stop.stop_requested())
          throw Error(ErrorCode::kStatementCancelled, "distributed admission cancelled", "57014");
        if (!previous) return;
        const auto now = AdmissionWait::Clock::now();
        wait.elapsed += now - last;
        last = now;
        if (wait.limit.count() && wait.elapsed >= wait.limit) {
          const std::string ahead = previous->ahead > 0 ? ", " + std::to_string(previous->ahead) + " ahead" : "";
          throw Error(ErrorCode::kStatementTimeout,
                      "distributed admission timed out waiting on " + node + " (" + previous->resource + ahead +
                          ", requested " + std::to_string(slots) +
                          " slots, hardcharger.distribution_admission_timeout=" + std::to_string(wait.limit.count()) +
                          "s)",
                      "57014");
        }
      };
      for (;;) {
        check_wait();
        AdmissionBlock blocked;
        const int status = request_(node, "acquire", slots, recovery, &blocked);
        check_wait();
        if (status == -1) {
          // No stage has opened on this node. If acquire reached it but its
          // reply was lost, the lease already bounds the idle reservation.
          // Do not make a failed acquire spend a second peer timeout on release.
          contacted_.pop_back();
          if (!recovery || !recovery->CanReplacePeer())
            throw Error(ErrorCode::kExecutionError, "node " + node + " has not answered on its cluster port");
          recovery->unavailable.push_back(node);
          break;
        }
        if (status == 404) throw AdmissionUnsupported("node " + node + " does not support distributed admission");
        if (status == 200) {
          std::lock_guard lock(mutex_);
          held_.push_back(node);
          if (!renewer_.joinable()) renewer_ = std::thread([this, stop] { Renew(stop); });
          break;
        }
        if (status != 202) {
          throw Error(ErrorCode::kExecutionError, "node " + node + " refused distributed admission (HTTP " + std::to_string(status) + ")");
        }
        if (!previous) {
          last = AdmissionWait::Clock::now();
          Log(LogLevel::kInfo, "distributed statement waiting for worker capacity", {{"node", node}, {"slots", std::to_string(slots)}});
        }
        if (previous != blocked && wait.report) wait.report(node, slots, blocked);
        previous = std::move(blocked);
        std::unique_lock lock(mutex_);
        changed_.wait_for(lock, stop, std::chrono::milliseconds(50), [this] { return failed_; });
        if (failed_) throw Error(ErrorCode::kExecutionError, "a distributed admission lease expired while waiting");
      }
    }
    std::lock_guard lock(mutex_);
    if (failed_) throw Error(ErrorCode::kExecutionError, "a distributed admission lease expired while waiting");
  }

 private:
  void Renew(std::stop_token stop) {
    std::unique_lock lock(mutex_);
    for (;;) {
      changed_.wait_for(lock, stop, ClusterPartBudget::lease / 4, [this] { return finished_; });
      const bool cancelled = stop.stop_requested();
      if (finished_ && !cancelled) return;
      const auto nodes = held_;
      lock.unlock();
      bool lost = false;
      for (const auto& node : nodes) {
        try {
          // A single control request reaches every pinned session on this
          // node, even if the per-statement cancel missed its submission.
          if (request_(node, cancelled ? "cancel" : "renew", 0, nullptr, nullptr) != 200) lost = true;
        } catch (const std::exception&) {
          lost = true;
        }
      }
      if (cancelled) return;
      lock.lock();
      if (lost) {
        failed_ = true;
        changed_.notify_all();
      }
    }
  }

  Request request_;
  std::vector<std::string> contacted_, held_;
  std::mutex mutex_;
  std::condition_variable_any changed_;
  bool finished_ = false, failed_ = false;
  std::thread renewer_;
};

}  // namespace

HttpResponse ClusterRegistry::PeerControl(const std::string& node, const std::string& target, const std::string& path,
                                          uint64_t max_response_bytes) {
  const auto address = ParsePeerUrl(target);
  if (!address || address->tls != options_.tls) throw Error(ErrorCode::kExecutionError, "invalid control address for node " + node);
  const auto url = std::string(address->tls ? "https://" : "http://") + HostHeader(address->host, std::to_string(address->port), address->tls) +
                   path;
  bool certificate_refused = false;
  PeerHttpOptions http;
  http.timeout = options_.peer_timeout * 2;
  http.max_response_bytes = max_response_bytes;
  if (address->tls) {
    http.ca_file = options_.ca_cert;
    http.cert_file = options_.cert;
    http.key_file = options_.key;
    http.crl_file = options_.crl_file;
    http.names_only = options_.identity_is_cn;
    http.cluster_id = options_.cluster_id;
    http.node_name = node;
    http.mint_token = options_.mint_member_token;
    http.on_certificate_refused = [&, report = PeerTls(node, target).on_server_certificate_refused](const std::string& why) {
      certificate_refused = true;
      if (report) report(why);
    };
  } else {
    http.allow_plaintext = true;
    http.mint_token = [this](const std::string&) { return options_.mint_token(); };
  }
  try {
    return path == kMemberPath ? PeerHttpGet(url, http) : PeerHttpPost(url, http);
  } catch (const std::exception& e) {
    if (certificate_refused) throw Error(ErrorCode::kPermissionDenied, "cluster control refused node " + node + ": " + e.what());
    return {-1, e.what(), {}};
  }
}

std::optional<std::string> ClusterRegistry::ExchangeAddress(const std::string& node, const std::string& url) {
  auto reply = PeerControl(node, url, kExchangeAddressPath);
  if (reply.status != 200) return {};
  auto value = boost::json::parse(reply.body);
  return boost::json::value_to<std::string>(value.as_object().at("endpoint"));
}

std::string ClusterRegistry::StageSpec(const std::string& coordinator, const std::string& hash, uint64_t max_bytes) {
  for (const auto& member : Members()) {
    if (member.node_name != coordinator || !Alive(member)) continue;
    const auto reply = PeerControl(coordinator, member.url, std::string(kStageSpecPath) + hash, max_bytes);
    if (reply.status == 200) return reply.body;
    if (reply.status > 0) throw std::runtime_error("node " + coordinator + " refused the stage spec (HTTP " + std::to_string(reply.status) + ")");
    break;
  }
  throw std::runtime_error("node " + coordinator + " has not answered on its cluster port");
}

std::shared_ptr<void> ClusterRegistry::Admit(const std::string& attempt, const std::map<std::string, int>& parts,
                                             std::stop_token stop, GatherRecovery* recovery, AdmissionWait* wait) {
  std::map<std::string, std::string> urls;
  for (const auto& member : Members()) {
    if (parts.contains(member.node_name) && Alive(member)) urls[member.node_name] = member.url;
  }
  auto request = [this, attempt, urls = std::move(urls)](const std::string& node, std::string_view action, int slots,
                                                         GatherRecovery* recovery_state, AdmissionBlock* blocked) {
    if (node == options_.node_name) return UpdatePartBudget({node, attempt}, action, slots, recovery_state, blocked);
    auto target = urls.find(node);
    if (target == urls.end()) return -1;
    // A running worker's wait probe already established that this node has
    // stopped answering. Its lease will reclaim the grant and retain active
    // worker pins. Do not spend another peer timeout on cleanup before retry.
    if ((action == "release" || action == "cancel") &&
        SilentFor(Link(target->second, node), false) >= options_.node_timeout)
      return -1;
    const auto reply = PeerControl(node, target->second, std::string(kAdmissionPath) + "/" + std::string(action) +
                                   "/" + attempt + "/" + std::to_string(slots));
    // An older listener's fallback response cannot authorize opening sessions.
    if ((reply.status == 200 || reply.status == 202) && reply.body != R"({"admission":1})") return 409;
    if (blocked && reply.status == 202) {
      const std::string_view snapshot = reply.admission_wait;
      const auto split = snapshot.find(':');
      const auto resource = snapshot.substr(0, split);
      if (split != std::string_view::npos && (resource == "fifo" || resource == "memory" || resource == "slots")) {
        int64_t ahead = 0;
        const auto end = snapshot.data() + snapshot.size();
        const auto [ptr, ec] = std::from_chars(snapshot.data() + split + 1, end, ahead);
        if (ec == std::errc{} && ptr == end && ahead >= 0) *blocked = {std::string(resource), ahead};
      }
    }
    return reply.status;
  };
  auto grants = std::make_shared<PartReservations>(std::move(request));
  AdmissionWait defaults;
  grants->Acquire(parts, stop, recovery, wait ? *wait : defaults);
  grants->coordinator_pin = part_budget_.Pin({options_.node_name, attempt}, ClusterPartBudget::Clock::now(), true);
  if (!grants->coordinator_pin) throw Error(ErrorCode::kExecutionError, "the local distributed memory reservation expired before dispatch");
  return grants;
}

std::shared_ptr<void> ClusterRegistry::PinForwardedSession(const chargewire::Principal& principal,
                                                           std::stop_token& cancellation) {
  const auto* claim = principal.claims.if_contains(kAdmissionClaim);
  if (claim && !(claim->is_string() && claim->as_string() == "forwarded")) {
    if (claim->is_object()) {
      const auto* node = claim->as_object().if_contains("node");
      const auto* id = claim->as_object().if_contains("id");
      if (node && node->is_string() && id && id->is_string()) {
        if (auto pin = part_budget_.Pin({std::string(node->as_string()), std::string(id->as_string())},
                                        ClusterPartBudget::Clock::now(), false, &cancellation))
          return pin;
      }
    }
    throw Error(ErrorCode::kExecutionError, "no reserved stage slot is available for this plan attempt");
  }
  if (!principal.claims.contains(kOriginSessionClaim)) return {};
  if (!claim) throw Error(ErrorCode::kExecutionError, "the coordinator does not support distributed admission");
  return PinAuxiliarySlot();
}

std::shared_ptr<void> ClusterRegistry::PinAuxiliarySlot() {
  // A forwarded session that can itself wait for admission (a race contender)
  // must not exhaust the pool in which the admitted parts have to run.
  if (forwarded_.fetch_add(1) >= ClusterPortEngineThreads() / 4) {
    --forwarded_;
    throw Error(ErrorCode::kRateLimited, "the cluster port has no slot for another forwarded session");
  }
  return std::shared_ptr<void>(this, [this](void*) { --forwarded_; });
}

// ---- Node identities ----

std::string NodeIdentityUri(std::string_view cluster_id, std::string_view node_name) {
  return std::string(kScheme) + Lower(std::string(cluster_id)) + "/" + std::string(node_name);
}

bool IsNodeIdentity(std::string_view identity) {
  return identity.size() > kScheme.size() &&
         Lower(std::string(identity.substr(0, kScheme.size()))) == std::string(kScheme);
}

std::optional<std::pair<std::string, std::string>> ParseNodeIdentityUri(std::string_view uri) {
  if (!IsNodeIdentity(uri)) return std::nullopt;
  const std::string_view rest = uri.substr(kScheme.size());
  const auto slash = rest.find('/');
  if (slash == std::string_view::npos || slash == 0 || slash + 1 >= rest.size()) return std::nullopt;
  const std::string_view node = rest.substr(slash + 1);
  if (node.find('/') != std::string_view::npos) return std::nullopt;
  return std::make_pair(Lower(std::string(rest.substr(0, slash))), std::string(node));
}

std::optional<int64_t> MemoryLimitBytes(std::string_view limit, int64_t total_memory_bytes) {
  std::string text(limit);
  text.erase(std::remove_if(text.begin(), text.end(), [](unsigned char c) { return std::isspace(c); }), text.end());
  if (text.empty()) return std::nullopt;
  std::size_t digits = 0;
  while (digits < text.size() && (std::isdigit(static_cast<unsigned char>(text[digits])) || text[digits] == '.')) ++digits;
  if (digits == 0) return std::nullopt;
  double number = 0;
  try {
    number = std::stod(text.substr(0, digits));
  } catch (const std::exception&) {
    return std::nullopt;
  }
  const std::string unit = Lower(text.substr(digits));
  if (unit == "%") {
    if (total_memory_bytes <= 0) return std::nullopt;
    return static_cast<int64_t>(number / 100.0 * static_cast<double>(total_memory_bytes));
  }
  // DuckDB reads KB/MB/GB/TB as powers of 1000 and KiB/MiB/GiB/TiB as powers of 1024.
  static const std::pair<const char*, double> kUnits[] = {
      {"", 1.0},        {"b", 1.0},       {"bytes", 1.0},
      {"kb", 1e3},      {"mb", 1e6},      {"gb", 1e9},      {"tb", 1e12},
      {"kib", 1024.0},  {"mib", 1048576.0}, {"gib", 1073741824.0}, {"tib", 1099511627776.0},
      {"k", 1e3},       {"m", 1e6},       {"g", 1e9},       {"t", 1e12}};
  for (const auto& [name, factor] : kUnits) {
    if (unit == name) return static_cast<int64_t>(number * factor);
  }
  return std::nullopt;
}

// ---- The store: a members table in PostgreSQL, through a private DuckDB instance ----

// What a node asks of every session it opens on a peer: rows in Arrow format 1.5, under
// which a DECIMAL of up to 18 digits crosses as the 8 bytes it is inside DuckDB (the
// default 1.0 widens it to 16 on the way out and narrows it on the way in, which cost as
// much as the rest of the transfer). A session setting: clients keep the server's default,
// since a driver with an older Arrow may not read the newer layouts.
constexpr const char* kPeerSessionSetup = "SET SESSION arrow_output_version = '1.5'";
// Observability only: these tags confer no authority and never alter execution.
constexpr const char* kInternalQueryTag = R"({"client":"hardcharger-cluster","internal":true})";
constexpr std::size_t kPooledClients = 8;

static std::string FragmentSessionSetup(const InternalStatement& query) {
  std::string setup = std::string("SET hardcharger.distribution = 'off'; ") + kPeerSessionSetup;
  if (query.profile_mode >= 0) {
    const char* mode = query.profile_mode == 2 ? "detailed" : query.profile_mode == 1 ? "standard" : "off";
    setup += std::string("; SET hardcharger.capture_query_profile = '") + mode + "'";
  }
  return setup;
}

struct ClusterRegistry::Store {
  chargewire_duckdb::Environment environment;
  chargewire_duckdb::Instance instance;
  chargewire_duckdb::Connection connection;
  // Membership, catalog replay and sessions recording objects share this connection.
  // Query materializes its rows here so replay can run without holding the connection.
  std::mutex use;
  std::string secret_dir;
  std::string connect_uri;  // with timeouts; carries credentials, never logged

  ~Store() {
    connection.reset();
    instance.reset();
    environment.reset();
    if (!secret_dir.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(secret_dir, ec);
    }
  }

  // Native PostgreSQL SQL, run as the store runs it.
  void Execute(const std::string& sql) {
    std::lock_guard lock(use);
    chargewire_duckdb::RunSql(connection.get(),
                              "CALL postgres_execute(" + SqlLiteral(kStore) + ", " + SqlLiteral(sql) + ")");
  }
  // The rows, read whole here so the connection is free when this returns.
  std::shared_ptr<arrow::RecordBatchReader> Query(const std::string& sql) {
    std::lock_guard lock(use);
    auto reader = chargewire_duckdb::QueryArrow(
        connection.get(), "SELECT * FROM postgres_query(" + SqlLiteral(kStore) + ", " + SqlLiteral(sql) + ")");
    std::vector<std::shared_ptr<arrow::RecordBatch>> batches;
    while (true) {
      std::shared_ptr<arrow::RecordBatch> batch;
      const auto status = reader->ReadNext(&batch);
      if (!status.ok()) throw std::runtime_error(status.ToString());
      if (!batch) break;
      batches.push_back(std::move(batch));
    }
    return arrow::RecordBatchReader::Make(std::move(batches), reader->schema()).ValueOrDie();
  }
};

// A link to one node's cluster port: the client to it, kept across calls (one caller at
// a time), and, for a peer of the static list, what it last said about itself.
// A connection to a node's cluster port with its session, kept between calls: one call at a
// time (`use`).
struct ClusterRegistry::PeerLink {
  std::timed_mutex use;
  std::unique_ptr<chargewire::client::Client> client;
  std::unique_ptr<chargewire::client::Session> session;
  uint64_t generation = 0;  // the TLS generation the client was made at (ClusterRegistry::tls_generation_)
};

struct ClusterRegistry::Peer {
  std::string url;
  std::string node_name;   // known from the store, or from the peer's own row; guarded by mutex_ (PeerName)
  bool configured = false;  // one of cluster_peers (polled for its row)
  // What this node asks the peer (AskOver), and the heartbeat's poll on a link of its own: a
  // poll waits for no question, however long its answer takes (a cluster-wide statement of a
  // minute held the one link, and every peer missed its heartbeats and looked dead to this
  // node meanwhile), and a question waits for no poll of a peer that froze.
  PeerLink asks;
  PeerLink polls;
  // Clients for the calls made as a user (AskAs), one per call at a time, kept between
  // calls: each keeps the connections its sessions and result streams used, so a fragment
  // after the first opens no connection. Up to kPooledClients idle at once; the rest go.
  std::mutex clients_mutex;
  std::vector<std::unique_ptr<chargewire::client::Client>> clients;
  std::optional<ClusterMember> row;  // its own row, as it last reported it (configured peers)
  // When the peer last had no member endpoint (404): polled over SQL until it is asked again.
  std::optional<std::chrono::steady_clock::time_point> no_member_endpoint_at;  // guarded by mutex_
  std::chrono::steady_clock::time_point heard_at{};
  std::string error;
  // Whether the node answers on its cluster port, asked while calls wait for it (SilentFor).
  std::mutex probing;  // held by the one thread that asks
  std::mutex probe_mutex;  // guards the two below
  std::chrono::steady_clock::time_point probed_at{};  // when the last asking began
  std::optional<std::chrono::steady_clock::time_point> silent_since;  // the first asking in a row it did not answer
  // Sessions of this node's links let go of while the node did not answer (LetGo), until
  // they are ended there or forgotten (EndAbandoned).
  struct Abandoned {
    std::string session_id;
    std::chrono::steady_clock::time_point at;
  };
  std::mutex abandoned_mutex;  // guards the three below
  std::vector<Abandoned> abandoned;
  std::chrono::steady_clock::time_point end_not_before{};  // after an end that got no answer
  std::string end_error;  // the last one's, logged when it changes
};

// What the calls of one lease are waited for under.
struct ClusterRegistry::LeaseWatch {
  std::shared_ptr<std::atomic<bool>> abandoned = std::make_shared<std::atomic<bool>>(false);
  std::mutex mutex;
  std::stop_token stop;  // the asking statement's cancellation, once the lease follows it
  std::optional<std::chrono::steady_clock::time_point> stop_seen;
  // The lease is ending: its session is closed on the node whatever became of the statement
  // (a node that is there answers that; one that is not is given up as ever).
  std::atomic<bool> closing{false};
};

namespace {
// How often a call that waits for a node asks whether to wait on.
constexpr auto kWaitTurn = std::chrono::milliseconds(1000);
// How long a peer that had no member endpoint is polled over SQL before it is asked for the
// endpoint again (it may have been upgraded meanwhile).
constexpr auto kMemberEndpointAgain = std::chrono::minutes(5);
// How long a question waits for the link another question is on before it takes one of its own.
constexpr auto kLinkWait = std::chrono::milliseconds(100);
// A wait this long makes the waiting thread ask the node whether it is there at all.
constexpr auto kProbeAfter = std::chrono::milliseconds(2000);
constexpr auto kProbeEvery = std::chrono::milliseconds(2000);
// With no asking for this long, what is known of the node is too old to count.
constexpr auto kProbeStale = std::chrono::milliseconds(15000);
// What a cancelled statement's own cancel on the node gets to end the call the usual way.
constexpr auto kCancelGrace = std::chrono::milliseconds(2000);
// Sessions let go of on one node and not ended yet: a link lets go of one at a time, so
// more than a few means a node that goes silent again and again; the oldest go first.
constexpr std::size_t kAbandonedKept = 64;
}  // namespace

AbandonedSession WhatOfAbandonedSession(const ClusterMember* member, std::chrono::duration<double> since_let_go) {
  if (member == nullptr || member->state == "gone") return AbandonedSession::kForget;
  if (member->heartbeat_age_seconds && *member->heartbeat_age_seconds < since_let_go.count()) return AbandonedSession::kEnd;
  return AbandonedSession::kWait;
}

ClusterRegistry::ClusterRegistry(Runtime& runtime, ClusterOptions options)
    : runtime_(runtime), options_(std::move(options)), started_at_(std::chrono::system_clock::now()) {
  for (const auto& url : options_.peers) {
    // One peer list for every node (a Helm chart hands each pod the whole StatefulSet): a
    // node's own URL in it is itself, not a peer.
    if (url == options_.advertise_url) continue;
    auto peer = std::make_unique<Peer>();
    peer->url = url;
    peer->configured = true;
    links_.push_back(std::move(peer));
  }
}

ClusterRegistry::~ClusterRegistry() { Stop(); }

std::string ClusterRegistry::mode() const {
  const bool peers = !options_.peers.empty();
  if (!options_.store_uri.empty() && peers) return "store+peers";
  if (!options_.store_uri.empty()) return "store";
  if (peers) return "peers";
  return "self";
}

std::string ClusterRegistry::store_error() const {
  std::lock_guard lock(mutex_);
  return store_error_;
}

void ClusterRegistry::Start() {
  if (!options_.store_uri.empty()) {
    auto store = std::make_unique<Store>();
    using chargewire_duckdb::Call;
    using chargewire_duckdb::Str;
    Call([&](auto* err) { return duckdb_v2_environment_create(store->environment.out(), err); });
    // A private instance: nothing spills next to the database, and no secret of the host's
    // DuckDB profile (a default PostgreSQL secret there would change where the store
    // connects) is picked up.
    std::error_code ec;
    const auto secret_dir = std::filesystem::temp_directory_path(ec) / ("hardcharger-cluster-" + RandomUuid());
    if (ec || !std::filesystem::create_directory(secret_dir, ec) || ec) {
      throw std::runtime_error("cluster: no private secret directory for the store's DuckDB instance");
    }
    std::filesystem::permissions(secret_dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, ec);
    store->secret_dir = secret_dir.string();
    const std::vector<std::pair<std::string, std::string>> settings = {{"secret_directory", store->secret_dir},
                                                                       {"temp_directory", ""}};
    std::vector<duckdb_v2_str> names, values;
    for (const auto& [name, value] : settings) {
      names.push_back(Str(name));
      values.push_back(Str(value));
    }
    Call([&](auto* err) {
      return duckdb_v2_instance_create_with_options(store->environment.get(), names.data(), values.data(),
                                                    names.size(), store->instance.out(), err);
    });
    const duckdb_v2_identifier_t memory = Str("memory");
    const duckdb_v2_str path = Str(":memory:");
    Call([&](auto* err) {
      return duckdb_v2_instance_attach(store->instance.get(), &memory, &path, nullptr, true, err);
    });
    Call([&](auto* err) { return duckdb_v2_connection_create(store->instance.get(), store->connection.out(), err); });
    try {
      chargewire_duckdb::RunSql(store->connection.get(), "LOAD postgres");
    } catch (const std::exception&) {
      chargewire_duckdb::RunSql(store->connection.get(), "INSTALL postgres; LOAD postgres");
    }
    store->connect_uri = authz::StoreConnectionWithTimeouts(options_.store_uri, options_.store_timeout);
    try {
      chargewire_duckdb::RunSql(store->connection.get(), "ATTACH " + SqlLiteral(store->connect_uri) + " AS " +
                                                             std::string(kStore) + " (TYPE postgres)");
    } catch (const std::exception& e) {
      // The error may quote the connection string: never let it out with its credentials.
      throw std::runtime_error("cluster: could not connect to the PostgreSQL store for membership: " +
                               RedactCredentials(e.what(), {store->connect_uri, options_.store_uri}));
    }
    // Two nodes starting at once can race on CREATE ... IF NOT EXISTS: retry.
    std::string last;
    for (int attempt = 0; attempt < 5; ++attempt) {
      try {
        store->Execute(std::string("CREATE SCHEMA IF NOT EXISTS ") + kSchema);
        store->Execute(std::string("CREATE TABLE IF NOT EXISTS ") + kSchema +
                       ".members ("
                       "cluster_id uuid NOT NULL, instance_id uuid NOT NULL, node_name text NOT NULL, "
                       "url text NOT NULL, role text NOT NULL, state text NOT NULL, "
                       "hardcharger_version text NOT NULL, duckdb_version text NOT NULL, hostname text, "
                       "started_at timestamptz NOT NULL, heartbeat_at timestamptz NOT NULL, "
                       "threads integer, memory_limit_bytes bigint, fragment_slots integer, "
                       "running_fragments integer, client_url text, PRIMARY KEY (cluster_id, instance_id))");
        store->Execute(std::string("ALTER TABLE ") + kSchema + ".members ADD COLUMN IF NOT EXISTS client_url text");
        store->Execute(std::string("CREATE TABLE IF NOT EXISTS ") + kSchema +
                       ".objects (seq bigserial PRIMARY KEY, cluster_id uuid NOT NULL, kind text NOT NULL, "
                       "name text NOT NULL, payload text NOT NULL, created_by text NOT NULL, "
                       "origin_node text NOT NULL, origin_instance uuid NOT NULL, "
                       "created_at timestamptz NOT NULL DEFAULT now())");
        // The files distributed writes of this cluster are writing (write_orphans.hpp): the only
        // files the orphan sweep may take.
        store->Execute(std::string("CREATE TABLE IF NOT EXISTS ") + kSchema +
                       ".writes (cluster_id uuid NOT NULL, statement_id text NOT NULL, lake text NOT NULL, "
                       "file text NOT NULL, created_at timestamptz NOT NULL DEFAULT now(), PRIMARY KEY (cluster_id, file))");
        last.clear();
        break;
      } catch (const std::exception& e) {
        last = RedactCredentials(e.what(), {store->connect_uri, options_.store_uri});
        std::this_thread::sleep_for(std::chrono::milliseconds(100 * (attempt + 1)));
      }
    }
    if (!last.empty()) throw std::runtime_error("cluster: could not create the members table: " + last);
    store_ = std::move(store);
  }
  if (store_) {
    // Everything the cluster made before this node joined, before it takes anyone's
    // statement as a member: a node without the cluster's secrets and macros is not ready.
    const int applied = ApplyObjects();
    if (applied > 0) Log(LogLevel::kInfo, "cluster: applied the cluster's objects", {{"records", std::to_string(applied)}});
  }
  {
    // The listener is up (main.cc starts it first): the node is ready as far as the others
    // are concerned, and that is what its first row says.
    std::lock_guard lock(mutex_);
    self_state_ = "ready";
  }
  if (store_) StoreHeartbeat();  // this node's first row, and the cluster as it is now; throws if the store refuses
  if (store_) {
    heartbeat_thread_ = std::thread([this] { HeartbeatLoop(); });
    replay_thread_ = std::thread([this] { ReplayLoop(); });
  }
  if (!options_.peers.empty()) peer_thread_ = std::thread([this] { PeerLoop(); });
  end_thread_ = std::thread([this] { EndAbandonedLoop(); });
  LogFields fields{{"cluster_id", options_.cluster_id},
                   {"node", options_.node_name},
                   {"url", options_.advertise_url},
                   {"role", options_.role},
                   {"membership", mode()}};
  if (!options_.peers.empty()) fields.emplace_back("peers", std::to_string(options_.peers.size()));
  Log(LogLevel::kInfo, "joined the cluster", fields);
  if (mode() == "self") {
    Log(LogLevel::kWarning,
        "cluster membership has nowhere to live: this node sees only itself. Give the cluster a PostgreSQL "
        "access-control store (rbac_store_uri), or list the other nodes in cluster_peers");
  }
}

void ClusterRegistry::AskLater(const std::string& token, const std::string& sql, const std::vector<std::string>& nodes) {
  {
    std::lock_guard lock(later_mutex_);
    if (stopping_) return;
    later_.push_back({token, sql, nodes, {}});
    if (!later_thread_.joinable()) later_thread_ = std::thread([this] { LaterLoop(); });
  }
  later_wake_.notify_one();
}

void ClusterRegistry::ReleaseLater(std::vector<std::shared_ptr<void>> holds) {
  if (holds.empty()) return;
  {
    std::lock_guard lock(later_mutex_);
    if (stopping_) return;  // dropped here, then: the links are closing anyway
    later_.push_back({{}, {}, {}, std::move(holds)});
    if (!later_thread_.joinable()) later_thread_ = std::thread([this] { LaterLoop(); });
  }
  later_wake_.notify_one();
}

void ClusterRegistry::DropRun(std::shared_ptr<RemoteRun> run) {
  if (!run) return;
  {
    std::lock_guard lock(later_mutex_);
    if (!stopping_) {
      dropped_runs_.push_back(std::move(run));
      if (!later_thread_.joinable()) later_thread_ = std::thread([this] { LaterLoop(); });
    }
  }
  if (run) {
    run.reset();  // stopping: cancelled and joined here (~RemoteRun)
    return;
  }
  later_wake_.notify_one();
}

void ClusterRegistry::LaterLoop() {
  // Runs that were cancelled and have not ended yet: each is dropped (its thread joined)
  // once it ends, so none waits for another. Joined here at Stop() (when this returns).
  std::vector<std::shared_ptr<RemoteRun>> ending;
  for (;;) {
    LaterAsk ask;
    bool asked = false;
    std::vector<std::shared_ptr<RemoteRun>> dropped;
    {
      std::unique_lock lock(later_mutex_);
      auto ready = [this] { return stopping_ || !later_.empty() || !dropped_runs_.empty(); };
      if (ending.empty()) {
        later_wake_.wait(lock, ready);
      } else {
        later_wake_.wait_for(lock, std::chrono::milliseconds(20), ready);
      }
      if (stopping_) return;  // what is left is dropped: the nodes sweep it
      dropped.swap(dropped_runs_);
      if (!later_.empty()) {
        ask = std::move(later_.front());
        later_.erase(later_.begin());
        asked = true;
      }
    }
    for (auto& run : dropped) {
      run->Cancel();  // one request each; the runs end on their own threads
      ending.push_back(std::move(run));
    }
    std::erase_if(ending, [](const std::shared_ptr<RemoteRun>& run) { return run->done(); });
    if (!asked) continue;
    if (!ask.holds.empty()) {
      ask.holds.clear();  // each closes its session on the node
      continue;
    }
    try {
      AskAs(ask.token, ask.sql, true, nullptr, ask.nodes);
    } catch (const std::exception&) {
    }
  }
}

void ClusterRegistry::Stop() {
  if (stopped_.exchange(true)) return;
  std::thread later;
  {
    // Under the lock AskLater takes: none starts the thread after this, and the one that
    // may be running is ours to join.
    std::scoped_lock lock(later_mutex_, wake_mutex_);
    stopping_ = true;
    later = std::move(later_thread_);
  }
  wake_.notify_all();
  later_wake_.notify_all();
  if (heartbeat_thread_.joinable()) heartbeat_thread_.join();
  if (replay_thread_.joinable()) replay_thread_.join();
  if (peer_thread_.joinable()) peer_thread_.join();
  if (end_thread_.joinable()) end_thread_.join();
  if (later.joinable()) later.join();
  // Drop outstanding sessions and join deferred reducers while membership and
  // peer links are still available. Stop has closed the queue to new work.
  later_.clear();
  dropped_runs_.clear();  // each cancelled and joined (~RemoteRun)
  if (store_) {
    try {
      StoreWriteState("gone");
    } catch (const std::exception& e) {
      Log(LogLevel::kWarning, "cluster: could not record this node as gone",
          {{"error", RedactCredentials(e.what(), {store_->connect_uri, options_.store_uri})}});
    }
    store_.reset();
  }
  std::lock_guard links(links_mutex_);
  for (auto& peer : links_) {
    for (PeerLink* link : {&peer->asks, &peer->polls}) {
      std::lock_guard use(link->use);
      link->session.reset();
      link->client.reset();
    }
  }
}

bool ClusterRegistry::WaitOrStop(std::chrono::milliseconds how_long) {
  std::unique_lock lock(wake_mutex_);
  return !wake_.wait_for(lock, how_long, [this] { return stopping_.load(); });
}

ClusterMember ClusterRegistry::Self() const {
  ClusterMember self;
  self.cluster_id = options_.cluster_id;
  self.instance_id = runtime_.instance_id;
  self.node_name = options_.node_name;
  self.url = options_.advertise_url;
  self.client_url = options_.client_url;
  self.role = options_.role;
  {
    std::lock_guard lock(mutex_);
    self.state = runtime_.draining ? "draining" : self_state_;
  }
  self.source = "self";
  self.hardcharger_version = options_.hardcharger_version;
  self.duckdb_version = options_.duckdb_version;
  self.hostname = options_.hostname;
  self.started_at = started_at_;
  self.heartbeat_at = std::chrono::system_clock::now();
  self.heartbeat_age_seconds = 0;
  self.threads = options_.threads;
  self.memory_limit_bytes = options_.memory_limit_bytes;
  if (options_.resources) {
    if (const auto live = options_.resources()) {
      self.threads = live->first;
      if (live->second > 0) self.memory_limit_bytes = live->second;
    }
  }
  self.fragment_slots = part_budget_.capacity();
  self.running_fragments = part_budget_.active();
  return self;
}

std::vector<ClusterMember> ClusterRegistry::Members() const {
  std::vector<ClusterMember> members;
  members.push_back(Self());
  const auto now = std::chrono::steady_clock::now();
  {
    std::lock_guard lock(mutex_);
    // The store's rows are as old as the last read of them: while the store is away, a
    // node that stopped meanwhile ages out like one whose heartbeats stopped.
    const double since_read = store_read_at_ == std::chrono::steady_clock::time_point{}
                                  ? 0.0
                                  : std::chrono::duration<double>(now - store_read_at_).count();
    for (const auto& member : from_store_) {
      if (member.instance_id == runtime_.instance_id) continue;
      members.push_back(member);
      if (members.back().heartbeat_age_seconds) *members.back().heartbeat_age_seconds += since_read;
    }
  }
  std::lock_guard links(links_mutex_);
  for (const auto& peer : links_) {
    if (!peer->configured) continue;
    std::lock_guard lock(mutex_);
    if (peer->row) {
      // A peer the store already lists is the same node: keep the store's row, which has
      // the store's clock, and say the peer answered.
      const bool listed = std::any_of(members.begin(), members.end(), [&](const ClusterMember& m) {
        return !m.instance_id.empty() && m.instance_id == peer->row->instance_id;
      });
      if (listed) continue;
      ClusterMember member = *peer->row;
      member.source = "peer";
      member.url = peer->url;  // as this node reaches it
      member.heartbeat_age_seconds =
          std::chrono::duration<double>(now - peer->heard_at).count();
      member.error = peer->error;
      members.push_back(std::move(member));
    } else {
      ClusterMember member;
      member.cluster_id = options_.cluster_id;
      member.url = peer->url;
      member.state = "unreachable";
      member.source = "peer";
      member.error = peer->error.empty() ? "not asked yet" : peer->error;
      members.push_back(std::move(member));
    }
  }
  for (ClusterMember& member : members) {
    if (member.source == "self") continue;
    if (std::string why = RefusedWhy(member.node_name, member.url); !why.empty()) member.error = "certificate refused: " + why;
  }
  return members;
}

bool ClusterRegistry::Alive(const ClusterMember& member) const {
  // A draining node refuses new sessions: no fragment, stage or pull goes to it.
  if (member.state != "ready" && member.state != "joining") return false;
  // Nor to a node whose certificate this node refused (revoked, or not the node's).
  if (member.source != "self" && !RefusedWhy(member.node_name, member.url).empty()) return false;
  const double within = 5.0 * static_cast<double>(options_.heartbeat.count());
  return member.heartbeat_age_seconds && *member.heartbeat_age_seconds <= within;
}

std::pair<int64_t, int64_t> ClusterRegistry::RankAmongLive() const {
  std::vector<std::string> names;
  for (const ClusterMember& member : Members()) {
    if ((member.source == "self" || Alive(member)) && !member.node_name.empty()) names.push_back(member.node_name);
  }
  std::sort(names.begin(), names.end());
  names.erase(std::unique(names.begin(), names.end()), names.end());
  const auto at = std::find(names.begin(), names.end(), options_.node_name);
  return {at == names.end() ? 0 : static_cast<int64_t>(at - names.begin()), static_cast<int64_t>(names.size())};
}

void ClusterRegistry::HeartbeatLoop() {
  int beats = 0;
  while (WaitOrStop(options_.heartbeat)) {
    // With static peers, their loop does this.
    if (options_.peers.empty()) {
      try {
        WatchCrl();
        AskRefusedAgain();
      } catch (const std::exception& e) {
        Log(LogLevel::kWarning, "cluster: the nodes' certificates could not be asked again", {{"error", e.what()}});
      }
    }
    try {
      StoreHeartbeat();
      if (beats++ % 5 == 0) {
        // Rows of nodes long gone: nobody needs them, and the table stays small.
        store_->Execute(std::string("DELETE FROM ") + kSchema + ".members WHERE cluster_id = " +
                        SqlLiteral(options_.cluster_id) + " AND heartbeat_at < now() - interval '" + kForgetAfter +
                        "'");
        // This node's earlier starts under its name (each start is a new instance): the node is
        // back, so they are not listed beside it. Only those that stopped or are no longer alive
        // (Alive's bound), so a second live node under the same name stays visible.
        store_->Execute(std::string("DELETE FROM ") + kSchema + ".members WHERE cluster_id = " +
                        SqlLiteral(options_.cluster_id) + " AND node_name = " + SqlLiteral(options_.node_name) +
                        " AND instance_id <> " + SqlLiteral(runtime_.instance_id) + " AND (state = 'gone' OR " +
                        "heartbeat_at < now() - interval '" + std::to_string(5 * options_.heartbeat.count()) +
                        " seconds')");
      }
    } catch (const std::exception& e) {
      const std::string error = RedactCredentials(e.what(), {store_->connect_uri, options_.store_uri});
      bool first;
      {
        std::lock_guard lock(mutex_);
        first = store_error_.empty();
        store_error_ = error;
      }
      if (first) Log(LogLevel::kWarning, "cluster: the membership store did not answer", {{"error", error}});
    }
  }
}

// A live node can spend several heartbeat intervals installing an extension or
// attaching a catalog. After the initial synchronous replay, one worker keeps
// applying the records in order while membership continues to renew.
void ClusterRegistry::ReplayLoop() {
  bool failed = false;
  while (WaitOrStop(options_.heartbeat)) {
    try {
      ApplyObjects();
      failed = false;
    } catch (const std::exception& e) {
      if (!failed) {
        Log(LogLevel::kWarning, "cluster: could not read the cluster's objects",
            {{"error", RedactCredentials(e.what(), {store_->connect_uri, options_.store_uri})}});
      }
      failed = true;
    }
  }
}

void ClusterRegistry::StoreWriteState(const std::string& state) {
  store_->Execute(std::string("UPDATE ") + kSchema + ".members SET state = " + SqlLiteral(state) +
                  ", heartbeat_at = now() WHERE cluster_id = " + SqlLiteral(options_.cluster_id) +
                  " AND instance_id = " + SqlLiteral(runtime_.instance_id));
}

void ClusterRegistry::StoreHeartbeat() {
  const ClusterMember self = Self();
  const std::string& state = self.state;
  store_->Execute(
      std::string("INSERT INTO ") + kSchema +
      ".members (cluster_id, instance_id, node_name, url, role, state, hardcharger_version, duckdb_version, "
      "hostname, started_at, heartbeat_at, threads, memory_limit_bytes, fragment_slots, running_fragments, client_url) VALUES (" +
      SqlLiteral(self.cluster_id) + ", " + SqlLiteral(self.instance_id) + ", " + SqlLiteral(self.node_name) + ", " +
      SqlLiteral(self.url) + ", " + SqlLiteral(self.role) + ", " + SqlLiteral(state) + ", " +
      SqlLiteral(self.hardcharger_version) + ", " + SqlLiteral(self.duckdb_version) + ", " +
      SqlLiteral(self.hostname) + ", " + TimestampLiteral(started_at_) + "::timestamptz, now(), " +
      IntOrNull(self.threads) + ", " + IntOrNull(self.memory_limit_bytes) + ", " + IntOrNull(self.fragment_slots) +
      ", " + IntOrNull(self.running_fragments) + ", " + SqlLiteral(self.client_url) +
      ") ON CONFLICT (cluster_id, instance_id) DO UPDATE SET state = EXCLUDED.state, role = EXCLUDED.role, "
      "url = EXCLUDED.url, client_url = EXCLUDED.client_url, heartbeat_at = now(), threads = EXCLUDED.threads, "
      "memory_limit_bytes = EXCLUDED.memory_limit_bytes, fragment_slots = EXCLUDED.fragment_slots, "
      "running_fragments = EXCLUDED.running_fragments");
  auto reader = store_->Query(
      std::string("SELECT cluster_id::text AS cluster_id, instance_id::text AS instance_id, node_name, url, role, "
                  "state, hardcharger_version, duckdb_version, hostname, started_at, heartbeat_at, "
                  "extract(epoch from now() - heartbeat_at)::double precision AS heartbeat_age_seconds, threads, "
                  "memory_limit_bytes, fragment_slots, running_fragments, client_url FROM ") +
      kSchema + ".members WHERE cluster_id = " + SqlLiteral(options_.cluster_id) + " ORDER BY started_at");
  std::vector<ClusterMember> rows;
  while (true) {
    std::shared_ptr<arrow::RecordBatch> batch;
    const auto status = reader->ReadNext(&batch);
    if (!status.ok()) throw std::runtime_error(status.ToString());
    if (!batch) break;
    for (int64_t i = 0; i < batch->num_rows(); ++i) {
      ClusterMember member = MemberFromRow(Row(*batch, i));
      member.source = "store";
      rows.push_back(std::move(member));
    }
  }
  bool recovered;
  {
    std::lock_guard lock(mutex_);
    from_store_ = std::move(rows);
    store_read_at_ = std::chrono::steady_clock::now();
    recovered = !store_error_.empty();
    store_error_.clear();
  }
  if (recovered) Log(LogLevel::kInfo, "cluster: the membership store answers again");
}

void ClusterRegistry::RecordObject(const std::string& kind, const std::string& name, const std::string& record,
                                   const std::string& created_by) {
  if (!store_) return;
  const std::string payload = EncryptClusterPayload(options_.secret_key, record);
  store_->Execute(std::string("INSERT INTO ") + kSchema +
                  ".objects (cluster_id, kind, name, payload, created_by, origin_node, origin_instance) VALUES (" +
                  SqlLiteral(options_.cluster_id) + ", " + SqlLiteral(kind) + ", " + SqlLiteral(name) + ", " +
                  SqlLiteral(payload) + ", " + SqlLiteral(created_by) + ", " + SqlLiteral(options_.node_name) + ", " +
                  SqlLiteral(runtime_.instance_id) + ")");
  Log(LogLevel::kInfo, "cluster object recorded for every node", {{"kind", kind}, {"name", name}, {"user", created_by}});
}

bool ClusterRegistry::JournalWrite(const std::string& statement_id, const std::string& lake, const std::vector<std::string>& files) {
  if (!store_ || files.empty()) return false;
  std::string values;
  for (const auto& file : files) {
    values += (values.empty() ? "" : ", ") + std::string("(") + SqlLiteral(options_.cluster_id) + ", " + SqlLiteral(statement_id) +
              ", " + SqlLiteral(lake) + ", " + SqlLiteral(file) + ")";
  }
  store_->Execute(std::string("INSERT INTO ") + kSchema + ".writes (cluster_id, statement_id, lake, file) VALUES " + values +
                  " ON CONFLICT (cluster_id, file) DO NOTHING");
  return true;
}

void ClusterRegistry::ForgetWrite(const std::string& statement_id) {
  if (!store_) return;
  store_->Execute(std::string("DELETE FROM ") + kSchema + ".writes WHERE cluster_id = " + SqlLiteral(options_.cluster_id) +
                  " AND statement_id = " + SqlLiteral(statement_id));
}

void ClusterRegistry::SettleWrite(const std::string& statement_id) {
  if (!store_) return;
  store_->Execute(std::string("UPDATE ") + kSchema + ".writes SET created_at = now() WHERE cluster_id = " +
                  SqlLiteral(options_.cluster_id) + " AND statement_id = " + SqlLiteral(statement_id));
}

void ClusterRegistry::ForgetWriteFile(const std::string& file, std::chrono::seconds only_older_than) {
  if (!store_) return;
  std::string sql = std::string("DELETE FROM ") + kSchema + ".writes WHERE cluster_id = " + SqlLiteral(options_.cluster_id) +
                    " AND file = " + SqlLiteral(file);
  if (only_older_than.count() > 0) {
    sql += " AND created_at < now() - interval '" + std::to_string(only_older_than.count()) + " seconds'";
  }
  store_->Execute(sql);
}

bool ClusterRegistry::HasExpiredWrites(std::chrono::seconds older_than) {
  if (!store_) return false;
  auto reader = store_->Query(std::string("SELECT 1 FROM ") + kSchema + ".writes WHERE cluster_id = " +
                              SqlLiteral(options_.cluster_id) + " AND created_at < now() - interval '" +
                              std::to_string(older_than.count()) + " seconds' LIMIT 1");
  for (;;) {
    std::shared_ptr<arrow::RecordBatch> batch;
    const auto status = reader->ReadNext(&batch);
    if (!status.ok()) throw std::runtime_error(status.ToString());
    if (!batch) return false;
    if (batch->num_rows() != 0) return true;
  }
}

std::optional<std::vector<std::string>> ClusterRegistry::JournaledWrites(const std::string& lake, std::chrono::seconds older_than) {
  if (!store_) return std::nullopt;
  auto reader = store_->Query(std::string("SELECT file FROM ") + kSchema + ".writes WHERE cluster_id = " +
                              SqlLiteral(options_.cluster_id) + " AND lake = " + SqlLiteral(lake) +
                              " AND created_at < now() - interval '" + std::to_string(older_than.count()) + " seconds'");
  std::vector<std::string> files;
  while (true) {
    std::shared_ptr<arrow::RecordBatch> batch;
    const auto status = reader->ReadNext(&batch);
    if (!status.ok()) throw std::runtime_error(status.ToString());
    if (!batch) break;
    for (int64_t i = 0; i < batch->num_rows(); ++i) files.push_back(Row(*batch, i).Text("file"));
  }
  return files;
}

std::vector<ClusterObjectRecord> ClusterRegistry::Objects() const {
  std::lock_guard lock(mutex_);
  return objects_;
}

namespace {

constexpr const char* kNotReplayed =
    "this record was written by an earlier build, which recorded no user to replay it as: make the object again";

std::string WaitsFor(int64_t seq) {
  return "waits for record " + std::to_string(seq) +
         " of the same object, which could not be applied here yet (see its error)";
}

bool ContainsNoCase(std::string_view text, std::string_view what) {
  if (what.empty()) return false;
  return std::search(text.begin(), text.end(), what.begin(), what.end(), [](char a, char b) {
           return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
         }) != text.end();
}

// A record's replay (Session::RecordClusterObject wrote it): the statement, and who runs it how.
struct Replay {
  std::string sql;               // the statement as recorded
  std::string run;               // what the replaying session runs: the creator's USE and search path, then sql
  chargewire::Principal who;     // the user who made it, with the claims access control reads
  // The view, macro or type it makes or drops, where it resolved (a record that names one).
  std::optional<std::array<std::string, 3>> target;
  bool drops = false;     // a DROP of that object (records that say so: "op")
  bool replaces = false;  // a CREATE OR REPLACE of it
};

// The statement's words before its first name, upper case and single-spaced ("DROP MACRO TABLE IF EXISTS").
std::string StatementHead(const std::string& sql) {
  std::string head;
  bool space = false;
  for (char c : sql) {
    if (c == '"' || c == '(' || c == '\'' || c == '.') break;
    if (std::isspace(static_cast<unsigned char>(c))) {
      space = !head.empty();
      continue;
    }
    if (space) head += ' ';
    space = false;
    head += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  return head;
}

// The DROP a node runs itself for a record's object (ApplyRecord): that one object, by its
// resolved name, IF EXISTS and never CASCADE, whatever the user's statement said. Empty for a
// kind it does not drop itself.
std::string NodeDropSql(const std::string& kind, const std::string& sql, const std::array<std::string, 3>& target) {
  const std::string name = SqlIdentifier(target[0]) + "." + SqlIdentifier(target[1]) + "." + SqlIdentifier(target[2]);
  if (kind == "view") return "DROP VIEW IF EXISTS " + name;
  if (kind == "type") return "DROP TYPE IF EXISTS " + name;
  if (kind == "macro") {
    return (StatementHead(sql).starts_with("DROP MACRO TABLE") ? "DROP MACRO TABLE IF EXISTS " : "DROP MACRO IF EXISTS ") + name;
  }
  return {};
}

// One object's key across records: its namespace (views share the tables' one; macros and
// types each have their own), then catalog.schema.name, lowercase (DuckDB names are).
std::string ObjectKey(const std::string& kind, const std::array<std::string, 3>& target) {
  const std::string space = kind == "view" || kind == "table" ? "relation" : kind;
  std::string key = space + "\x1f" + target[0] + "\x1f" + target[1] + "\x1f" + target[2];
  for (auto& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return key;
}

// nullopt for a record this build does not replay (an earlier format, or one that does not
// hold together).
std::optional<Replay> ReplayOf(const std::string& record) {
  boost::json::value doc;
  try {
    doc = boost::json::parse(record);
  } catch (const std::exception&) {
    return std::nullopt;
  }
  const auto* object = doc.if_object();
  if (object == nullptr) return std::nullopt;
  auto text = [&](const char* key) -> std::optional<std::string> {
    const auto* value = object->if_contains(key);
    if (value == nullptr || !value->is_string()) return std::nullopt;
    return std::string(value->as_string());
  };
  const auto* version = object->if_contains("v");
  const auto sql = text("sql"), catalog = text("catalog"), schema = text("schema"), search_path = text("search_path");
  const auto* user = object->if_contains("user");
  if (version == nullptr || !version->is_int64() || version->as_int64() != 2 || !sql || !catalog || !schema || !search_path ||
      user == nullptr || !user->is_object()) {
    return std::nullopt;
  }
  Replay replay;
  replay.sql = *sql;
  const auto& u = user->as_object();
  const auto* name = u.if_contains("name");
  const auto* role = u.if_contains("role");
  const auto* method = u.if_contains("auth_method");
  const auto* claims = u.if_contains("claims");
  if (name == nullptr || !name->is_string() || name->as_string().empty() || role == nullptr || !role->is_string() ||
      (claims != nullptr && !claims->is_object())) {
    return std::nullopt;
  }
  replay.who.name = std::string(name->as_string());
  replay.who.role = std::string(role->as_string());
  if (method != nullptr && method->is_string()) replay.who.auth_method = std::string(method->as_string());
  if (claims != nullptr) {
    for (const char* claim : {"catalog_access", "scope_id", "idp", kActiveRoleClaim}) {
      if (const auto* value = claims->as_object().if_contains(claim)) replay.who.claims[claim] = *value;
    }
  }
  const auto* elevated = object->if_contains("system_admin");
  replay.who.claims[kClusterReplayClaim] =
      boost::json::object{{"system_admin", elevated != nullptr && elevated->is_bool() && elevated->as_bool()}};
  // The object's name is in the statement as it resolved where it was made: a record whose
  // statement does not name it so is not replayed.
  if (const auto* target = object->if_contains("target"); target != nullptr && !target->is_null()) {
    const auto* parts = target->if_array();
    if (parts == nullptr || parts->size() != 3 ||
        !std::all_of(parts->begin(), parts->end(), [](const boost::json::value& v) { return v.is_string(); })) {
      return std::nullopt;
    }
    const std::string qualified = SqlIdentifier((*parts)[0].as_string()) + "." + SqlIdentifier((*parts)[1].as_string()) + "." +
                                  SqlIdentifier((*parts)[2].as_string());
    if (replay.sql.find(qualified) == std::string::npos) return std::nullopt;
    replay.target = std::array<std::string, 3>{std::string((*parts)[0].as_string()), std::string((*parts)[1].as_string()),
                                               std::string((*parts)[2].as_string())};
    replay.drops = text("op") == std::optional<std::string>("drop");
    replay.replaces = !replay.drops && StatementHead(replay.sql).starts_with("CREATE OR REPLACE");
  }
  // The rest of the statement's names resolve where they did for its user.
  if (!catalog->empty() && !schema->empty()) replay.run += "USE " + SqlIdentifier(*catalog) + "." + SqlIdentifier(*schema) + ";\n";
  if (!search_path->empty()) replay.run += "SET search_path = " + SqlLiteral(*search_path) + ";\n";
  replay.run += replay.sql;
  return replay;
}

}  // namespace

// The record's statement runs on this node as the user who made it (a token of theirs with the
// replay claim, over this node's own cluster port), so this node's access checks apply to it as
// to anything else they run here: never as the administrator, whoever made it.
//
// One exception, a DROP of what this node's replay of the same user's earlier record made,
// still unchanged here (same oid): the log is history, and that user could drop it where
// they ran it, so it is dropped here as the node, whoever the access-control store says
// owns the name now (a later user's object of that name, made after this drop, would
// otherwise find the old one still here).
std::optional<std::string> ClusterRegistry::LocalObjectId(const std::string& kind, const std::array<std::string, 3>& target) {
  std::string listing;
  if (kind == "view") {
    listing = "SELECT string_agg(view_oid::VARCHAR, ',' ORDER BY view_oid) AS oid FROM duckdb_views() WHERE NOT temporary AND view_name";
  } else if (kind == "macro") {
    listing = "SELECT string_agg(function_oid::VARCHAR, ',' ORDER BY function_oid) AS oid FROM duckdb_functions() "
              "WHERE function_type IN ('macro', 'table_macro') AND function_name";
  } else if (kind == "type") {
    listing = "SELECT string_agg(type_oid::VARCHAR, ',' ORDER BY type_oid) AS oid FROM duckdb_types() WHERE type_name";
  } else {
    return {};
  }
  const NodeAnswer answer = AskNode(options_.node_name, listing + " = " + SqlLiteral(target[2]) + " AND database_name = " +
                                                            SqlLiteral(target[0]) + " AND schema_name = " + SqlLiteral(target[1]));
  if (!answer.error.empty() || !answer.table || answer.table->num_rows() != 1) return std::nullopt;  // unknown
  const auto chunk = answer.table->column(0)->chunk(0);
  const auto scalar = chunk->GetScalar(0);
  if (!scalar.ok()) return std::nullopt;
  if (!(*scalar)->is_valid) return std::string();  // none here
  return (*scalar)->ToString();
}

void ClusterRegistry::ApplyRecord(ClusterObjectRecord& record, const std::string& payload) {
  const auto replay = ReplayOf(payload);
  const std::string& sql = replay ? replay->sql : payload;
  const std::string key = replay && replay->target ? ObjectKey(record.kind, *replay->target) : "";
  try {
    if (!replay) throw std::runtime_error(kNotReplayed);
    bool as_node = false;
    bool gone = false;  // a DROP of an object this node does not have: the state wanted already
    if (replay->drops && !key.empty() && !NodeDropSql(record.kind, replay->sql, *replay->target).empty()) {
      const auto id = LocalObjectId(record.kind, *replay->target);
      gone = id && id->empty();
    }
    if (replay->drops && !key.empty() && !gone) {
      std::optional<MadeHere> made;
      {
        std::lock_guard lock(mutex_);
        if (const auto it = made_here_.find(key); it != made_here_.end()) made = it->second;
      }
      as_node = made && made->creator == record.created_by && !made->oid.empty() &&
                !NodeDropSql(record.kind, replay->sql, *replay->target).empty() &&
                LocalObjectId(record.kind, *replay->target) == made->oid;
    }
    if (gone) {
      Log(LogLevel::kInfo, "cluster object already settled here",
          {{"seq", std::to_string(record.seq)}, {"kind", record.kind}, {"name", record.name}, {"from", record.origin_node},
           {"error", "not here"}});
    } else if (as_node) {
      // That object alone (RESTRICT): what depends on it here is others' to drop, not the node's.
      const NodeAnswer answer = AskNode(options_.node_name, NodeDropSql(record.kind, replay->sql, *replay->target),
                                        std::chrono::milliseconds(120000));
      if (!answer.error.empty()) throw std::runtime_error(answer.error);
    } else {
      if (!runtime_.mint_token) throw std::runtime_error("this node mints no tokens to replay with");
      const std::string token = runtime_.mint_token(replay->who);
      const auto answers = AskAs(token, InternalStatement(replay->run), /*include_self=*/true, nullptr, {options_.node_name}, 1, {},
                                 /*timeout_ms=*/120000,  // an ATTACH or INSTALL takes its time
                                 /*fragment_setup=*/false);
      if (answers.size() != 1) throw std::runtime_error("this node did not answer its own replay");
      if (!answers[0].error.empty()) throw std::runtime_error(answers[0].error);
    }
    if (!key.empty()) {
      // What this replay made (its creator and oid), or that the object is gone.
      std::string oid = replay->drops ? std::string() : LocalObjectId(record.kind, *replay->target).value_or("");
      std::lock_guard lock(mutex_);
      if (oid.empty()) {
        made_here_.erase(key);
      } else {
        made_here_[key] = MadeHere{record.created_by, std::move(oid)};
      }
    }
    record.applied = true;
    record.error.clear();
    Log(LogLevel::kInfo, "cluster object applied",
        {{"seq", std::to_string(record.seq)}, {"kind", record.kind}, {"name", record.name}, {"from", record.origin_node}});
  } catch (const std::exception& e) {
    // The statement's own secrets never reach the log or the drift report.
    const std::string error = RedactCredentials(LoggableError(sql, e.what()), {options_.secret_key});
    // Already there, or already gone (a persistent secret survives a restart; a replayed
    // DROP of what is gone): the state is the one wanted. Only when the error names this
    // very object: "does not exist" about something else is a failure.
    const bool about_it = ContainsNoCase(error, record.name);
    const bool settled = about_it && (error.find("already exists") != std::string::npos ||
                                      error.find("does not exist") != std::string::npos ||
                                      error.find("not found") != std::string::npos);
    record.applied = settled;
    record.error = settled ? "" : error;
    if (settled && !key.empty()) {
      std::lock_guard lock(mutex_);
      made_here_.erase(key);  // what is there (or not) is not this record's making
    }
    Log(settled ? LogLevel::kInfo : LogLevel::kWarning,
        settled ? "cluster object already settled here" : "cluster object could not be applied here",
        {{"seq", std::to_string(record.seq)}, {"kind", record.kind}, {"name", record.name},
         {"from", record.origin_node}, {"error", error}});
    if (!settled) throw std::runtime_error(error);
  }
}

int ClusterRegistry::ApplyObjects() {
  if (!store_) return 0;
  // A record's seq is given when its INSERT starts; one that commits after a later one
  // would hide behind applied_seq_, so the recent ones are read by time as well, and the
  // ones already seen are skipped.
  static constexpr const char* kRecentWindow = "10 minutes";
  int64_t from;
  {
    std::lock_guard lock(mutex_);
    from = applied_seq_;
  }
  auto reader = store_->Query(
      std::string("SELECT seq, cluster_id::text AS cluster_id, kind, name, payload, created_by, origin_node, "
                  "origin_instance::text AS origin_instance, created_at FROM ") +
      kSchema + ".objects WHERE cluster_id = " + SqlLiteral(options_.cluster_id) + " AND (seq > " +
      std::to_string(from) + " OR created_at > now() - interval '" + kRecentWindow + "') ORDER BY seq");
  std::vector<ClusterObjectRecord> fresh;
  std::vector<std::string> payloads;
  {
    std::lock_guard lock(mutex_);
    const auto horizon = std::chrono::system_clock::now() - std::chrono::minutes(10) - std::chrono::minutes(1);
    std::erase_if(seen_seqs_, [&](const auto& entry) { return entry.second < horizon; });
    while (true) {
      std::shared_ptr<arrow::RecordBatch> batch;
      const auto status = reader->ReadNext(&batch);
      if (!status.ok()) throw std::runtime_error(status.ToString());
      if (!batch) break;
      for (int64_t i = 0; i < batch->num_rows(); ++i) {
        const Row row(*batch, i);
        ClusterObjectRecord record;
        record.seq = row.Int("seq").value_or(0);
        if (seen_seqs_.contains(record.seq)) continue;
        record.kind = row.Text("kind");
        record.name = row.Text("name");
        record.created_by = row.Text("created_by");
        record.origin_node = row.Text("origin_node");
        record.origin_instance = row.Text("origin_instance");
        if (auto at = row.Time("created_at")) record.created_at = *at;
        seen_seqs_[record.seq] = record.created_at;
        fresh.push_back(std::move(record));
        payloads.push_back(row.Text("payload"));
      }
    }
  }
  int applied = 0;
  std::vector<Retry> new_retries;
  // The objects with a record still to apply here: a later record of the same object waits
  // behind it (applied out of order, a refused CREATE or DROP would leave an earlier body
  // under a later record's name, or a later CREATE would find the earlier object there).
  std::map<std::string, int64_t> waiting;
  {
    std::lock_guard lock(mutex_);
    for (const Retry& retry : retries_) {
      if (!retry.object.empty() && retry.index < objects_.size()) waiting.emplace(retry.object, objects_[retry.index].seq);
    }
  }
  for (std::size_t i = 0; i < fresh.size(); ++i) {
    ClusterObjectRecord& record = fresh[i];
    if (record.origin_instance == runtime_.instance_id) {
      record.applied = true;  // this process ran it
    } else {
      std::string sql;
      std::string object;
      try {
        sql = DecryptClusterPayload(options_.secret_key, payloads[i]);
        const auto replay = ReplayOf(sql);
        if (!replay) {
          sql.clear();  // nothing to try again
          throw std::runtime_error(kNotReplayed);
        }
        if (replay->target) object = ObjectKey(record.kind, *replay->target);
        // A later DROP or CREATE OR REPLACE of the object decides what it is here whatever the
        // earlier records left: the ones still waiting are superseded (so a record that can
        // never apply here, a view over another node's table, holds the name only until its
        // object is dropped or replaced: by its own creator, or by an administrator). Only
        // records of that object (same kind and name), and only its creator's or any when the
        // later record is an administrator's: another user's record never settles someone's.
        if (!object.empty() && (replay->drops || replay->replaces) && waiting.contains(object)) {
          const std::string note = "superseded by record " + std::to_string(record.seq) + " (a later " +
                                   (replay->drops ? "DROP" : "CREATE OR REPLACE") + " of the same object)";
          const bool by_admin = replay->who.role == "admin";
          auto settles = [&](const std::string& retry_object, const std::string& creator) {
            return retry_object == object && (by_admin || creator == record.created_by);
          };
          int64_t still_waits = 0;  // the earliest record of the object left waiting, if any
          auto note_left = [&](int64_t seq) {
            if (still_waits == 0 || seq < still_waits) still_waits = seq;
          };
          for (auto it = new_retries.begin(); it != new_retries.end();) {
            if (!settles(it->object, fresh[it->index].created_by)) {
              if (it->object == object) note_left(fresh[it->index].seq);
              ++it;
              continue;
            }
            fresh[it->index].applied = true;
            fresh[it->index].error = note;
            it = new_retries.erase(it);
          }
          {
            std::lock_guard lock(mutex_);
            for (auto it = retries_.begin(); it != retries_.end();) {
              if (it->index >= objects_.size() || !settles(it->object, objects_[it->index].created_by)) {
                if (it->object == object && it->index < objects_.size()) note_left(objects_[it->index].seq);
                ++it;
                continue;
              }
              if (it->index < objects_.size()) {
                objects_[it->index].applied = true;
                objects_[it->index].error = note;
              }
              it = retries_.erase(it);
            }
          }
          if (still_waits == 0) {
            waiting.erase(object);
          } else {
            waiting[object] = still_waits;
          }
          Log(LogLevel::kInfo, "cluster objects superseded",
              {{"name", record.name}, {"by", std::to_string(record.seq)}, {"kind", record.kind}});
        }
        if (const auto it = waiting.find(object); !object.empty() && it != waiting.end()) {
          record.error = WaitsFor(it->second);
          throw std::runtime_error(record.error);
        }
        ApplyRecord(record, sql);
      } catch (const std::exception& e) {
        if (sql.empty()) {
          record.error = e.what();  // the payload itself: nothing to try again
        } else {
          new_retries.push_back({i, sql, 1, std::chrono::steady_clock::now() + options_.heartbeat, object});
          if (!object.empty()) waiting.emplace(object, record.seq);
        }
      }
      ++applied;
    }
    std::lock_guard lock(mutex_);
    if (record.seq > applied_seq_) applied_seq_ = record.seq;  // on to the next, whatever happened
  }
  {
    std::lock_guard lock(mutex_);
    for (Retry& retry : new_retries) retry.index += objects_.size();  // where its record lands in objects_
    objects_.insert(objects_.end(), fresh.begin(), fresh.end());
    retries_.insert(retries_.end(), new_retries.begin(), new_retries.end());
  }
  // What failed before, again: a view over a table that arrived later, an INSTALL that
  // timed out, the store being slow; the wait between tries doubles up to ten minutes.
  // In seq order; a record waits while an earlier one of the same object is still to apply.
  std::vector<Retry> pending;
  {
    std::lock_guard lock(mutex_);
    pending = retries_;
  }
  std::sort(pending.begin(), pending.end(), [&](const Retry& a, const Retry& b) { return a.index < b.index; });
  std::map<std::string, int64_t> blocked;  // object -> the seq it waits for
  const auto now = std::chrono::steady_clock::now();
  for (Retry& retry : pending) {
    ClusterObjectRecord record;
    {
      std::lock_guard lock(mutex_);
      if (retry.index >= objects_.size()) continue;
      record = objects_[retry.index];
    }
    const auto earlier = retry.object.empty() ? blocked.end() : blocked.find(retry.object);
    if (earlier != blocked.end()) {
      std::lock_guard lock(mutex_);
      if (retry.index < objects_.size()) objects_[retry.index].error = WaitsFor(earlier->second);
      continue;
    }
    if (retry.due > now) {
      if (!retry.object.empty()) blocked.emplace(retry.object, record.seq);
      continue;
    }
    bool done = true;
    try {
      ApplyRecord(record, retry.sql);
    } catch (const std::exception&) {
      done = false;
      if (!retry.object.empty()) blocked.emplace(retry.object, record.seq);
    }
    std::lock_guard lock(mutex_);
    if (retry.index < objects_.size()) objects_[retry.index] = record;
    for (auto it = retries_.begin(); it != retries_.end(); ++it) {
      if (it->index != retry.index) continue;
      if (done) {
        retries_.erase(it);
      } else {
        it->attempts = retry.attempts + 1;
        const auto wait = std::min<std::chrono::milliseconds>(options_.heartbeat * (int64_t{1} << std::min(it->attempts, 10)),
                                                              std::chrono::minutes(10));
        it->due = std::chrono::steady_clock::now() + wait;
      }
      break;
    }
  }
  return applied;
}

void ClusterRegistry::PeerLoop() {
  // One poll of a peer at a time, each on a thread of its own, and a round waits for none
  // of them: a peer that takes long not to answer (down behind a connect timeout, frozen,
  // cut off) holds its own poll and nobody else's. (A round that waited for every poll
  // stood still with a frozen peer, and every other peer aged out of "alive" meanwhile.)
  struct Poll {
    Peer* peer;
    std::shared_ptr<std::atomic<bool>> asking;
    std::thread thread;
  };
  std::vector<Poll> polls;
  // The first round at once, so a node knows its peers soon after it starts.
  do {
    WatchCrl();
    AskRefusedAgain();
    std::vector<Peer*> configured;
    {
      std::lock_guard links(links_mutex_);
      for (auto& peer : links_) {
        if (peer->configured) configured.push_back(peer.get());
      }
    }
    for (Peer* peer : configured) {
      if (stopping_) break;
      const auto last = std::find_if(polls.begin(), polls.end(), [&](const Poll& poll) { return poll.peer == peer; });
      if (last != polls.end()) {
        if (last->asking->load()) continue;
        last->thread.join();
        polls.erase(last);
      }
      auto asking = std::make_shared<std::atomic<bool>>(true);
      polls.push_back(Poll{peer, asking, std::thread([this, peer, asking] {
                             PollPeer(*peer);
                             asking->store(false);
                           })});
    }
  } while (!stopping_ && WaitOrStop(options_.heartbeat));
  for (Poll& poll : polls) poll.thread.join();
}

ClusterRegistry::Peer& ClusterRegistry::Link(const std::string& url, const std::string& node_name) {
  std::lock_guard links(links_mutex_);
  for (auto& peer : links_) {
    if (peer->url == url) {
      if (!node_name.empty()) {
        std::lock_guard lock(mutex_);  // PollPeer writes the name under it
        peer->node_name = node_name;
      }
      return *peer;
    }
  }
  auto peer = std::make_unique<Peer>();
  peer->url = url;
  peer->node_name = node_name;  // nobody else sees this peer yet
  links_.push_back(std::move(peer));
  return *links_.back();
}

std::string ClusterRegistry::PeerName(const Peer& peer) const {
  std::lock_guard lock(mutex_);
  return peer.node_name;
}

chargewire::client::TlsOptions ClusterRegistry::PeerTls(const std::string& node_name, const std::string& url) {
  chargewire::client::TlsOptions tls;
  tls.enabled = true;
  tls.root_certs_file = options_.ca_cert;
  tls.cert_file = options_.cert;
  tls.key_file = options_.key;
  tls.crl_file = options_.crl_file;
  tls.check_server_certificate = [cluster = Lower(options_.cluster_id), names_only = options_.identity_is_cn, node_name](
                                     const std::vector<std::string>& uris, const std::string& common_name) -> std::string {
    std::string node;
    if (names_only) {
      node = common_name;
    } else {
      for (const std::string& uri : uris) {
        const auto parsed = ParseNodeIdentityUri(uri);
        if (!parsed) continue;
        if (Lower(parsed->first) != cluster) return "its certificate is for cluster " + parsed->first + ", not this one";
        node = parsed->second;
        break;
      }
    }
    if (node.empty()) return "its certificate names no node of this cluster";
    if (!node_name.empty() && node != node_name) return "its certificate is for node " + node + ", not " + node_name;
    return {};
  };
  tls.on_server_certificate_refused = [this, node_name, url](const std::string& why) {
    bool changed = false;
    {
      std::lock_guard lock(refused_mutex_);
      std::string& kept = refused_[node_name.empty() ? url : node_name];
      changed = kept != why;
      kept = why;
    }
    if (changed) {
      Log(LogLevel::kWarning, "cluster: a node's certificate is refused; it takes no work until it is accepted",
          {{"node", node_name}, {"url", url}, {"error", why}});
    }
  };
  return tls;
}

std::string ClusterRegistry::RefusedWhy(const std::string& node_name, const std::string& url) const {
  std::lock_guard lock(refused_mutex_);
  for (const std::string* key : {&node_name, &url}) {
    if (key->empty()) continue;
    if (auto found = refused_.find(*key); found != refused_.end()) return found->second;
  }
  return {};
}

void ClusterRegistry::WatchCrl() {
  if (options_.crl_file.empty() || !options_.tls) return;
  std::string state;
  {
    std::error_code ec;
    const std::filesystem::path file = PathFromUtf8(options_.crl_file);
    const auto size = std::filesystem::file_size(file, ec);
    const auto time = std::filesystem::last_write_time(file, ec);
    std::ifstream in(file, std::ios::binary);
    const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    state = std::to_string(static_cast<uint64_t>(size)) + ":" + std::to_string(static_cast<int64_t>(time.time_since_epoch().count())) + ":" +
            std::to_string(std::hash<std::string>{}(content));
  }
  if (crl_state_.empty()) {
    crl_state_ = state;
    return;
  }
  if (state == crl_state_) return;
  crl_state_ = state;
  tls_generation_.fetch_add(1);
  {
    std::lock_guard links(links_mutex_);
    for (auto& peer : links_) {
      std::lock_guard lock(peer->clients_mutex);
      peer->clients.clear();
    }
  }
  {
    std::lock_guard lock(refused_mutex_);
    refused_.clear();
  }
  Log(LogLevel::kInfo, "cluster: cluster_crl_file changed; links to the nodes are made again with it",
      {{"cluster_crl_file", options_.crl_file}});
}

void ClusterRegistry::AskRefusedAgain() {
  std::vector<std::pair<std::string, std::string>> asked;  // node, url
  {
    std::lock_guard lock(refused_mutex_);
    if (refused_.empty()) return;
  }
  for (const ClusterMember& member : Members()) {
    if (member.source == "self" || member.url.empty()) continue;
    if (!RefusedWhy(member.node_name, member.url).empty()) asked.emplace_back(member.node_name, member.url);
  }
  for (const auto& [node, url] : asked) {
    if (stopping_) return;
    const auto address = ParsePeerUrl(url);
    if (!address || !address->tls) continue;
    const bool v6 = address->host.find(':') != std::string::npos;
    const std::string discovery =
        "https://" + (v6 ? "[" + address->host + "]" : address->host) + ":" + std::to_string(address->port) + "/chargewire";
    try {
      chargewire::client::GetJson(discovery, PeerTls(node, url), options_.peer_timeout);
    } catch (const chargewire::client::Error& e) {
      if (e.code() == "server_certificate_refused") continue;
    } catch (const std::exception&) {
    }
    // Its certificate was accepted (whatever else the request met): a member again.
    std::lock_guard lock(refused_mutex_);
    if (refused_.erase(node) + refused_.erase(url) > 0) {
      Log(LogLevel::kInfo, "cluster: a node's certificate is accepted again", {{"node", node}, {"url", url}});
    }
  }
}

std::unique_ptr<chargewire::client::Client> ClusterRegistry::NewPeerClient(const std::string& url, const std::string& node_name) {
  const auto address = ParsePeerUrl(url);
  if (!address) throw std::runtime_error("not a URL");
  chargewire::client::ConnectOptions connect;
  connect.host = address->host;
  connect.port = address->port;
  connect.connect_timeout = options_.peer_timeout;
  connect.user_agent = "hardcharger-cluster/" + options_.hardcharger_version;
  if (address->tls) connect.tls = PeerTls(node_name, url);
  auto client = std::make_unique<chargewire::client::Client>(connect);
  // Signing in is a request like any other: not waited for past three peer timeouts.
  client->SetWaitCheck(kWaitTurn, [limit = options_.peer_timeout * 3](std::chrono::milliseconds waited) {
    return waited >= limit ? "no answer for " + std::to_string(waited.count() / 1000) + " seconds" : std::string();
  });
  if (options_.tls) {
    client->SignInWithClientCertificate();
  } else {
    client->SetAccessToken(options_.mint_token ? options_.mint_token() : std::string());
  }
  return client;
}

void ClusterRegistry::LetGo(Peer& peer, const std::string& session_id) {
  if (session_id.empty()) return;
  std::size_t dropped = 0;
  {
    std::lock_guard lock(peer.abandoned_mutex);
    peer.abandoned.push_back({session_id, std::chrono::steady_clock::now()});
    if (peer.abandoned.size() > kAbandonedKept) {
      dropped = peer.abandoned.size() - kAbandonedKept;
      peer.abandoned.erase(peer.abandoned.begin(), peer.abandoned.begin() + static_cast<std::ptrdiff_t>(dropped));
    }
  }
  abandoned_sessions_ += 1 - static_cast<int64_t>(dropped);
  if (dropped > 0) {
    Log(LogLevel::kWarning, "cluster: too many sessions let go of on a node that keeps going silent; the oldest are left to idle out there",
        {{"url", peer.url}, {"sessions", std::to_string(dropped)}});
  }
}

void ClusterRegistry::EndAbandonedLoop() {
  // A turn every heartbeat: a node heard from again is asked within one. Nothing at all
  // while no session is waiting, which is nearly always.
  while (WaitOrStop(options_.heartbeat)) {
    if (abandoned_sessions_.load() == 0) continue;
    try {
      EndAbandoned();
    } catch (const std::exception& e) {
      Log(LogLevel::kWarning, "cluster: could not look after the sessions let go of on silent nodes", {{"error", e.what()}});
    }
  }
}

void ClusterRegistry::EndAbandoned() {
  struct Waiting {
    Peer* peer;
    std::string url, node_name;
  };
  std::vector<Waiting> waiting;
  {
    std::lock_guard links(links_mutex_);
    for (auto& peer : links_) {
      {
        std::lock_guard lock(peer->abandoned_mutex);
        if (peer->abandoned.empty()) continue;
      }
      std::lock_guard lock(mutex_);  // PollPeer writes the name under it
      waiting.push_back({peer.get(), peer->url, peer->node_name});
    }
  }
  if (waiting.empty()) return;
  const std::vector<ClusterMember> members = Members();
  for (const Waiting& item : waiting) {
    if (stopping_) return;
    Peer& peer = *item.peer;
    // The node's row: by the URL this node reaches it at, else by its name (a peer of the
    // static list that the store lists under the URL it advertises).
    const ClusterMember* member = nullptr;
    for (const ClusterMember& m : members) {
      if (m.source != "self" && m.url == item.url) member = &m;
    }
    for (const ClusterMember& m : members) {
      if (member == nullptr && m.source != "self" && !item.node_name.empty() && m.node_name == item.node_name) member = &m;
    }
    const std::string node = member != nullptr && !member->node_name.empty() ? member->node_name : item.node_name;
    const auto now = std::chrono::steady_clock::now();
    std::vector<std::string> to_end;
    std::size_t forgotten = 0;
    {
      std::lock_guard lock(peer.abandoned_mutex);
      const bool held_off = now < peer.end_not_before;
      std::erase_if(peer.abandoned, [&](const Peer::Abandoned& session) {
        switch (WhatOfAbandonedSession(member, now - session.at)) {
          case AbandonedSession::kForget:
            ++forgotten;
            return true;
          case AbandonedSession::kEnd:
            if (!held_off) to_end.push_back(session.session_id);
            return false;
          case AbandonedSession::kWait:
            return false;
        }
        return false;
      });
      if (peer.abandoned.empty()) {
        peer.end_not_before = {};
        peer.end_error.clear();
      }
    }
    if (forgotten > 0) {
      abandoned_sessions_ -= static_cast<int64_t>(forgotten);
      Log(LogLevel::kInfo, "cluster: a node left with sessions this node had let go of on it; nothing is left to end",
          {{"node", node}, {"url", item.url}, {"sessions", std::to_string(forgotten)}});
    }
    if (to_end.empty()) continue;
    // On a connection of its own, and not waited for past a peer timeout: the node answered
    // its heartbeat a moment ago, and one that is silent again is asked again later.
    auto done = [&](const std::string& session_id) {
      std::lock_guard lock(peer.abandoned_mutex);
      abandoned_sessions_ -= static_cast<int64_t>(
          std::erase_if(peer.abandoned, [&](const Peer::Abandoned& session) { return session.session_id == session_id; }));
      peer.end_error.clear();
    };
    std::string error;
    try {
      auto client = NewPeerClient(item.url, node);
      client->SetWaitCheck(kWaitTurn, [this, limit = options_.peer_timeout](std::chrono::milliseconds waited) {
        if (stopping_) return std::string("this node is stopping");
        return waited >= limit ? "no answer for " + std::to_string(waited.count() / 1000) + " seconds" : std::string();
      });
      for (const std::string& session_id : to_end) {
        if (stopping_) return;
        try {
          client->EndSession(session_id);
        } catch (const chargewire::client::Error& e) {
          // An answer that refuses (the session is another principal's now, the token is
          // not taken) is the node's last word on it; no answer is not, nor is one that
          // says to come back later.
          const bool refused = e.status() >= 400 && e.status() < 500 && e.status() != 408 && e.status() != 429;
          if (!refused) throw;
          done(session_id);
          Log(LogLevel::kWarning, "cluster: a node refused to end a session this node had let go of on it",
              {{"node", node}, {"url", item.url}, {"session_id", session_id}, {"error", e.code() + ": " + e.detail()}});
          continue;
        }
        done(session_id);
        Log(LogLevel::kInfo, "cluster: a session let go of while a node was silent was ended on it",
            {{"node", node}, {"url", item.url}, {"session_id", session_id}});
      }
    } catch (const chargewire::client::Error& e) {
      error = e.code() + ": " + e.detail();
    } catch (const std::exception& e) {
      error = e.what();
    }
    if (error.empty()) continue;
    bool changed;
    {
      std::lock_guard lock(peer.abandoned_mutex);
      changed = peer.end_error != error;
      peer.end_error = error;
      peer.end_not_before = std::chrono::steady_clock::now() + 5 * options_.heartbeat;
    }
    if (changed) {
      Log(LogLevel::kWarning, "cluster: a node did not end the sessions this node had let go of on it; it is asked again",
          {{"node", node}, {"url", item.url}, {"error", error}});
    }
  }
}

std::shared_ptr<arrow::Table> ClusterRegistry::RunOn(Peer& peer, PeerLink& link, const std::string& sql,
                                                     std::chrono::milliseconds timeout) {
  // The caller holds link.use.
  for (int attempt = 0;; ++attempt) {
    // A link kept from an earlier call may be stale (its session idled out on the node,
    // the node restarted): remade once, and the statement tried again on the new one.
    const bool kept = link.session != nullptr;
    try {
    if (!link.client || link.generation != tls_generation_.load()) {
      link.session.reset();
      link.client = NewPeerClient(peer.url, PeerName(peer));
      link.generation = tls_generation_.load();
    }
    // The node ends the statement at its timeout; a node that says nothing for a peer
    // timeout longer is not there to end anything (it froze, or the way to it is cut), and
    // a call that waited on would hold the link, and the round of polls it is part of.
    const auto no_answer = (timeout.count() > 0 ? timeout : options_.peer_timeout * 2) + options_.peer_timeout;
    // Nor is anything waited for once this node stops: Stop() joins the polls, and a poll of a
    // node that froze held a stopping node up to a handshake and three peer timeouts.
    link.client->SetWaitCheck(kWaitTurn, [this, no_answer](std::chrono::milliseconds waited) {
      if (stopping_) return std::string("this node is stopping");
      return waited >= no_answer ? "no answer for " + std::to_string(waited.count() / 1000) + " seconds" : std::string();
    });
    if (!link.session) {
      link.session = link.client->CreateSession();
      chargewire::client::StatementOptions setup;
      setup.query_tag = kInternalQueryTag;
      setup.timeout_ms = static_cast<int64_t>(options_.peer_timeout.count()) * 2;
      link.session->Execute(kPeerSessionSetup, setup);
    }
    chargewire::client::StatementOptions statement;
    statement.query_tag = kInternalQueryTag;
    statement.result_partitions = 1;
    statement.timeout_ms = timeout.count() > 0 ? static_cast<int64_t>(timeout.count()) : static_cast<int64_t>(options_.peer_timeout.count()) * 2;
    auto result = link.session->Execute(sql, statement);
    if (!result.HasRows()) return arrow::Table::MakeEmpty(arrow::schema({})).ValueOrDie();
    return result.reader->ToTable();
    } catch (const chargewire::client::Error& e) {
      // The link is remade; a statement's own error (a bad SQL, a session the node
      // doesn't have) keeps it.
      const bool stale = e.IsTransport() || e.status() == 401 || e.code() == "session_not_found" ||
                         e.code() == "session_ended";
      if (stale) {
        // A node that said nothing for the whole wait is not a stale link: asked again on a
        // new one it would be waited for as long again, with the link held all the while.
        // Nor is it asked to end the session it has for this link, which would be waited
        // for too: the session is let go of here, and ended on the node when the node is
        // heard from again (LetGo).
        const bool silent = e.code() == "client_wait_abandoned";
        if (silent && link.session) {
          LetGo(peer, link.session->id());
          link.session->Abandon();
        }
        link.session.reset();
        link.client.reset();
        if (kept && attempt == 0 && !silent) continue;
      }
      throw std::runtime_error(e.code() + ": " + e.detail());
    } catch (const std::exception&) {
      link.session.reset();
      link.client.reset();
      throw;
    }
  }
}

std::shared_ptr<arrow::Table> ClusterRegistry::AskOver(Peer& peer, const std::string& sql, std::chrono::milliseconds timeout) {
  // Over the link kept for questions; when another question is on it for longer than a
  // moment (an administrator's cluster-wide statement may take a minute, a node that froze
  // is waited for three peer timeouts), over a link made for this one. No question waits for
  // another's answer: a cancel sent to every node, or a stage's question to its coordinator,
  // is not held by whatever else this node is asking.
  std::unique_lock use(peer.asks.use, kLinkWait);
  if (use) return RunOn(peer, peer.asks, sql, timeout);
  PeerLink own;
  return RunOn(peer, own, sql, timeout);
}

void ClusterRegistry::PollPeer(Peer& peer) {
  auto fail = [&](const std::string& why) {
    std::lock_guard lock(mutex_);
    const bool changed = peer.error != why;
    peer.error = why;
    // A peer that answered before and stops: its last row stays, aging, until it answers
    // again; Members() reports the age and the error.
    if (changed) Log(LogLevel::kWarning, "cluster: a peer did not answer", {{"peer", peer.url}, {"error", why}});
  };
  // Over the member endpoint (kMemberPath), which the peer answers on an I/O thread: the poll
  // never waits behind the statements that fill the peer's engine threads. A peer without it
  // (404: an older version) is polled over SQL, and asked for the endpoint again now and then.
  std::optional<ClusterMember> answered;
  const auto address = ParsePeerUrl(peer.url);
  if (address) {
    const auto now = std::chrono::steady_clock::now();
    bool ask = true;
    {
      std::lock_guard lock(mutex_);
      ask = !peer.no_member_endpoint_at || now - *peer.no_member_endpoint_at >= kMemberEndpointAgain;
    }
    if (ask) {
      try {
        const auto reply = PeerControl(PeerName(peer), peer.url, address->tls ? kMemberPath : kDevelopmentMemberPath);
        const int status = reply.status;
        if (status == 200) {
          answered = MemberFromJson(boost::json::parse(reply.body));
          std::lock_guard lock(mutex_);
          peer.no_member_endpoint_at.reset();
        } else if (status == 404) {
          bool first = false;
          {
            std::lock_guard lock(mutex_);
            first = !peer.no_member_endpoint_at;
            peer.no_member_endpoint_at = now;
          }
          if (first) Log(LogLevel::kInfo, "cluster: a peer has no member endpoint", {{"peer", peer.url}, {"polled", "over SQL"}});
        } else {
          fail(status < 0 ? reply.body : "the peer's member endpoint answered HTTP " + std::to_string(status));
          return;
        }
      } catch (const chargewire::client::Error& e) {
        fail(e.code() + ": " + e.detail());
        return;
      } catch (const std::exception& e) {
        fail(e.what());
        return;
      }
    }
  }
  if (!answered) {
    std::shared_ptr<arrow::Table> table;
    {
      std::lock_guard use(peer.polls.use);
      try {
        table = RunOn(peer, peer.polls, "SELECT * FROM hardcharger_cluster_members() WHERE this_node");
      } catch (const std::exception& e) {
        fail(e.what());
        return;
      }
    }
    if (table->num_rows() != 1) {
      fail("the peer answered with " + std::to_string(table->num_rows()) + " rows for itself");
      return;
    }
    auto batch = table->CombineChunksToBatch().ValueOrDie();
    answered = MemberFromRow(Row(*batch, 0));
  }
  ClusterMember row = std::move(*answered);
  if (row.cluster_id != Lower(options_.cluster_id)) {
    fail("the peer is in cluster " + row.cluster_id + ", not this one");
    return;
  }
  std::lock_guard lock(mutex_);
  const bool was_down = !peer.error.empty() || !peer.row;
  peer.node_name = row.node_name;
  peer.row = std::move(row);
  peer.heard_at = std::chrono::steady_clock::now();
  peer.error.clear();
  if (was_down) {
    Log(LogLevel::kInfo, "cluster: peer answers", {{"peer", peer.url}, {"node", peer.row->node_name}});
  }
}

std::vector<NodeAnswer> ClusterRegistry::Ask(const std::string& sql, bool include_self, std::chrono::milliseconds timeout) {
  std::vector<NodeAnswer> answers;
  for (const ClusterMember& member : Members()) {
    const bool self = member.source == "self";
    if (self && !include_self) continue;
    if (!self && !Alive(member)) continue;
    if (member.url.empty()) continue;
    answers.push_back(NamedAnswer(member.node_name, member.url));
  }
  std::vector<std::thread> workers;
  workers.reserve(answers.size());
  for (NodeAnswer& answer : answers) {
    workers.emplace_back([this, &answer, &sql, timeout] {
      Peer& peer = Link(answer.url, answer.node_name);
      try {
        answer.table = AskOver(peer, sql, timeout);
      } catch (const std::exception& e) {
        answer.error = e.what();
        Log(LogLevel::kWarning, "cluster: a node did not answer a cluster-wide statement",
            {{"node", answer.node_name}, {"url", answer.url}, {"error", answer.error}});
      }
    });
  }
  for (auto& worker : workers) worker.join();
  return answers;
}

NodeAnswer ClusterRegistry::AskNode(const std::string& node, const std::string& sql, std::chrono::milliseconds timeout) {
  for (const ClusterMember& member : Members()) {
    if (member.node_name != node || member.url.empty() || (member.source != "self" && !Alive(member))) continue;
    NodeAnswer answer = NamedAnswer(member.node_name, member.url);
    Peer& peer = Link(answer.url, answer.node_name);
    try {
      answer.table = AskOver(peer, sql, timeout);
    } catch (const std::exception& e) {
      answer.error = e.what();
    }
    return answer;
  }
  return NamedAnswer(node, "", "node " + node + " is not a live member of the cluster");
}

struct ClusterRegistry::ClientLease {
  Peer& peer;
  std::unique_ptr<chargewire::client::Client> client;
  std::unique_ptr<chargewire::client::Session> session;
  // Each lease owns a fresh peer session, even when its transport is reused.
  // CancelRunning uses an independent control connection and is thread-safe.
  std::optional<std::stop_callback<std::function<void()>>> cancellation;
  std::shared_ptr<LeaseWatch> watch;
  uint64_t generation = 0;                                // the TLS generation its client was made at
  const std::atomic<uint64_t>* current_generation = nullptr;
  void FollowCancellation(std::stop_token stop) {
    if (!stop.stop_possible()) return;
    if (watch) {
      std::lock_guard lock(watch->mutex);
      watch->stop = stop;
    }
    cancellation.emplace(stop, [this] { session->CancelRunning(); });
    if (stop.stop_requested()) throw Error(ErrorCode::kStatementCancelled, "fragment cancelled", "57014");
  }
  static auto Progress(std::weak_ptr<ClientLease> lease, std::stop_token stop,
                       const NodeProgress& report, const std::string& node) {
    return [lease, stop, report, node](const chargewire::client::StatementDocument& doc) {
      // The cancel can arrive between the pre-submit check and receipt of the
      // statement ID. Retry on the existing progress channel once the ID exists.
      if (stop.stop_requested() && !doc.Terminal()) {
        if (auto active = lease.lock()) active->session->CancelRunning();
      }
      report(node, doc.document);
    };
  }
  ~ClientLease() {
    cancellation.reset();  // join any control request before closing or recycling the connection
    if (watch) watch->closing = true;
    if (session) {
      try {
        session->Close();  // bounded; its connection goes back to the client
      } catch (...) {
      }
    }
    if (client) client->SetWaitCheck(std::chrono::milliseconds(0), nullptr);
    std::lock_guard lock(peer.clients_mutex);
    const bool current = current_generation == nullptr || current_generation->load() == generation;
    if (client && current && peer.clients.size() < kPooledClients) peer.clients.push_back(std::move(client));
  }
};

bool ClusterRegistry::Answers(const Peer& peer) const {
  const auto address = ParsePeerUrl(peer.url);
  if (!address) return false;
  chargewire::client::TlsOptions tls;
  if (address->tls) tls = const_cast<ClusterRegistry*>(this)->PeerTls(PeerName(peer), peer.url);
  const bool v6 = address->host.find(':') != std::string::npos;
  const std::string url = std::string(address->tls ? "https://" : "http://") + (v6 ? "[" + address->host + "]" : address->host) +
                          ":" + std::to_string(address->port) + "/chargewire";
  try {
    // The discovery document, on a connection of its own: whatever the status, the node
    // took a request and answered it.
    chargewire::client::GetJson(url, tls, options_.peer_timeout);
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

std::chrono::milliseconds ClusterRegistry::SilentFor(Peer& peer, bool probe) {
  using clock = std::chrono::steady_clock;
  if (probe) {
    std::unique_lock asking(peer.probing, std::try_to_lock);
    if (asking) {
      const auto began = clock::now();
      bool due = false;
      {
        std::lock_guard lock(peer.probe_mutex);
        due = began - peer.probed_at >= kProbeEvery;
        if (due) {
          if (began - peer.probed_at > kProbeStale) peer.silent_since.reset();
          peer.probed_at = began;
        }
      }
      if (due) {
        const bool answers = Answers(peer);
        bool changed = false;
        {
          std::lock_guard lock(peer.probe_mutex);
          changed = answers == peer.silent_since.has_value();
          if (answers) {
            peer.silent_since.reset();
          } else if (!peer.silent_since) {
            peer.silent_since = began;
          }
        }
        if (changed && !answers) {
          Log(LogLevel::kWarning, "cluster: a node that is waited for does not answer on its cluster port", {{"url", peer.url}});
        } else if (changed) {
          Log(LogLevel::kInfo, "cluster: a node that is waited for answers on its cluster port again", {{"url", peer.url}});
        }
      }
    }
  }
  const auto now = clock::now();
  std::lock_guard lock(peer.probe_mutex);
  if (!peer.silent_since || now - peer.probed_at > kProbeStale) return std::chrono::milliseconds(0);
  return std::chrono::duration_cast<std::chrono::milliseconds>(now - *peer.silent_since);
}

std::string ClusterRegistry::WhyStopWaiting(Peer& peer, const std::string& node, LeaseWatch& watch,
                                            std::chrono::milliseconds waited) {
  // A node that stops waits for no peer: what its links still wait for (a session closed as its
  // lease goes, at exit) is given up within a turn, whether or not the peer would answer.
  if (stopping_) return "this node is stopping";
  const bool closing = watch.closing.load();
  if (!closing && watch.abandoned->load()) return "the rows of node " + node + " are not waited for any more";
  if (!closing) {
    std::lock_guard lock(watch.mutex);
    if (watch.stop.stop_possible() && watch.stop.stop_requested()) {
      // The node is told to cancel on a connection of its own (FollowCancellation), which
      // ends this call the usual way when the node is there; past that, it is not waited for.
      const auto now = std::chrono::steady_clock::now();
      if (!watch.stop_seen) watch.stop_seen = now;
      if (now - *watch.stop_seen >= kCancelGrace) return "the statement was cancelled, and node " + node + " did not end its part";
    }
  }
  const std::chrono::milliseconds silent = SilentFor(peer, waited >= kProbeAfter);
  if (silent >= options_.node_timeout) {
    return "node " + node + " has not answered on its cluster port for " +
           std::to_string(std::chrono::duration_cast<std::chrono::seconds>(silent).count()) +
           " seconds (it stopped, froze or cannot be reached)";
  }
  return {};
}

std::shared_ptr<ClusterRegistry::ClientLease> ClusterRegistry::Lease(const std::string& node_name, const std::string& url,
                                                                      const std::string& token) {
  const auto address = ParsePeerUrl(url);
  if (!address) throw std::runtime_error("not a cluster URL: " + url);
  Peer& peer = Link(url, node_name);
  // A node refused its certificate gets no work, and no user's token (it is asked again apart: AskRefusedAgain).
  if (const std::string why = RefusedWhy(node_name, url); !why.empty()) {
    throw chargewire::client::Error(0, "server_certificate_refused", "node " + node_name + " was refused: " + why);
  }
  auto lease = std::shared_ptr<ClientLease>(new ClientLease{peer, nullptr, nullptr, std::nullopt, nullptr, tls_generation_.load(), &tls_generation_});
  {
    std::lock_guard lock(peer.clients_mutex);
    if (!peer.clients.empty()) {
      lease->client = std::move(peer.clients.back());
      peer.clients.pop_back();
    }
  }
  if (!lease->client) {
    chargewire::client::ConnectOptions connect;
    connect.host = address->host;
    connect.port = address->port;
    connect.connect_timeout = options_.peer_timeout;
    connect.user_agent = "hardcharger-fragment/" + options_.hardcharger_version;
    if (address->tls) connect.tls = PeerTls(node_name, url);
    lease->client = std::make_unique<chargewire::client::Client>(connect);
    Log(LogLevel::kInfo, "cluster: link opened", {{"node", node_name}, {"url", url}});
  }
  lease->client->SetAccessToken(token);
  // Every call of the lease waits for the node only as long as the node is there
  // (WhyStopWaiting): asked on the waiting thread, a turn at a time.
  lease->watch = std::make_shared<LeaseWatch>();
  lease->client->SetWaitCheck(kWaitTurn, [this, &peer, node_name, watch = lease->watch](std::chrono::milliseconds waited) {
    return WhyStopWaiting(peer, node_name, *watch, waited);
  });
  return lease;
}

std::vector<NodeStream> ClusterRegistry::AskAsStreams(const std::string& token, const InternalStatement& query,
                                                      const std::vector<std::string>& nodes, int partitions, NodeProgress progress,
                                                      const std::string& stage, const std::vector<std::string>& unavailable) {
  std::vector<NodeStream> streams;
  const std::vector<ClusterMember> members = Members();
  if (nodes.empty()) {
    // Every live node, this one included.
    for (const ClusterMember& member : members) {
      if (member.source != "self" && !Alive(member)) continue;
      if (member.url.empty()) continue;
      streams.push_back(NamedStream(member.node_name, member.url));
    }
  }
  for (const std::string& node : nodes) {
    const auto member = std::find_if(members.begin(), members.end(), [&](const ClusterMember& m) {
      return m.node_name == node && !m.url.empty() && (m.source == "self" || Alive(m));
    });
    NodeStream stream = NamedStream(node, member != members.end() ? member->url : std::string());
    if (member == members.end() || std::find(unavailable.begin(), unavailable.end(), node) != unavailable.end()) stream.error = "node " + node + " is not a live member of the cluster";
    streams.push_back(std::move(stream));
  }
  std::vector<std::thread> workers;
  workers.reserve(streams.size());
  const auto sql = LoggableSql(query.sql, kInternalSqlLimit);
  const auto parameters = InternalParameters(query);
  for (NodeStream& stream : streams) {
    stream.sql = sql;
    stream.parameters = parameters;
    if (!stream.error.empty()) continue;
    workers.emplace_back([this, &stream, &query, &token, partitions, progress, &stage] {
      try {
        auto lease = Lease(stream.node_name, stream.url, token);
        lease->session = lease->client->CreateSession();
        chargewire::client::StatementOptions statement;
        statement.query_tag = kInternalQueryTag;
        statement.result_partitions = partitions;
        lease->session->Execute(FragmentSessionSetup(query), statement);
        test_hooks::TagStage(statement.query_tag, stage);
        statement.parameters = query.parameters;
        lease->FollowCancellation(query.cancellation);
        if (progress) statement.on_progress = ClientLease::Progress(lease, query.cancellation, progress, stream.node_name);
        auto result = lease->session->Execute(query.sql, statement);
        stream.statement_id = result.statement_id;
        stream.reader = result.reader;
        stream.abandon = lease->watch->abandoned;
        stream.hold = lease;
      } catch (const chargewire::client::Error& e) {
        stream.error = e.code() + ": " + e.detail();
      } catch (const std::exception& e) {
        stream.error = e.what();
      }
    });
  }
  for (auto& worker : workers) worker.join();
  return streams;
}

std::shared_ptr<arrow::RecordBatch> ClusterRegistry::AskOnStream(const NodeStream& stream, const InternalStatement& query) {
  // A NodeStream's hold is the lease AskAsStreams made for it.
  const auto lease = std::static_pointer_cast<ClientLease>(stream.hold);
  if (!lease || !lease->session) throw std::runtime_error("node " + stream.node_name + ": no session to ask on");
  chargewire::client::StatementOptions statement;
  statement.query_tag = kInternalQueryTag;
  statement.parameters = query.parameters;
  auto result = lease->session->Execute(query.sql, statement);
  if (!result.reader) return nullptr;
  std::shared_ptr<arrow::RecordBatch> first;
  while (auto batch = result.reader->Next()) {
    if (!first && batch->num_rows() > 0) first = std::move(batch);
  }
  return first;
}

std::vector<HeldStatement> ClusterRegistry::HoldAs(const std::string& token, const InternalStatement& query,
                                                   const std::vector<std::string>& nodes, const std::string& serve_as_prefix,
                                                   int64_t first_partition, NodeProgress progress) {
  std::vector<HeldStatement> held;
  const std::vector<ClusterMember> members = Members();
  for (const std::string& node : nodes) {
    const auto member = std::find_if(members.begin(), members.end(), [&](const ClusterMember& m) {
      return m.node_name == node && !m.url.empty() && (m.source == "self" || Alive(m));
    });
    HeldStatement one = NamedHeld(node, member != members.end() ? member->url : std::string(),
                                  member != members.end() ? member->client_url : std::string());
    if (member == members.end()) {
      one.error = "node " + node + " is not a live member of the cluster";
    } else if (one.client_url.empty()) {
      one.error = "node " + node + " has no cluster_client_url";
    }
    held.push_back(std::move(one));
  }
  std::vector<std::thread> workers;
  workers.reserve(held.size());
  const auto sql = LoggableSql(query.sql, kInternalSqlLimit);
  const auto parameters = InternalParameters(query);
  for (std::size_t i = 0; i < held.size(); ++i) {
    HeldStatement& one = held[i];
    one.sql = sql;
    one.parameters = parameters;
    if (!one.error.empty()) continue;
    const int64_t partition = first_partition + static_cast<int64_t>(i);
    workers.emplace_back([this, &one, &query, &token, &serve_as_prefix, partition, progress] {
      try {
        auto lease = Lease(one.node_name, one.url, token);
        lease->session = lease->client->CreateSession();
        chargewire::client::StatementOptions setup;
        setup.query_tag = kInternalQueryTag;
        setup.result_partitions = 1;
        lease->session->Execute(FragmentSessionSetup(query), setup);
        chargewire::client::StatementOptions statement;
        statement.query_tag = kInternalQueryTag;
        statement.result_partitions = 1;
        statement.retain_result = true;
        statement.serve_as = serve_as_prefix + "/" + std::to_string(partition);
        // Answered as soon as the node has taken it (or within a second, with its outcome
        // so far): a share that fails at once fails the hold, not the client's read.
        statement.parameters = query.parameters;
        lease->FollowCancellation(query.cancellation);
        auto document = lease->session->Submit(query.sql, /*wait_s=*/1, statement);
        if (document.state == "failed" || document.state == "cancelled") {
          one.error = document.error ? document.error->code() + ": " + document.error->detail() : "the node's share " + document.state;
          return;
        }
        if (query.cancellation.stop_possible()) {
          lease->cancellation.emplace(query.cancellation, [session = lease->session.get(), id = document.statement_id] {
            try {
              session->CancelStatement(id);
            } catch (const std::exception&) {}
          });
        }
        one.statement_id = document.statement_id;
        one.hold = lease;
        if (progress) {
          one.progress = lease->session->WatchProgress(one.statement_id,
              [progress, node = one.node_name](const auto& doc) { progress(node, doc.document); });
        }
      } catch (const chargewire::client::Error& e) {
        one.error = e.code() + ": " + e.detail();
      } catch (const std::exception& e) {
        one.error = e.what();
      }
    });
  }
  for (auto& worker : workers) worker.join();
  return held;
}

RemoteRun::~RemoteRun() {
  Cancel();
  if (thread_.joinable()) {
    if (thread_.get_id() == std::this_thread::get_id()) {
      thread_.detach();
    } else {
      thread_.join();
    }
  }
}

bool RemoteRun::WaitFor(std::chrono::milliseconds timeout) {
  std::unique_lock lock(mutex_);
  return changed_.wait_for(lock, timeout, [this] { return done_; });
}

bool RemoteRun::done() const {
  std::lock_guard lock(mutex_);
  return done_;
}

void RemoteRun::Cancel() {
  std::function<void()> cancel;
  {
    std::lock_guard lock(mutex_);
    if (done_ || cancelled_) return;
    cancelled_ = true;
    cancel = cancel_;
  }
  if (cancel) {
    try {
      cancel();
    } catch (const std::exception&) {
    }
  }
}

std::shared_ptr<RemoteRun> ClusterRegistry::StartAs(const std::string& token, const InternalStatement& query, const std::string& node,
                                                    const std::string& setup, int64_t max_answer_bytes) {
  auto run = std::make_shared<RemoteRun>();
  run->answer_.node_name = node;
  run->answer_.sql = LoggableSql(query.sql, kInternalSqlLimit);
  run->answer_.parameters = InternalParameters(query);
  const std::vector<ClusterMember> members = Members();
  const auto member = std::find_if(members.begin(), members.end(), [&](const ClusterMember& m) {
    return m.node_name == node && !m.url.empty() && (m.source == "self" || Alive(m));
  });
  if (member == members.end()) {
    run->answer_.error = "node " + node + " is not a live member of the cluster";
    run->done_ = true;
    return run;
  }
  // The thread holds the run weakly: the run's owner joins it, and a run let go cancels.
  RemoteRun* raw = run.get();
  run->thread_ = std::thread([this, raw, token, query, url = member->url, setup, max_answer_bytes] {
    NodeAnswer answer;
    answer.node_name = raw->answer_.node_name;
    const auto began = std::chrono::steady_clock::now();
    try {
      auto lease = Lease(answer.node_name, url, token);
      lease->session = lease->client->CreateSession();
      {
        std::lock_guard lock(raw->mutex_);
        if (raw->cancelled_) throw std::runtime_error("cancelled");
        raw->lease_ = lease;
        raw->cancel_ = [lease] { lease->session->CancelRunning(); };
      }
      chargewire::client::StatementOptions options;
      options.query_tag = kInternalQueryTag;
      options.result_partitions = 1;
      lease->session->Execute(FragmentSessionSetup(query) + (setup.empty() ? "" : "; " + setup),
                              options);
      {
        std::lock_guard lock(raw->mutex_);  // a cancel that came during the setup
        if (raw->cancelled_) throw std::runtime_error("cancelled");
      }
      options.parameters = query.parameters;
      auto result = lease->session->Execute(query.sql, options);
      if (!result.HasRows()) {
        answer.table = arrow::Table::MakeEmpty(arrow::schema({})).ValueOrDie();
      } else if (max_answer_bytes <= 0) {
        answer.table = result.reader->ToTable();
      } else {
        std::vector<std::shared_ptr<arrow::RecordBatch>> batches;
        int64_t bytes = 0;
        for (;;) {
          std::shared_ptr<arrow::RecordBatch> batch = result.reader->Next();
          if (!batch) break;
          bytes += arrow::util::TotalBufferSize(*batch);
          if (bytes > max_answer_bytes) {
            result.reader->Close();  // the node cancels the statement
            throw std::runtime_error("the answer is over " + std::to_string(max_answer_bytes) + " bytes");
          }
          batches.push_back(std::move(batch));
        }
        auto table = arrow::Table::FromRecordBatches(result.reader->schema(), batches);
        if (!table.ok()) throw std::runtime_error(table.status().message());
        answer.table = *table;
      }
    } catch (const chargewire::client::Error& e) {
      answer.error = e.code() + ": " + e.detail();
    } catch (const std::exception& e) {
      answer.error = e.what();
    }
    answer.duration_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    std::lock_guard lock(raw->mutex_);
    answer.sql = std::move(raw->answer_.sql);
    answer.parameters = std::move(raw->answer_.parameters);
    raw->answer_ = std::move(answer);
    raw->done_ = true;
    raw->cancel_ = nullptr;
    raw->lease_.reset();
    raw->changed_.notify_all();
  });
  return run;
}

std::vector<NodeAnswer> ClusterRegistry::AskAs(const std::string& token, const InternalStatement& query, bool include_self,
                                               const std::function<void(const std::vector<NodeAnswer>&)>& started,
                                               const std::vector<std::string>& nodes, int partitions, NodeProgress progress, int64_t timeout_ms, bool fragment_setup,
                                               const std::string& stage) {
  std::vector<NodeAnswer> answers;
  const std::vector<ClusterMember> members = Members();
  if (nodes.empty()) {
    for (const ClusterMember& member : members) {
      const bool self = member.source == "self";
      if (self && !include_self) continue;
      if (!self && !Alive(member)) continue;
      if (member.url.empty()) continue;
      answers.push_back(NamedAnswer(member.node_name, member.url));
    }
  } else {
    for (const std::string& node : nodes) {
      const auto member = std::find_if(members.begin(), members.end(), [&](const ClusterMember& m) {
        return m.node_name == node && !m.url.empty() && (m.source == "self" || Alive(m));
      });
      NodeAnswer answer = NamedAnswer(node, member != members.end() ? member->url : std::string());
      if (member == members.end()) answer.error = "node " + node + " is not a live member of the cluster";
      answers.push_back(std::move(answer));
    }
  }
  // Every node receives the same statement. Redact it once even when the
  // worker SQL includes the complete snapshot's list of file names.
  const auto sql = LoggableSql(query.sql, kInternalSqlLimit);
  const auto parameters = InternalParameters(query);
  for (auto& answer : answers) {
    answer.sql = sql;
    answer.parameters = parameters;
  }
  if (started) started(answers);
  std::stop_source siblings(std::nostopstate);
  std::optional<std::stop_callback<std::function<void()>>> follow;
  std::stop_token stop = query.cancellation;
  if (!stage.empty()) {
    // A member can disappear before dispatch. Nothing should wait for its share.
    if (std::any_of(answers.begin(), answers.end(), [](const NodeAnswer& part) { return !part.error.empty(); })) {
      for (auto& part : answers) {
        if (part.error.empty()) part.error = "fragment cancelled before dispatch";
      }
      return answers;
    }
    siblings = std::stop_source{};
    follow.emplace(stop, [&siblings] { siblings.request_stop(); });
    stop = siblings.get_token();
  }
  std::vector<std::thread> workers;
  workers.reserve(answers.size());
  for (NodeAnswer& answer : answers) {
    if (!answer.error.empty()) continue;
    workers.emplace_back([this, &answer, &query, &token, partitions, progress, timeout_ms, fragment_setup, &stage, &siblings, stop] {
      const auto began = std::chrono::steady_clock::now();
      std::shared_ptr<ClientLease> lease;
      try {
        // A client kept from an earlier call, with its connections, or a new one; given
        // back after, whatever happened (a connection that failed is gone from it anyway).
        if (stop.stop_requested()) throw Error(ErrorCode::kStatementCancelled, "fragment cancelled", "57014");
        lease = Lease(answer.node_name, answer.url, token);
        lease->session = lease->client->CreateSession();
        chargewire::client::StatementOptions statement;
        statement.query_tag = kInternalQueryTag;
        // An end-stage claim performs its cancellation and cleanup while
        // opening the session. It needs no SQL execution or user queue slot.
        if (query.sql.empty()) return;
        if (timeout_ms > 0) statement.timeout_ms = timeout_ms;
        statement.result_partitions = partitions;
        // A fragment is the end of the line: the node runs it, never distributes it again.
        lease->session->Execute(fragment_setup ? FragmentSessionSetup(query) : "SET hardcharger.distribution = 'off'", statement);
        test_hooks::TagStage(statement.query_tag, stage);
        statement.parameters = query.parameters;
        lease->FollowCancellation(stop);
        if (progress) statement.on_progress = ClientLease::Progress(lease, stop, progress, answer.node_name);
        auto result = lease->session->Execute(query.sql, statement);
        answer.statement_id = result.statement_id;
        answer.table = result.HasRows() ? result.reader->ToTable() : arrow::Table::MakeEmpty(arrow::schema({})).ValueOrDie();
        if (!result.HasRows() && result.document) answer.rows_affected = result.document->rows_affected;
      } catch (const chargewire::client::Error& e) {
        answer.error = e.code() + ": " + e.detail();
      } catch (const std::exception& e) {
        answer.error = e.what();
      }
      if (!answer.error.empty()) {
        if (lease) lease->cancellation.reset();
        answer.stopped_siblings = siblings.request_stop();
      }
      answer.duration_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    });
  }
  for (auto& worker : workers) worker.join();
  return answers;
}

// ---- Sign-in on the cluster port ----

ClusterAuthenticator::ClusterAuthenticator(std::string cluster_id, std::string administrator,
                                           std::shared_ptr<chargewire::Authenticator> inner, bool node_certificates,
                                           bool names_only)
    : cluster_id_(Lower(std::move(cluster_id))),
      administrator_(std::move(administrator)),
      inner_(std::move(inner)),
      node_certificates_(node_certificates),
      names_only_(names_only) {}

chargewire::Principal ClusterAuthenticator::AuthenticatePassword(std::string_view username, std::string_view password) {
  return inner_->AuthenticatePassword(username, password);
}

chargewire::Principal ClusterAuthenticator::ExchangeToken(std::string_view subject_token) {
  return inner_->ExchangeToken(subject_token);
}

chargewire::Principal ClusterAuthenticator::AuthenticateCertificate(std::string_view identity,
                                                                    const chargewire::ClientCertificate& certificate) {
  std::optional<std::pair<std::string, std::string>> node;
  if (names_only_) {
    if (identity.empty() || identity.find('/') != std::string_view::npos || identity.find(' ') != std::string_view::npos) {
      throw Error(ErrorCode::kUnknownCertificateIdentity,
                  "the cluster port takes node certificates only: the certificate's CN '" + std::string(identity) +
                      "' is not a node's name");
    }
    node = std::make_pair(cluster_id_, std::string(identity));
  } else {
    node = ParseNodeIdentityUri(identity);
    if (!node) {
      throw Error(ErrorCode::kUnknownCertificateIdentity,
                  "the cluster port takes node certificates only: the certificate's URI identity '" +
                      std::string(identity) + "' is not hardcharger://<cluster_id>/<node name>");
    }
    if (node->first != cluster_id_) {
      throw Error(ErrorCode::kUnknownCertificateIdentity,
                  "the node certificate is for cluster " + node->first + ", not this cluster (" + cluster_id_ + ")");
    }
  }
  Log(LogLevel::kInfo, "a cluster node signed in",
      {{"node", node->second}, {"certificate_subject", certificate.subject},
       {"certificate_thumbprint", certificate.thumbprint}});
  chargewire::Principal principal;
  principal.name = administrator_;
  principal.role = "admin";
  principal.auth_method = "client_certificate";
  principal.claims["cluster_node"] = node->second;
  return principal;
}

boost::json::array ClusterAuthenticator::GrantTypes() {
  boost::json::array grants = inner_->GrantTypes();
  bool has = false;
  for (const auto& grant : grants) has = has || (grant.is_string() && grant.as_string() == "client_certificate");
  if (node_certificates_ && !has) grants.push_back("client_certificate");
  return grants;
}

}  // namespace hardcharger
