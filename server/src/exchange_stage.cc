#include "exchange_stage.hpp"

#include <arrow/api.h>
#include <boost/json.hpp>
#include <openssl/crypto.h>
#include <openssl/rand.h>

#include <algorithm>
#include <charconv>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <stop_token>
#include <future>
#include <limits>
#include <cctype>
#include <functional>
#include <set>
#include <thread>

#include <duckdb.hpp>
#include <duckdb/main/capi_v2/capi_v2_internal.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/storage/buffer_manager.hpp>

#include "chargewire/errors.hpp"
#include "cluster.hpp"
#include "duckdb_sql.hpp"
#include "engine.hpp"
#include "exchange_operators.hpp"
#include "logging.hpp"
#include "runtime.hpp"
#include "redact.hpp"
#include "version.hpp"

namespace hardcharger {

namespace dd = duckdb;
namespace json = boost::json;
using chargewire::Error;
using chargewire::ErrorCode;

namespace {

std::string Hex(const std::string& bytes) {
  static const char* digits = "0123456789abcdef";
  std::string out;
  for (unsigned char c : bytes) {
    out.push_back(digits[c >> 4]);
    out.push_back(digits[c & 15]);
  }
  return out;
}

std::string Unhex(const std::string& text) {
  std::string out;
  auto value = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  };
  if (text.size() % 2) return {};
  for (size_t i = 0; i < text.size(); i += 2) {
    const int hi = value(text[i]), lo = value(text[i + 1]);
    if (hi < 0 || lo < 0) return {};
    out.push_back(static_cast<char>(hi * 16 + lo));
  }
  return out;
}

std::string Random(size_t bytes) {
  std::string out(bytes, '\0');
  RAND_bytes(reinterpret_cast<unsigned char*>(out.data()), static_cast<int>(bytes));
  return out;
}

std::string MacInput(const std::string& principal, const std::string& payload) {
  return "hc-exchange-stage\n" + principal + "\n" + payload;
}

dd::ClientContext& ContextOf(duckdb_v2_connection_handle connection) {
  return *dd::capiv2::Convert(connection)->context;
}

std::string Lower(std::string s) {
  for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string Trim(const std::string& s) {
  const auto b = s.find_first_not_of(" \t\n\"");
  if (b == std::string::npos) return {};
  const auto e = s.find_last_not_of(" \t\n\"");
  return s.substr(b, e - b + 1);
}

// One exchange of a placed plan, as a stage's claim carries it.
struct ExchangePayload {
  uint32_t number = 0;
  uint32_t partitions = 0;
  bool broadcast = false;
  std::vector<std::string> from;  // the nodes whose tasks feed it
  std::vector<uint64_t> keys;     // on the feeding side
  std::vector<std::string> types, names;
  uint64_t filter = 0;  // the sink's runtime filter of the keys it sends, in bytes (PlanExchange::filter_bytes)

  json::object ToJson() const {
    json::object o;
    o["n"] = number;
    if (filter) o["f"] = filter;
    o["partitions"] = partitions;
    o["broadcast"] = broadcast;
    json::array f, k;
    for (auto& x : from) f.emplace_back(x);
    for (auto x : keys) k.emplace_back(x);
    o["from"] = f;
    o["keys"] = k;
    // A claim travels in a request's headers: each distinct type once, and the columns as one text each.
    std::vector<std::string> distinct;
    std::string of, nm;
    for (size_t i = 0; i < types.size(); ++i) {
      auto at = std::find(distinct.begin(), distinct.end(), types[i]);
      if (at == distinct.end()) at = distinct.insert(distinct.end(), types[i]);
      of += (i ? "," : "") + std::to_string(at - distinct.begin());
      if (names[i].find(',') != std::string::npos) throw std::runtime_error("an exchange column's name has a comma");
      nm += (i ? "," : "") + names[i];
    }
    std::string t;
    for (size_t i = 0; i < distinct.size(); ++i) t += (i ? "," : "") + distinct[i];
    o["types"] = t;
    o["of"] = of;
    o["names"] = nm;
    return o;
  }
  static ExchangePayload Parse(const json::object& o) {
    ExchangePayload e;
    e.number = o.at("n").to_number<uint32_t>();
    e.partitions = o.at("partitions").to_number<uint32_t>();
    e.broadcast = o.at("broadcast").as_bool();
    e.from = json::value_to<std::vector<std::string>>(o.at("from"));
    e.keys = json::value_to<std::vector<uint64_t>>(o.at("keys"));
    if (auto* filter = o.if_contains("f")) e.filter = filter->to_number<uint64_t>();
    const auto split = [](const std::string& text) {
      std::vector<std::string> parts;
      size_t from = 0;
      while (true) {
        const auto comma = text.find(',', from);
        parts.push_back(text.substr(from, comma == std::string::npos ? std::string::npos : comma - from));
        if (comma == std::string::npos) break;
        from = comma + 1;
      }
      return parts;
    };
    const auto distinct = split(json::value_to<std::string>(o.at("types")));
    for (const auto& index : split(json::value_to<std::string>(o.at("of")))) {
      size_t at = 0;
      const auto [end, error] = std::from_chars(index.data(), index.data() + index.size(), at);
      if (error != std::errc() || end != index.data() + index.size() || at >= distinct.size())
        throw std::runtime_error("incomplete stage claim");
      e.types.push_back(distinct[at]);
    }
    e.names = split(json::value_to<std::string>(o.at("names")));
    if (e.partitions == 0 || e.from.empty() || e.types.empty() || e.types.size() != e.names.size())
      throw std::runtime_error("incomplete stage claim");
    for (auto key : e.keys)
      if (key >= e.types.size()) throw std::runtime_error("incomplete stage claim");
    if (e.filter && (e.broadcast || e.keys.empty() || e.filter > (64ull << 20) || (e.filter & (e.filter - 1)) != 0))
      throw std::runtime_error("incomplete stage claim");
    return e;
  }
};

// The stage's spec, as the claim carries it.
struct StagePayload {
  std::string statement, role;
  std::string coordinator;  // the node that runs the statement (its stages' lease ends when it is gone)
  std::vector<std::string> nodes, endpoints;
  std::string secret;
  uint32_t partitions = 0;
  std::vector<uint64_t> keys;
  std::vector<std::string> types, names;
  // object_store mode: the statement's prefix in cluster_exchange_location, this session's task and attempt
  // (produce) or consumer number (consume), and how many of each the stage has. Empty prefix: direct mode.
  std::string prefix;
  uint32_t task = 0, attempt = 0, consumer = 0, tasks = 0, consumers = 0;
  // A stage of a placed plan (role "s<stage id>"): the exchanges it reads and the one it feeds, and the
  // statement's roles that have a session on every node (`roles`) or on the coordinator alone (`own`): a node
  // lets go of the statement when all of its own have ended.
  bool plan = false;
  std::vector<std::string> roles, own;
  std::vector<ExchangePayload> in;
  std::optional<ExchangePayload> out;
  std::string why;  // role "end": why the statement's stages are let go ("": it is over)

  std::string Serialize() const {
    json::object o;
    if (plan) {
      json::array r, w, i;
      for (auto& x : roles) r.emplace_back(x);
      for (auto& x : own) w.emplace_back(x);
      for (auto& x : in) i.emplace_back(x.ToJson());
      json::object stage{{"roles", r}, {"own", w}, {"in", i}};
      if (out) stage["out"] = out->ToJson();
      if (!why.empty()) stage["why"] = why;
      o["plan"] = std::move(stage);
    }
    if (plan && !prefix.empty()) {
      o["object"] = json::object{{"prefix", prefix}};
    } else if (!prefix.empty()) {
      o["object"] = json::object{{"prefix", prefix}, {"task", task}, {"attempt", attempt}, {"consumer", consumer},
                                 {"tasks", tasks}, {"consumers", consumers}};
    }
    o["s"] = statement;
    o["role"] = role;
    if (!coordinator.empty()) o["c"] = coordinator;
    json::array n, e, k, t, nm;
    for (auto& x : nodes) n.emplace_back(x);
    for (auto& x : endpoints) e.emplace_back(x);
    for (auto x : keys) k.emplace_back(x);
    for (auto& x : types) t.emplace_back(x);
    for (auto& x : names) nm.emplace_back(x);
    o["nodes"] = n;
    o["endpoints"] = e;
    o["secret"] = Hex(secret);
    o["partitions"] = partitions;
    o["keys"] = k;
    o["types"] = t;
    o["names"] = nm;
    return json::serialize(o);
  }
  static StagePayload Parse(const std::string& text) {
    const json::object o = json::parse(text).as_object();
    StagePayload p;
    p.statement = json::value_to<std::string>(o.at("s"));
    p.role = json::value_to<std::string>(o.at("role"));
    if (o.contains("c")) p.coordinator = json::value_to<std::string>(o.at("c"));
    p.nodes = json::value_to<std::vector<std::string>>(o.at("nodes"));
    p.endpoints = json::value_to<std::vector<std::string>>(o.at("endpoints"));
    p.secret = Unhex(json::value_to<std::string>(o.at("secret")));
    if (auto* stage = o.if_contains("plan")) {
      const auto& x = stage->as_object();
      p.plan = true;
      p.roles = json::value_to<std::vector<std::string>>(x.at("roles"));
      p.own = json::value_to<std::vector<std::string>>(x.at("own"));
      for (const auto& e : x.at("in").as_array()) p.in.push_back(ExchangePayload::Parse(e.as_object()));
      if (auto* fed = x.if_contains("out")) p.out = ExchangePayload::Parse(fed->as_object());
      if (auto* why = x.if_contains("why")) p.why = json::value_to<std::string>(*why);
      if (auto* object = o.if_contains("object")) {
        // Exchanges through object storage: the statement's prefix; each node's task and consumer number is
        // its place among the nodes.
        p.prefix = json::value_to<std::string>(object->as_object().at("prefix"));
        if (exchange::StatementPrefixCreated(p.prefix) == 0) throw std::runtime_error("incomplete object stage claim");
      }
      if (p.statement.empty() || p.nodes.empty() || p.nodes.size() != p.endpoints.size() || p.secret.size() < 16 ||
          p.coordinator.empty() || p.role.empty() || (p.role != "end" && p.in.empty() && !p.out))
        throw std::runtime_error("incomplete stage claim");
      return p;
    }
    p.partitions = static_cast<uint32_t>(o.at("partitions").to_number<uint64_t>());
    p.keys = json::value_to<std::vector<uint64_t>>(o.at("keys"));
    p.types = json::value_to<std::vector<std::string>>(o.at("types"));
    p.names = json::value_to<std::vector<std::string>>(o.at("names"));
    if (auto* object = o.if_contains("object")) {
      const auto& x = object->as_object();
      p.prefix = json::value_to<std::string>(x.at("prefix"));
      p.task = x.at("task").to_number<uint32_t>();
      p.attempt = x.at("attempt").to_number<uint32_t>();
      p.consumer = x.at("consumer").to_number<uint32_t>();
      p.tasks = x.at("tasks").to_number<uint32_t>();
      p.consumers = x.at("consumers").to_number<uint32_t>();
      if (exchange::StatementPrefixCreated(p.prefix) == 0 || p.tasks == 0 || p.consumers == 0 || p.task >= p.tasks ||
          p.consumer >= p.consumers)
        throw std::runtime_error("incomplete object stage claim");
    }
    if (p.statement.empty() || p.nodes.empty() || p.secret.size() < 16 || p.partitions == 0 || p.keys.empty() ||
        (p.role != "produce" && p.role != "consume"))
      throw std::runtime_error("incomplete stage claim");
    return p;
  }
};

// `producer` with {task} and {tasks} replaced (object_store mode's producing tasks).
std::string ForTask(std::string sql, uint32_t task, uint32_t tasks) {
  for (size_t at; (at = sql.find("{tasks}")) != std::string::npos;) sql.replace(at, 7, std::to_string(tasks));
  for (size_t at; (at = sql.find("{task}")) != std::string::npos;) sql.replace(at, 6, std::to_string(task));
  return sql;
}

// The consumers' rows, each with the name of the node that answered first.
std::shared_ptr<arrow::RecordBatch> Assemble(const std::vector<NodeAnswer>& consumed, const std::string& statement) {
  std::vector<std::shared_ptr<arrow::Table>> tables;
  for (const auto& a : consumed) {
    if (!a.table) continue;
    arrow::StringBuilder node;
    for (int64_t i = 0; i < a.table->num_rows(); ++i) (void)node.Append(a.node_name);
    auto column = std::make_shared<arrow::ChunkedArray>(node.Finish().ValueOrDie());
    tables.push_back(a.table->AddColumn(0, arrow::field("node", arrow::utf8()), column).ValueOrDie());
  }
  if (tables.empty()) throw Error(ErrorCode::kExecutionError, "exchange " + statement + ": no node answered");
  auto all = arrow::ConcatenateTables(tables).ValueOrDie();
  return all->CombineChunksToBatch().ValueOrDie();
}

}  // namespace

ExchangeService::ExchangeService(Runtime& runtime, exchange::NetworkOptions options)
    : runtime_(runtime), network_(std::make_unique<exchange::ExchangeNetwork>(std::move(options))) {}

ExchangeService::~ExchangeService() { Stop(); }

void ExchangeService::Start() {
  network_->Start();
  StartReaper();
}

void ExchangeService::StartReaper() {
  std::lock_guard lock(reaper_mutex_);
  if (reaper_.joinable()) return;
  reaper_stop_ = false;
  reaper_ = std::thread([this] {
    std::unique_lock lock(reaper_mutex_);
    while (!reaper_stop_) {
      reaper_wake_.wait_for(lock, std::chrono::seconds(1), [this] { return reaper_stop_; });
      if (reaper_stop_) break;
      lock.unlock();
      try {
        ReleaseExpired();
      } catch (const std::exception& e) {
        Log(LogLevel::kWarning, "exchange: releasing expired stages failed", {{"error", e.what()}});
      }
      try {
        EndSessionsOfLostCoordinators();
      } catch (const std::exception& e) {
        Log(LogLevel::kWarning, "ending the sessions of lost nodes failed", {{"error", e.what()}});
      }
      lock.lock();
    }
  });
}

std::chrono::milliseconds ExchangeService::lease() const {
  return std::chrono::milliseconds(std::max<int64_t>(runtime_.config.cluster_node_timeout_seconds, 1) * 2000);
}

size_t ExchangeService::stage_count() {
  std::lock_guard<std::mutex> lock(mutex_);
  return stages_.size();
}

void ExchangeService::ReleaseExpired() {
  const auto now = std::chrono::steady_clock::now();
  const auto lease_time = lease();
  std::vector<std::pair<std::string, std::vector<exchange::ExchangeKey>>> release;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = stages_.begin(); it != stages_.end();) {
      Stage& stage = it->second;
      // A coordinator that is no live member any more will neither open the other role nor close the open
      // ones (its sessions here wait for their idle timeout): the lease runs from when it was first seen gone.
      if (!stage.coordinator.empty() && runtime_.cluster && stage.coordinator != runtime_.cluster->options().node_name) {
        bool alive = false;
        for (const auto& m : runtime_.cluster->Members())
          if (m.node_name == stage.coordinator && runtime_.cluster->Alive(m)) alive = true;
        if (alive) stage.coordinator_gone_since.reset();
        else if (!stage.coordinator_gone_since) stage.coordinator_gone_since = now;
      }
      // A placed plan's stage may sit idle between its producers' end and its consumer's start for as long
      // as the result takes to come to it; the node that runs the statement lets go of it at the statement's
      // end, and the rule below does when that node is gone. Past a quarter of an hour it is forgotten work.
      const auto idle_limit = stage.plan ? std::max<std::chrono::milliseconds>(lease_time, std::chrono::minutes(15)) : lease_time;
      const bool idle = stage.open == 0 && now - stage.idle_since >= idle_limit;
      const bool orphaned = stage.coordinator_gone_since && now - *stage.coordinator_gone_since >= lease_time / 2;
      if (idle || orphaned) {
        release.emplace_back(it->first, it->second.keys);
        expired_[it->first] = now;
        it = stages_.erase(it);
      } else {
        ++it;
      }
    }
    std::erase_if(expired_, [&](const auto& item) { return now - item.second > std::chrono::minutes(10); });
    // A statement's coordinator withdraws its posted specs when it ends; these outlived any statement.
    std::erase_if(posted_, [&](const auto& item) { return now - item.second.at > std::chrono::hours(6); });
  }
  for (const auto& [statement, keys] : release) {
    ++released_by_lease_;
    Log(LogLevel::kWarning, "exchange: a stage outlived its lease and was let go",
        {{"statement", statement}, {"lease_ms", std::to_string(lease_time.count())}});
    Release(statement, keys);
  }
}

void ExchangeService::EndSessionsOfLostCoordinators() {
  if (!runtime_.cluster) return;
  const std::string self = runtime_.cluster->options().node_name;
  // Session id -> the coordinator it names ("node/instance"), for sessions another node opened here.
  std::vector<std::pair<std::string, std::string>> opened;
  std::map<std::string, std::pair<std::string, std::string>> coordinators;  // key -> (node, instance)
  runtime_.sessions.ForEach([&](Session& session) {
    if (session.killed()) return;
    const auto* claim = session.principal().claims.if_contains(kCoordinatorClaim);
    if (!claim || !claim->is_object()) return;
    const auto* node = claim->as_object().if_contains("node");
    const auto* instance = claim->as_object().if_contains("instance");
    if (!node || !node->is_string() || node->as_string() == self) return;
    std::string n(node->as_string());
    std::string i = instance && instance->is_string() ? std::string(instance->as_string()) : std::string();
    const std::string key = n + "/" + i;
    coordinators.emplace(key, std::make_pair(n, i));
    opened.emplace_back(session.id(), key);
  });
  const auto now = std::chrono::steady_clock::now();
  std::erase_if(lost_coordinators_, [&](const auto& item) { return !coordinators.contains(item.first); });
  if (coordinators.empty()) return;
  const auto members = runtime_.cluster->Members();
  std::set<std::string> ending;
  for (const auto& [key, who] : coordinators) {
    bool alive = false;
    for (const auto& m : members) {
      // The same process: a node started again under the same name never reads what its last process opened.
      if (m.node_name == who.first && runtime_.cluster->Alive(m) &&
          (who.second.empty() || m.instance_id.empty() || m.instance_id == who.second))
        alive = true;
    }
    if (alive) {
      lost_coordinators_.erase(key);
      continue;
    }
    const auto since = lost_coordinators_.emplace(key, now).first->second;
    if (now - since >= lease() / 2) ending.insert(key);
  }
  for (const auto& [id, key] : opened) {
    if (!ending.contains(key)) continue;
    const std::string node = coordinators.at(key).first;
    const Error why = Error::SessionEnded(
        chargewire::reason::kKilled, "this session's work was for node " + node + ", which is no longer in the cluster");
    if (EndSessionForServer(runtime_, id, why)) {
      ++sessions_ended_by_lease_;
      Log(LogLevel::kWarning, "a lost node's session here was ended",
          {{"session_id", id}, {"coordinator", node}, {"lease_ms", std::to_string(lease().count())}});
    }
  }
}

void ExchangeService::Release(const std::string& statement, const std::vector<exchange::ExchangeKey>& keys) {
  std::set<std::string> filters;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto found = filter_ids_.find(statement); found != filter_ids_.end()) {
      filters = std::move(found->second);
      filter_ids_.erase(found);
    }
  }
  for (const auto& id : filters) runtime_.stages.Remove(id);
  for (auto& key : keys) {
    if (node_) node_->Release(key);
    if (database_) exchange::UnregisterSink(*static_cast<dd::DatabaseInstance*>(database_), key);
  }
  network_->Unregister(statement);
}

void ExchangeService::Stop() {
  {
    std::lock_guard lock(reaper_mutex_);
    reaper_stop_ = true;
  }
  reaper_wake_.notify_all();
  if (reaper_.joinable() && reaper_.get_id() != std::this_thread::get_id()) reaper_.join();
  {
    std::lock_guard<std::mutex> lock(sweeper_mutex_);
    stopping_ = true;
  }
  sweeper_wake_.notify_all();
  if (sweeper_.joinable()) sweeper_.join();
  network_->Stop();
  if (database_) exchange::DetachExchange(*static_cast<dd::DatabaseInstance*>(database_));
  database_ = nullptr;
  node_.reset();
}

exchange::ExchangeNode* ExchangeService::node() { return node_.get(); }

json::object ExchangeService::SignStage(const std::string& principal_name, const std::string& payload) const {
  json::object claim;
  claim["p"] = payload;
  claim["mac"] = Hex(exchange::HmacSha256(runtime_.cluster->options().secret_key, MacInput(principal_name, payload)));
  return claim;
}

namespace {
std::string SpecHash(const std::string& key, const std::string& payload) {
  return Hex(exchange::HmacSha256(key, "hc-exchange-stage-spec\n" + payload));
}
std::string SpecMacInput(const std::string& hash, const std::string& coordinator) { return "spec:" + hash + "@" + coordinator; }
}  // namespace

json::object ExchangeService::SignOrPostStage(const std::string& principal_name, const std::string& statement,
                                              const std::string& payload) {
  if (payload.size() <= kInlineStageSpecBytes) return SignStage(principal_name, payload);
  const std::string& key = runtime_.cluster->options().secret_key;
  const std::string hash = SpecHash(key, payload);
  const std::string self = runtime_.cluster->options().node_name;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    posted_[hash] = {statement, payload, std::chrono::steady_clock::now()};
  }
  ++specs_posted_;
  json::object claim;
  claim["h"] = hash;
  claim["bytes"] = payload.size();
  claim["c"] = self;
  claim["mac"] = Hex(exchange::HmacSha256(key, MacInput(principal_name, SpecMacInput(hash, self))));
  return claim;
}

void ExchangeService::WithdrawSpecs(const std::string& statement) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::erase_if(posted_, [&](const auto& item) { return item.second.statement == statement; });
}

std::string ExchangeService::PostedSpec(const std::string& hash, bool node_caller) {
  if (!node_caller) {
    throw Error(ErrorCode::kPermissionDenied, "hardcharger_exchange_stage_spec() is internal: only the cluster's nodes call it", "42501");
  }
  std::lock_guard<std::mutex> lock(mutex_);
  auto found = posted_.find(hash);
  if (found == posted_.end()) throw Error(ErrorCode::kSqlError, "no stage spec " + hash + " is posted here (its statement ended)", "42704");
  return found->second.payload;
}

std::string ExchangeService::SpecOf(const json::object& claim, const std::string& principal_name) {
  const std::string& key = runtime_.cluster->options().secret_key;
  if (const auto* inline_payload = claim.if_contains("p")) {
    const std::string payload = json::value_to<std::string>(*inline_payload);
    const std::string mac = Unhex(json::value_to<std::string>(claim.at("mac")));
    const std::string expected = exchange::HmacSha256(key, MacInput(principal_name, payload));
    if (mac.size() != expected.size() || CRYPTO_memcmp(mac.data(), expected.data(), expected.size()) != 0)
      throw std::runtime_error("its credential does not verify");
    return payload;
  }
  const std::string hash = json::value_to<std::string>(claim.at("h"));
  const std::string coordinator = json::value_to<std::string>(claim.at("c"));
  const std::string mac = Unhex(json::value_to<std::string>(claim.at("mac")));
  const std::string expected = exchange::HmacSha256(key, MacInput(principal_name, SpecMacInput(hash, coordinator)));
  if (mac.size() != expected.size() || CRYPTO_memcmp(mac.data(), expected.data(), expected.size()) != 0)
    throw std::runtime_error("its credential does not verify");
  std::string payload;
  if (coordinator == runtime_.cluster->options().node_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto found = posted_.find(hash);
    if (found == posted_.end()) throw std::runtime_error("its spec is no longer posted (its statement ended)");
    payload = found->second.payload;
  } else {
    // A worker may be opening while the coordinator occupies its sole general
    // statement slot. The spec is authenticated node control traffic on the I/O path.
    // Older claims carried their spec as one Arrow STRING cell (a signed 32-bit
    // byte offset). New claims carry its exact size in the signed session token.
    const auto* size = claim.if_contains("bytes");
    constexpr uint64_t max_string_bytes = std::numeric_limits<int32_t>::max();
    const uint64_t bytes = size ? json::value_to<uint64_t>(*size) : max_string_bytes;
    if (bytes == 0 || bytes > max_string_bytes) throw std::runtime_error("invalid posted stage spec size");
    payload = runtime_.cluster->StageSpec(coordinator, hash, bytes);
  }
  // Keyed with the cluster's secret: no node that lacks it could have made a spec that matches.
  const std::string got = SpecHash(key, payload);
  if (got.size() != hash.size() || CRYPTO_memcmp(got.data(), hash.data(), hash.size()) != 0)
    throw std::runtime_error("its spec does not match the hash its claim carries");
  return payload;
}

std::vector<std::string> ExchangeService::Endpoints(const std::vector<std::string>& nodes) {
  // A node's endpoint holds for the life of its process: asked again when a node is new or was started again.
  std::map<std::string, std::string> instances, urls;
  for (const auto& m : runtime_.cluster->Members()) {
    if (!m.node_name.empty() && (m.source == "self" || runtime_.cluster->Alive(m))) {
      instances[m.node_name] = m.instance_id;
      urls[m.node_name] = m.url;
    }
  }
  bool ask = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& node : nodes) {
      auto known = endpoints_.find(node);
      auto now = instances.find(node);
      if (known == endpoints_.end() || now == instances.end() || now->second.empty() || known->second.first != now->second) ask = true;
    }
  }
  if (ask) {
    // One statement asks at a time, and the others that want to know wait for its answers
    // instead of asking after it: a node that does not answer (it froze a moment ago and has
    // not missed its heartbeats yet) is waited for once by all of them, not once by each in
    // turn. Whoever still lacks an endpoint then plans without exchanges, and the next
    // statement asks again.
    std::unique_lock<std::mutex> lock(mutex_);
    if (asking_endpoints_) {
      endpoints_asked_.wait(lock, [this] { return !asking_endpoints_; });
    } else {
      asking_endpoints_ = true;
      lock.unlock();
      std::map<std::string, std::string> answered;
      try {
        // Placement and retry can ask while the coordinator owns its last general SQL
        // slot. Address discovery must remain independent of that queue on every node.
        std::map<std::string, std::future<std::optional<std::string>>> requests;
        for (const auto& node : nodes) {
          if (node == runtime_.cluster->options().node_name) {
            answered[node] = runtime_.config.cluster_exchange_mode == "object_store" ? "" : network_->endpoint();
          } else if (auto url = urls.find(node); url != urls.end()) {
            requests.emplace(node, std::async(std::launch::async, [this, node, url = url->second] {
              return runtime_.cluster->ExchangeAddress(node, url);
            }));
          }
        }
        for (auto& [node, request] : requests) {
          if (auto endpoint = request.get()) answered[node] = std::move(*endpoint);
        }
      } catch (...) {
        lock.lock();
        asking_endpoints_ = false;
        endpoints_asked_.notify_all();
        throw;
      }
      lock.lock();
      for (const auto& [node, endpoint] : answered) {
        auto instance = instances.find(node);
        endpoints_[node] = {instance == instances.end() ? std::string() : instance->second, endpoint};
      }
      asking_endpoints_ = false;
      endpoints_asked_.notify_all();
    }
  }
  std::vector<std::string> out;
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& node : nodes) {
    auto known = endpoints_.find(node);
    out.push_back(known == endpoints_.end() ? std::string() : known->second.second);
  }
  return out;
}

namespace {
constexpr std::string_view kObjectPlanStatement = "xpo-";
}  // namespace

bool ExchangeService::IsObjectPlanStatement(const std::string& statement) {
  return statement.starts_with(kObjectPlanStatement);
}

std::string ExchangeService::PlanStatementFor(const std::vector<std::string>& nodes) {
  // Rows go from node to node over the exchange connections: every node must take them, and (auto) be reached.
  // Otherwise, where the nodes share a location, through object storage.
  const std::string mode = runtime_.config.cluster_exchange_mode;
  if (nodes.size() < 2) return "";
  const auto through_objects = [&](const std::string& why) -> std::string {
    std::shared_ptr<exchange::ObjectStore> store;
    try {
      store = object_store();
    } catch (const std::exception& e) {
      Log(LogLevel::kDebug, "exchange: a statement's stages send their rows to the asking node only",
          {{"why", why}, {"error", e.what()}});
      return "";
    }
    if (!store) return "";
    return std::string(kObjectPlanStatement) + Hex(Random(8));
  };
  if (mode == "object_store") return through_objects("cluster_exchange_mode is object_store");
  std::vector<std::string> endpoints;
  try {
    endpoints = Endpoints(nodes);
  } catch (const std::exception& e) {
    Log(LogLevel::kDebug, "exchange: the nodes' endpoints could not be asked for", {{"error", e.what()}});
    return "";
  }
  for (size_t i = 0; i < endpoints.size(); ++i)
    if (endpoints[i].empty()) return mode == "auto" ? through_objects("node " + nodes[i] + " has no exchange endpoint") : "";
  if (mode == "auto") {
    if (const auto unreachable = ProbeReach(nodes, endpoints); !unreachable.empty())
      return through_objects("node " + unreachable + " can't be reached on its exchange port");
  }
  return "xp-" + Hex(Random(8));
}

PlanClaims ExchangeService::SignPlan(const std::string& principal_name, const std::string& statement,
                                     const std::vector<std::string>& nodes, const std::vector<PlanStage>& stages) {
  const std::string self = runtime_.cluster->options().node_name;
  StagePayload base;
  base.plan = true;
  base.statement = statement;
  base.secret = Random(32);
  base.coordinator = self;
  base.nodes = nodes;
  const bool objects = IsObjectPlanStatement(statement);
  PlanClaims out;
  if (objects) {
    // Nothing connects node to node: every task writes its rows under the statement's prefix.
    out.store = object_store();
    if (!out.store)
      throw Error(ErrorCode::kExecutionError, "exchange: cluster_exchange_location is not set on node " + self);
    base.endpoints = std::vector<std::string>(nodes.size());
    base.prefix = out.prefix = exchange::NewStatementPrefix();
  } else {
    base.endpoints = Endpoints(nodes);
    for (size_t i = 0; i < nodes.size(); ++i) {
      if (base.endpoints[i].empty())
        throw Error(ErrorCode::kExecutionError, "exchange: node " + nodes[i] + " did not say where its exchange connections are");
    }
  }
  const auto role_of = [](int id) { return "s" + std::to_string(id); };
  for (const auto& stage : stages) (stage.on_nodes ? base.roles : base.own).push_back(role_of(stage.id));
  const auto payload_of = [&](const PlanExchange& exchange) {
    ExchangePayload e;
    e.number = exchange.number;
    e.broadcast = exchange.broadcast;
    // Four partitions a node for rows shared out by hash (a node reads its own in parallel); one a node for
    // rows that every node gets whole (through object storage, one that every node reads).
    e.partitions = static_cast<uint32_t>(exchange.broadcast ? (objects ? 1 : nodes.size()) : nodes.size() * 4);
    e.from = exchange.from_nodes ? nodes : std::vector<std::string>{self};
    out.tasks[exchange.number] = static_cast<uint32_t>(e.from.size());
    e.keys = exchange.keys;
    e.types = exchange.types;
    e.names = exchange.names;
    e.filter = exchange.filter_bytes;
    return e;
  };
  out.statement = base.statement;
  for (const auto& stage : stages) {
    StagePayload claim = base;
    claim.role = role_of(stage.id);
    for (const auto& exchange : stage.in) claim.in.push_back(payload_of(exchange));
    if (stage.out) claim.out = payload_of(*stage.out);
    out.claims[stage.id] = SignOrPostStage(principal_name, statement, claim.Serialize());
  }
  out.end = [this, base, principal_name](const std::string& why) {
    StagePayload claim = base;
    claim.role = "end";
    // A claim travels in a request's headers: a long reason is cut, between characters.
    size_t cut = std::min<size_t>(why.size(), 1000);
    while (cut > 0 && cut < why.size() && (static_cast<unsigned char>(why[cut]) & 0xC0) == 0x80) --cut;
    claim.why = why.substr(0, cut);
    return SignOrPostStage(principal_name, base.statement, claim.Serialize());
  };
  return out;
}

void ExchangeService::OfferClaim(const std::string& label, const std::string& principal_name, const std::string& session_id,
                                 json::object claim) {
  std::lock_guard<std::mutex> lock(mutex_);
  offered_[label] = {principal_name + "\n" + session_id, std::move(claim)};
}

std::optional<json::object> ExchangeService::ClaimOf(const std::string& label, const std::string& principal_name,
                                                     const std::string& session_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto found = offered_.find(label);
  if (found == offered_.end() || found->second.first != principal_name + "\n" + session_id) return std::nullopt;
  return found->second.second;
}

void ExchangeService::WithdrawClaims(const std::vector<std::string>& labels) {
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& label : labels) offered_.erase(label);
}

void ExchangeService::Attach(duckdb_v2_connection_handle connection) {
  std::call_once(attached_, [&] {
    auto& db = *ContextOf(connection).db;
    node_ = std::make_unique<exchange::ExchangeNode>(*network_, &dd::BufferManager::GetBufferManager(db));
    exchange::AttachExchange(db, node_.get());
    database_ = &db;
    network_->Attach(node_.get());
    const std::string location = runtime_.config.cluster_exchange_location;
    if (location.empty()) return;
    // Guard first: from the first session on, no statement reaches the location.
    exchange::GuardExchangeLocation(db, location);
    try {
      store_ = exchange::MakeObjectStore(&db, location);
    } catch (const std::exception& e) {
      store_error_ = e.what();
      Log(LogLevel::kWarning, "exchange: the object storage location can't be used",
          {{"component", "exchange"}, {"location", RedactCredentials(location)}, {"error", store_error_}});
      return;
    }
    const auto retention = std::chrono::hours(runtime_.config.cluster_exchange_object_retention_hours);
    sweeper_ = std::thread([this, retention] {
      std::unique_lock<std::mutex> lock(sweeper_mutex_);
      while (!stopping_) {
        lock.unlock();
        try {
          const auto removed = exchange::SweepOldPrefixes(*store_, retention);
          if (removed) {
            Log(LogLevel::kInfo, "exchange: removed leftover objects",
                {{"component", "exchange"}, {"objects", std::to_string(removed)}});
          }
        } catch (const std::exception& e) {
          Log(LogLevel::kWarning, "exchange: the sweep of the object storage location failed",
              {{"component", "exchange"}, {"error", e.what()}});
        }
        lock.lock();
        sweeper_wake_.wait_for(lock, std::chrono::hours(1), [this] { return stopping_; });
      }
    });
  });
}

std::string ExchangeService::ProbeReach(const std::vector<std::string>& nodes, const std::vector<std::string>& endpoints) {
  const auto now = std::chrono::steady_clock::now();
  std::vector<int> ok(nodes.size(), -1);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t i = 0; i < nodes.size(); ++i) {
      auto it = reach_.find(endpoints[i]);
      if (it != reach_.end() && now - it->second.first < std::chrono::minutes(1)) ok[i] = it->second.second ? 1 : 0;
    }
  }
  std::vector<std::thread> probes;
  for (size_t i = 0; i < nodes.size(); ++i)
    if (ok[i] < 0) probes.emplace_back([&, i] { ok[i] = exchange::TcpReachable(endpoints[i], std::chrono::milliseconds(1000)) ? 1 : 0; });
  for (auto& p : probes) p.join();
  std::string first;
  std::lock_guard<std::mutex> lock(mutex_);
  for (size_t i = 0; i < nodes.size(); ++i) {
    reach_[endpoints[i]] = {now, ok[i] == 1};
    if (ok[i] != 1 && first.empty()) first = nodes[i] + " (" + endpoints[i] + ")";
  }
  return first;
}

std::shared_ptr<exchange::ObjectStore> ExchangeService::object_store() {
  if (!store_ && !store_error_.empty())
    throw Error(ErrorCode::kExecutionError, "exchange: cluster_exchange_location can't be used: " + store_error_);
  return store_;
}

std::shared_ptr<void> ExchangeService::OpenStage(const chargewire::Principal& principal,
                                                 duckdb_v2_connection_handle connection, const std::string& session_id) {
  auto found = principal.claims.find(kExchangeStageClaim);
  if (found == principal.claims.end()) return nullptr;
  const auto refuse = [](const std::string& why) {
    return Error(ErrorCode::kPermissionDenied, "this exchange stage session is refused: " + why, "42501");
  };
  if (!runtime_.cluster) throw refuse("this server is in no cluster");
  StagePayload stage;
  try {
    stage = StagePayload::Parse(SpecOf(found->value().as_object(), principal.name));
  } catch (const Error&) {
    throw;
  } catch (const std::exception& e) {
    throw refuse(e.what());
  }
  const std::string self = runtime_.cluster->options().node_name;
  if (std::find(stage.nodes.begin(), stage.nodes.end(), self) == stage.nodes.end())
    throw refuse("node " + self + " is not a participant of statement " + stage.statement);
  Attach(connection);
  auto& context = ContextOf(connection);

  if (stage.plan && stage.role == "end") {
    // The node that runs the statement lets go of its stages here: what still reads or sends fails with the
    // reason, and a stage that comes later is refused.
    std::vector<exchange::ExchangeKey> keys;
    bool known = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = stages_.find(stage.statement);
      if (it != stages_.end()) {
        if (it->second.principal != principal.name) throw refuse("statement " + stage.statement + " belongs to another user");
        keys = it->second.keys;
        known = true;
        stages_.erase(it);
      }
      expired_[stage.statement] = std::chrono::steady_clock::now();
    }
    if (known) {
      const std::string why = stage.why.empty() ? std::string("the statement ended") : stage.why;
      for (const auto& key : keys) {
        if (auto in = node_->FindInbound(key)) in->Fail(why);
        if (auto out = node_->FindOutbound(key)) out->Cancel(why, false);
      }
      Release(stage.statement, keys);
    }
    return nullptr;
  }
  if (stage.plan) {
    const auto* admission = principal.claims.if_contains(kAdmissionClaim);
    if (!admission || !admission->is_object()) throw refuse("the coordinator has no distributed admission grant");
    // Which of the statement's roles have a session here.
    std::set<std::string> expected(stage.roles.begin(), stage.roles.end());
    if (self == stage.coordinator) expected.insert(stage.own.begin(), stage.own.end());
    if (!expected.count(stage.role)) throw refuse("statement " + stage.statement + " has no stage " + stage.role + " on node " + self);
    // Through object storage: this node's task (of a stage on the nodes) and consumer number is its place
    // among the participants; every stage runs its task once, as attempt 0 (a statement that loses a node runs
    // again under a new prefix).
    const bool objects = !stage.prefix.empty();
    std::shared_ptr<exchange::ObjectStore> store;
    if (objects) {
      store = object_store();
      if (!store)
        throw refuse("node " + self + " has no cluster_exchange_location (object_store exchanges need the same location on every node)");
    }
    const auto place = static_cast<uint32_t>(std::find(stage.nodes.begin(), stage.nodes.end(), self) - stage.nodes.begin());
    // An exchange's spec, the same on every node: partition p on participant p mod N (a broadcast has one
    // partition per participant, and every row goes to each). Through object storage: the producing tasks are
    // the senders, consumer c owns a contiguous run of the partitions, and a broadcast's one partition is read
    // by every consumer.
    std::vector<exchange::NodeId> ids;
    if (!objects)
      for (auto& n : stage.nodes) ids.push_back(network_->IdOf(n));
    const auto spec_of = [&](const ExchangePayload& e) {
      exchange::ExchangeSpec spec;
      spec.key = {stage.statement, e.number};
      spec.partitions = e.partitions;
      if (!objects) {
        for (uint32_t p = 0; p < spec.partitions; ++p) spec.owners.push_back(ids[p % ids.size()]);
      } else if (e.broadcast) {
        spec.owners.assign(spec.partitions, place);
      } else {
        spec.owners = exchange::ContiguousOwners(spec.partitions, static_cast<uint32_t>(stage.nodes.size()));
      }
      for (size_t i = 0; i < e.from.size(); ++i) {
        const auto& n = e.from[i];
        if (std::find(stage.nodes.begin(), stage.nodes.end(), n) == stage.nodes.end())
          throw refuse("node " + n + " is not a participant of statement " + stage.statement);
        spec.senders.push_back(objects ? static_cast<exchange::NodeId>(i) : network_->IdOf(n));
      }
      for (auto& t : e.types) spec.types.push_back(exchange::TypeFromWire(t));
      spec.names = e.names;
      if (objects) {
        auto route = std::make_shared<exchange::ObjectRoute>();
        route->store = store;
        route->prefix = exchange::ExchangePrefix(stage.prefix, e.number);
        const auto task = std::find(e.from.begin(), e.from.end(), self);
        route->task = static_cast<uint32_t>(task == e.from.end() ? 0 : task - e.from.begin());
        route->attempt = 0;
        route->consumer = place;
        route->wait = std::chrono::seconds(runtime_.config.cluster_exchange_object_wait_seconds);
        route->database = static_cast<dd::DatabaseInstance*>(database_);
        route->writer_version = kVersion;
        spec.object = std::move(route);
      }
      return spec;
    };
    std::vector<exchange::ExchangeSpec> reads;
    std::optional<exchange::ExchangeSpec> feeds;
    try {
      for (const auto& e : stage.in) reads.push_back(spec_of(e));
      if (stage.out) feeds = spec_of(*stage.out);
    } catch (const Error&) {
      throw;
    } catch (const std::exception& e) {
      throw refuse(e.what());
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (expired_.count(stage.statement))
        throw refuse("statement " + stage.statement + "'s stages here were let go (its coordinator ended it, or was lost)");
      auto [it, inserted] = stages_.try_emplace(stage.statement);
      Stage& record = it->second;
      exchange::StatementGrant grant{stage.statement, stage.nodes, stage.endpoints, stage.secret};
      if (inserted) {
        record.principal = principal.name;
        record.coordinator = stage.coordinator;
        record.expected = expected;
        record.plan = true;
        record.secret = stage.secret;
        try {
          if (!objects) network_->Register(grant);
        } catch (const std::exception& e) {
          stages_.erase(it);
          throw refuse(e.what());
        }
      } else if (record.principal != principal.name) {
        throw refuse("statement " + stage.statement + " belongs to another user");
      } else if (stage.out && record.opened.count(stage.role)) {
        // A stage that sends runs once on a node: a second run would send its rows again. (One that only reads
        // may run again: a plan that reads a gathered stage in two places runs it for each.)
        throw refuse("its stage " + stage.role + " already " + (record.ended.count(stage.role) ? "ran" : "runs") + " on node " + self);
      } else if (objects) {
        // The statement's other sessions here came with the same secret.
        if (record.secret.size() != stage.secret.size() ||
            CRYPTO_memcmp(record.secret.data(), stage.secret.data(), stage.secret.size()) != 0)
          throw refuse("statement " + stage.statement + " is registered here with another credential");
      } else {
        try {
          network_->Register(grant);  // checks the secret; the extra reference goes at once
          network_->Unregister(stage.statement);
        } catch (const std::exception& e) {
          throw refuse(e.what());
        }
      }
      for (const auto& spec : reads)
        if (std::find(record.keys.begin(), record.keys.end(), spec.key) == record.keys.end()) record.keys.push_back(spec.key);
      if (feeds && std::find(record.keys.begin(), record.keys.end(), feeds->key) == record.keys.end()) record.keys.push_back(feeds->key);
      record.opened.insert(stage.role);
      ++record.open;
    }
    if (feeds) {
      exchange::SinkSpec sink;
      sink.exchange = *feeds;
      sink.keys = stage.out->keys;
      sink.broadcast = stage.out->broadcast;
      sink.marker = exchange::FeedMarker(feeds->key);
      // Nothing sends a stage's output again yet: a lost receiver costs the statement a retry.
      sink.retain = false;
      if (stage.out->filter) {
        // The filter of the keys this node sent, kept here as the caller's for the coordinator to merge before it
        // starts the stages that test it; let go with the statement's stages.
        sink.filter_bytes = stage.out->filter;
        const std::string id = exchange::SinkFilterId(feeds->key), owner = StageOwnerOf(principal);
        {
          std::lock_guard<std::mutex> lock(mutex_);
          filter_ids_[stage.statement].insert(id);
        }
        sink.filter_done = [this, id, owner](std::optional<std::string> filter) {
          arrow::BinaryBuilder column;
          (void)(filter ? column.Append(*filter) : column.AppendNull());
          auto schema = arrow::schema({arrow::field("f", arrow::binary())});
          runtime_.stages.Put(id, owner, arrow::Table::Make(schema, {column.Finish().ValueOrDie()}), false);
        };
      }
      exchange::RegisterSink(*static_cast<dd::DatabaseInstance*>(database_), sink);
    }
    for (const auto& spec : reads) node_->OpenInbound(spec);
    exchange::AuthorizeExchangeStage(context, stage.statement);
    if (feeds) chargewire_duckdb::RunSql(connection, "SET hardcharger_exchange_sink = '" + feeds->key.ToString() + "'");
    Log(LogLevel::kDebug, "exchange stage session",
        {{"session_id", session_id}, {"statement", stage.statement}, {"role", stage.role}, {"user", principal.name},
         {"reads", std::to_string(reads.size())}, {"feeds", feeds ? feeds->key.ToString() : std::string()}});
    const std::string statement = stage.statement, role = stage.role;
    std::vector<exchange::ExchangeKey> read_keys;
    for (const auto& spec : reads) read_keys.push_back(spec.key);
    return std::shared_ptr<void>(nullptr, [this, statement, role, feeds, self, read_keys](void*) {
      // A stage that ends without having sent (its statement failed before its rows, or never ran) says so to
      // the nodes that wait for its rows: they would wait for a final frame that never comes.
      bool live = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        live = stages_.count(statement) > 0;
      }
      std::string unlike;
      // (Through object storage nothing waits on the node: the coordinator sees the stage fail, or finds no
      // commit marker of its task, and the readers fail with the manifest's reason.)
      if (live && feeds && !feeds->object && node_ && database_ &&
          !exchange::SinkStarted(*static_cast<dd::DatabaseInstance*>(database_), feeds->key, &unlike)) {
        try {
          node_->OpenOutbound(*feeds, false)
              ->Cancel("stage " + role + " on node " + self + " sent nothing: " +
                           (unlike.empty() ? std::string("its statement did not run to its rows")
                                           : "its statement's columns are " + unlike),
                       true);
        } catch (const std::exception& e) {
          Log(LogLevel::kWarning, "exchange: a stage that sent nothing could not say so",
              {{"statement", statement}, {"role", role}, {"error", e.what()}});
        }
      }
      if (live && node_) {
        // What the stage moved here, for whoever follows a statement through the nodes' logs.
        LogFields fields{{"statement", statement}, {"role", role}};
        if (feeds) {
          if (auto out = node_->FindOutbound(feeds->key)) fields.emplace_back("rows_sent", std::to_string(out->rows_sent()));
        }
        for (const auto& key : read_keys) {
          if (auto in = node_->FindInbound(key))
            fields.emplace_back("rows_received_" + std::to_string(key.exchange), std::to_string(in->rows_received()));
        }
        Log(LogLevel::kDebug, "exchange stage session ended", fields);
      }
      CloseStage(statement, role);
    });
  }

  if (!stage.prefix.empty()) {
    auto store = object_store();
    if (!store)
      throw Error(ErrorCode::kPermissionDenied,
                  "this exchange stage session is refused: node " + runtime_.cluster->options().node_name +
                      " has no cluster_exchange_location (object_store exchanges need the same location on every node)",
                  "42501");
    exchange::ExchangeSpec spec;
    spec.partitions = stage.partitions;
    spec.owners = exchange::ContiguousOwners(stage.partitions, stage.consumers);
    for (uint32_t t = 0; t < stage.tasks; ++t) spec.senders.push_back(t);
    for (auto& t : stage.types) spec.types.push_back(context.ParseLogicalType(t));
    spec.names = stage.names;
    auto route = std::make_shared<exchange::ObjectRoute>();
    route->store = store;
    route->prefix = exchange::ExchangePrefix(stage.prefix, 0);
    route->task = stage.task;
    route->attempt = stage.attempt;
    route->consumer = stage.consumer;
    route->wait = std::chrono::seconds(runtime_.config.cluster_exchange_object_wait_seconds);
    route->database = static_cast<dd::DatabaseInstance*>(database_);
    route->writer_version = kVersion;
    spec.object = route;
    // A key of its own per task attempt and per consumer: two of them may run on one node (a task or consumer
    // run again elsewhere). The consumer's SQL scans hardcharger_exchange_scan('<statement>~c<consumer>', 0).
    const bool produce = stage.role == "produce";
    spec.key = {produce ? stage.statement + "~t" + std::to_string(stage.task) + "a" + std::to_string(stage.attempt)
                        : stage.statement + "~c" + std::to_string(stage.consumer),
                0};
    if (produce) {
      exchange::SinkSpec sink;
      sink.exchange = spec;
      sink.keys = stage.keys;
      exchange::RegisterSink(*static_cast<dd::DatabaseInstance*>(database_), sink);
    } else {
      node_->OpenInbound(spec);
    }
    exchange::AuthorizeExchangeStage(context, spec.key.statement);
    if (produce) {
      chargewire_duckdb::RunSql(connection, "SET hardcharger_exchange_sink = '" + spec.key.ToString() + "'");
    }
    Log(LogLevel::kDebug, "exchange stage session",
        {{"session_id", session_id}, {"statement", stage.statement}, {"role", stage.role}, {"user", principal.name},
         {"mode", "object_store"}, {"task", std::to_string(stage.task)}, {"attempt", std::to_string(stage.attempt)}});
    const auto key = spec.key;
    return std::shared_ptr<void>(nullptr, [this, key](void*) {
      if (node_) node_->Release(key);
      if (database_) exchange::UnregisterSink(*static_cast<dd::DatabaseInstance*>(database_), key);
    });

  }

  // The exchange's spec, the same on every node: partition p on participant p mod N.
  exchange::ExchangeSpec spec;
  spec.key = {stage.statement, 0};
  spec.partitions = stage.partitions;
  std::vector<exchange::NodeId> ids;
  for (auto& n : stage.nodes) ids.push_back(network_->IdOf(n));
  for (uint32_t p = 0; p < spec.partitions; ++p) spec.owners.push_back(ids[p % ids.size()]);
  spec.senders = ids;
  for (auto& t : stage.types) spec.types.push_back(context.ParseLogicalType(t));
  spec.names = stage.names;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (expired_.count(stage.statement))
      throw refuse("statement " + stage.statement + "'s stage here was let go: its coordinator did not open its other role "
                   "within the lease (" + std::to_string(lease().count() / 1000) + " s)");
    auto [it, inserted] = stages_.try_emplace(stage.statement);
    Stage& record = it->second;
    if (inserted) {
      record.principal = principal.name;
      record.coordinator = stage.coordinator;
      record.expected = {"produce", "consume"};
      record.keys = {spec.key};
      exchange::StatementGrant grant{stage.statement, stage.nodes, stage.endpoints, stage.secret};
      try {
        network_->Register(grant);
      } catch (const std::exception& e) {
        stages_.erase(it);
        throw refuse(e.what());
      }
    } else if (record.principal != principal.name) {
      throw refuse("statement " + stage.statement + " belongs to another user");
    } else if (record.ended.count(stage.role)) {
      throw refuse("its " + stage.role + " stage already ran");
    } else {
      exchange::StatementGrant grant{stage.statement, stage.nodes, stage.endpoints, stage.secret};
      try {
        network_->Register(grant);  // checks the secret; the extra reference goes with CloseStage
        network_->Unregister(stage.statement);
      } catch (const std::exception& e) {
        throw refuse(e.what());
      }
    }
    ++record.open;
  }
  if (stage.role == "produce") {
    exchange::SinkSpec sink;
    sink.exchange = spec;
    sink.keys = stage.keys;
    exchange::RegisterSink(*static_cast<dd::DatabaseInstance*>(database_), sink);
  } else {
    node_->OpenInbound(spec);
  }
  exchange::AuthorizeExchangeStage(context, stage.statement);
  if (stage.role == "produce") {
    chargewire_duckdb::RunSql(connection, "SET hardcharger_exchange_sink = '" + spec.key.ToString() + "'");
  }
  Log(LogLevel::kDebug, "exchange stage session",
      {{"session_id", session_id}, {"statement", stage.statement}, {"role", stage.role}, {"user", principal.name}});
  const std::string statement = stage.statement, role = stage.role;
  return std::shared_ptr<void>(nullptr, [this, statement, role](void*) { CloseStage(statement, role); });
}

void ExchangeService::CloseStage(const std::string& statement, const std::string& role) {
  std::vector<exchange::ExchangeKey> release;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = stages_.find(statement);
    if (it == stages_.end()) return;
    Stage& record = it->second;
    --record.open;
    record.ended.insert(role);
    if (record.open == 0) record.idle_since = std::chrono::steady_clock::now();
    // A placed plan's stages are let go by the node that runs the statement, at its end (or by the lease): a
    // stage that only reads may run again until then.
    if (record.plan) return;
    if (record.open > 0 || !std::includes(record.ended.begin(), record.ended.end(), record.expected.begin(),
                                          record.expected.end()))
      return;
    release = record.keys;
    stages_.erase(it);
  }
  Release(statement, release);
}

// ---------------------------------------------------------------------------------------------------------------

std::shared_ptr<arrow::RecordBatch> ClusterExchangeEndpointTable(Runtime& runtime) {
  if (!runtime.cluster || !runtime.exchange)
    throw Error(ErrorCode::kSqlError, "this server runs no exchange network: cluster-wide functions need cluster_port", "42501");
  const auto stats = runtime.exchange->network().stats();
  arrow::StringBuilder node, endpoint;
  (void)node.Append(runtime.cluster->options().node_name);
  // object_store mode: no exchange port is open (nothing may dial this node for rows).
  (void)endpoint.Append(runtime.config.cluster_exchange_mode == "object_store" ? std::string()
                                                                              : runtime.exchange->network().endpoint());
  std::vector<std::shared_ptr<arrow::Field>> fields{arrow::field("node", arrow::utf8()), arrow::field("endpoint", arrow::utf8())};
  std::vector<std::shared_ptr<arrow::Array>> columns{node.Finish().ValueOrDie(), endpoint.Finish().ValueOrDie()};
  for (auto [name, value] : std::vector<std::pair<const char*, uint64_t>>{
           {"frames_sent", stats.frames_sent}, {"bytes_sent", stats.bytes_sent},
           {"frames_received", stats.frames_received}, {"bytes_received", stats.bytes_received},
           {"heartbeats_sent", stats.heartbeats_sent}, {"heartbeats_received", stats.heartbeats_received},
           {"refused_frames", stats.rejected}, {"dropped_frames", stats.dropped},
           {"connections", stats.connections}, {"lost_connections", stats.losses},
           {"stages", runtime.exchange->stage_count()}, {"stages_released_by_lease", runtime.exchange->released_by_lease()},
           {"sessions_ended_by_lease", runtime.exchange->sessions_ended_by_lease()},
           {"stage_specs_posted", runtime.exchange->specs_posted()}}) {
    arrow::Int64Builder b;
    (void)b.Append(static_cast<int64_t>(value));
    fields.push_back(arrow::field(name, arrow::int64()));
    columns.push_back(b.Finish().ValueOrDie());
  }
  return arrow::RecordBatch::Make(arrow::schema(fields), 1, columns);
}

std::shared_ptr<arrow::RecordBatch> ExchangeStageSpecTable(Runtime& runtime, const Session& caller, const std::string& hash) {
  if (!runtime.cluster || !runtime.exchange)
    throw Error(ErrorCode::kSqlError, "this server runs no exchange network: cluster-wide functions need cluster_port", "42501");
  const std::string spec = runtime.exchange->PostedSpec(hash, caller.principal().claims.contains("cluster_node"));
  arrow::StringBuilder b;
  (void)b.Append(spec);
  return arrow::RecordBatch::Make(arrow::schema({arrow::field("spec", arrow::utf8())}), 1, {b.Finish().ValueOrDie()});
}

std::shared_ptr<arrow::RecordBatch> ClusterExchangeRunTable(Runtime& runtime, const Session& caller,
                                                            const std::string& producer, const std::string& keys_text,
                                                            const std::string& consumer) {
  if (!runtime.cluster || !runtime.exchange || !runtime.mint_token)
    throw Error(ErrorCode::kSqlError, "this server runs no exchange network: cluster-wide functions need cluster_port", "42501");
  if (producer.empty() || consumer.empty() || keys_text.empty())
    throw Error(ErrorCode::kSqlError, "hardcharger_cluster_exchange_run() needs the producer, the keys and the consumer", "42601");
  if (consumer.find("{exchange}") == std::string::npos)
    throw Error(ErrorCode::kSqlError, "hardcharger_cluster_exchange_run(): the consumer must read {exchange}", "42601");
  // The live nodes, by name.
  std::vector<std::string> nodes;
  for (const auto& m : runtime.cluster->Members())
    if (m.source == "self" || runtime.cluster->Alive(m)) nodes.push_back(m.node_name);
  std::sort(nodes.begin(), nodes.end());
  nodes.erase(std::unique(nodes.begin(), nodes.end()), nodes.end());
  // How the rows travel (cluster_exchange_mode): object_store never needs the nodes to reach each other.
  std::string mode = runtime.config.cluster_exchange_mode;
  // Their exchange endpoints.
  std::map<std::string, std::string> endpoints;
  for (const auto& answer :
       runtime.cluster->Ask("SELECT node, endpoint FROM hardcharger_cluster_exchange_endpoint()", true)) {
    if (!answer.error.empty() || !answer.table || answer.table->num_rows() < 1) continue;
    auto n = std::static_pointer_cast<arrow::StringArray>(answer.table->column(0)->chunk(0));
    auto e = std::static_pointer_cast<arrow::StringArray>(answer.table->column(1)->chunk(0));
    if (!e->IsNull(0) && !e->GetString(0).empty()) endpoints[n->GetString(0)] = e->GetString(0);
  }
  std::vector<std::string> addresses;
  std::string unreachable;  // auto: the first node whose exchange port this node can't reach
  for (auto& n : nodes) {
    auto it = endpoints.find(n);
    if (it == endpoints.end()) {
      if (mode == "direct")
        throw Error(ErrorCode::kExecutionError, "exchange: node " + n + " did not say where its exchange connections are");
      if (unreachable.empty()) unreachable = n + " (said no exchange endpoint)";
      addresses.push_back("");
      continue;
    }
    addresses.push_back(it->second);
  }
  if (mode == "auto") {
    // Every node must reach every other node's exchange port; this node probes them all (a node that can't be
    // dialled from here is taken as unreachable for all), and asks each node to probe the others.
    if (unreachable.empty()) unreachable = runtime.exchange->ProbeReach(nodes, addresses);
    mode = unreachable.empty() ? "direct" : "object_store";
    if (mode == "object_store" && !runtime.exchange->object_store())
      throw Error(ErrorCode::kExecutionError, "exchange: node " + unreachable +
                                                  " can't be reached on its exchange port, and no cluster_exchange_location is set "
                                                  "for cluster_exchange_mode auto to exchange through object storage");
  }
  const std::string self = runtime.cluster->options().node_name;
  const std::string plain_token = runtime.mint_token(caller.NodePrincipal());
  // The producer's columns, bound as the caller.
  StagePayload stage;
  {
    auto answers = runtime.cluster->AskAs(plain_token, caller.BindInternal("DESCRIBE " + ForTask(producer, 0, 1)), true, nullptr, {self});
    if (answers.empty() || !answers[0].error.empty() || !answers[0].table)
      throw Error(ErrorCode::kExecutionError,
                  "exchange: the producer can't be described: " + (answers.empty() ? std::string("no answer") : answers[0].error));
    auto table = answers[0].table->CombineChunks().ValueOrDie();
    auto names = std::static_pointer_cast<arrow::StringArray>(table->GetColumnByName("column_name")->chunk(0));
    auto types = std::static_pointer_cast<arrow::StringArray>(table->GetColumnByName("column_type")->chunk(0));
    for (int64_t i = 0; i < table->num_rows(); ++i) {
      stage.names.push_back(names->GetString(i));
      stage.types.push_back(types->GetString(i));
    }
  }
  size_t from = 0;
  while (from <= keys_text.size()) {
    const auto comma = std::min(keys_text.find(',', from), keys_text.size());
    const std::string key = Lower(Trim(keys_text.substr(from, comma - from)));
    from = comma + 1;
    if (key.empty()) continue;
    bool matched = false;
    for (size_t i = 0; i < stage.names.size() && !matched; ++i)
      if (Lower(stage.names[i]) == key) {
        stage.keys.push_back(i);
        matched = true;
      }
    if (!matched) throw Error(ErrorCode::kSqlError, "exchange: the producer has no column " + key, "42703");
  }
  if (mode == "object_store") {
    // Through object storage: one producing task and one consumer per live node; nothing connects node to node.
    auto store = runtime.exchange->object_store();
    if (!store) throw Error(ErrorCode::kSqlError, "exchange: cluster_exchange_mode object_store needs cluster_exchange_location", "42501");
    stage.statement = "xo-" + Hex(Random(8));
    stage.secret = Random(32);
    stage.nodes = nodes;
    stage.endpoints = std::vector<std::string>(nodes.size());
    stage.partitions = static_cast<uint32_t>(nodes.size() * 4);
    stage.prefix = exchange::NewStatementPrefix();
    stage.tasks = stage.consumers = static_cast<uint32_t>(nodes.size());
    const std::string xprefix = exchange::ExchangePrefix(stage.prefix, 0);
    const uint32_t max_attempts = static_cast<uint32_t>(std::min<size_t>(3, nodes.size()));
    auto token_for = [&](const std::string& role, uint32_t task, uint32_t attempt, uint32_t consumer) {
      StagePayload claim = stage;
      claim.role = role;
      claim.task = task;
      claim.attempt = attempt;
      claim.consumer = consumer;
      chargewire::Principal principal = caller.NodePrincipal();
      principal.claims[kExchangeStageClaim] = runtime.exchange->SignStage(principal.name, claim.Serialize());
      return runtime.mint_token(principal);
    };
    auto consumer_query = [&](uint32_t c) {
      std::string sql = consumer;
      const std::string scan = "hardcharger_exchange_scan('" + stage.statement + "~c" + std::to_string(c) + "', 0)";
      for (size_t at; (at = sql.find("{exchange}")) != std::string::npos;) sql.replace(at, 10, scan);
      return caller.BindInternal(sql);
    };
    std::mutex mutex;
    std::set<std::string> down;  // nodes a task failed on: later attempts go elsewhere
    auto pick = [&](size_t home, uint32_t attempt) {
      std::lock_guard<std::mutex> lock(mutex);
      for (size_t i = 0; i < nodes.size(); ++i) {
        const auto& n = nodes[(home + attempt + i) % nodes.size()];
        if (!down.count(n)) return n;
      }
      return nodes[(home + attempt) % nodes.size()];
    };
    // Runs `run(node, attempt)` until it succeeds, at most max_attempts times on different nodes.
    auto with_attempts = [&](size_t home, const std::function<NodeAnswer(const std::string&, uint32_t)>& run,
                             std::vector<std::string>& log) {
      NodeAnswer answer;
      for (uint32_t attempt = 0; attempt < max_attempts; ++attempt) {
        const std::string node = pick(home, attempt);
        answer = run(node, attempt);
        if (answer.error.empty()) return std::make_pair(answer, attempt);
        {
          std::lock_guard<std::mutex> lock(mutex);
          down.insert(node);
          log.push_back("node " + node + " (attempt " + std::to_string(attempt) + "): " + answer.error);
        }
        Log(LogLevel::kWarning, "exchange: a task failed and runs again",
            {{"session_id", caller.id()}, {"statement", stage.statement}, {"node", node},
             {"attempt", std::to_string(attempt)}, {"error", answer.error}});
      }
      return std::make_pair(answer, max_attempts);
    };
    const auto began = std::chrono::steady_clock::now();
    std::map<uint32_t, uint32_t> winners;
    std::vector<std::string> failures, produce_log, consume_log;
    std::atomic<bool> producers_failed{false};
    std::vector<std::thread> producers;
    for (uint32_t t = 0; t < stage.tasks; ++t) {
      producers.emplace_back([&, t] {
        const std::string sql = ForTask(producer, t, stage.tasks);
        const auto query = caller.BindInternal(sql);
        auto [answer, attempt] = with_attempts(t, [&](const std::string& node, uint32_t a) {
          auto got = runtime.cluster->AskAs(token_for("produce", t, a, 0), query, true, nullptr, {node});
          return got.empty() ? NamedAnswer(node, "", "no answer") : got.front();
        }, produce_log);
        std::lock_guard<std::mutex> lock(mutex);
        if (answer.error.empty()) {
          winners.emplace(t, attempt);  // the first attempt that reported success wins
        } else {
          producers_failed = true;
          failures.push_back("task " + std::to_string(t) + ": " + answer.error);
        }
      });
    }
    // Consumers start at once and wait for the manifest.
    std::vector<NodeAnswer> consumed(stage.consumers);
    std::vector<std::thread> consumers;
    for (uint32_t c = 0; c < stage.consumers; ++c) {
      consumers.emplace_back([&, c] {
        auto [answer, attempt] = with_attempts(c, [&](const std::string& node, uint32_t a) {
          (void)a;
          auto got = runtime.cluster->AskAs(token_for("consume", 0, 0, c), consumer_query(c), true, nullptr, {node});
          NodeAnswer r = got.empty() ? NamedAnswer(node, "", "no answer") : got.front();
          // A consumer that failed because the producers failed is not run again.
          if (!r.error.empty() && producers_failed) r.error = "the producing stage failed";
          return r;
        }, consume_log);
        (void)attempt;
        consumed[c] = answer;
      });
    }
    for (auto& p : producers) p.join();
    std::string error;
    try {
      if (failures.empty()) {
        exchange::WriteManifest(*store, xprefix, winners);
      } else {
        // Tells the waiting consumers at once (they read the manifest's failure).
        std::string why;
        for (auto& f : failures) why += (why.empty() ? "" : "; ") + f;
        exchange::WriteManifestFailure(*store, xprefix, why);
      }
    } catch (const std::exception& e) {
      error = std::string("the manifest could not be written: ") + e.what();
    }
    for (auto& c : consumers) c.join();
    // The statement's objects go when it ends, whatever happened (the sweeper takes what a crash leaves).
    uint64_t removed = 0;
    try {
      removed = store->RemovePrefix(stage.prefix);
    } catch (const std::exception& e) {
      Log(LogLevel::kWarning, "exchange: the statement's objects could not be removed",
          {{"statement", stage.statement}, {"error", e.what()}});
    }
    for (auto& f : failures) error += (error.empty() ? "" : "; ") + f;
    if (error.empty())
      for (const auto& a : consumed)
        if (!a.error.empty()) error += (error.empty() ? "" : "; ") + std::string("node ") + a.node_name + ": " + a.error;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
    std::string retried;
    for (auto& l : produce_log) retried += (retried.empty() ? "produce " : "; produce ") + l;
    for (auto& l : consume_log) retried += (retried.empty() ? "consume " : "; consume ") + l;
    Log(error.empty() ? LogLevel::kInfo : LogLevel::kWarning, "exchange run",
        {{"session_id", caller.id()}, {"statement", stage.statement}, {"mode", "object_store"},
         {"nodes", std::to_string(nodes.size())}, {"duration_ms", std::to_string(ms)},
         {"retried", retried}, {"objects_removed", std::to_string(removed)}, {"error", error}});
    if (!error.empty()) throw Error(ErrorCode::kExecutionError, "exchange " + stage.statement + " failed: " + error);
    return Assemble(consumed, stage.statement);
  }

  stage.statement = "xn-" + Hex(Random(8));
  stage.secret = Random(32);
  stage.nodes = nodes;
  stage.endpoints = addresses;
  stage.partitions = static_cast<uint32_t>(nodes.size() * 4);
  stage.coordinator = self;
  auto token_for = [&](const std::string& role) {
    stage.role = role;
    chargewire::Principal principal = caller.NodePrincipal();
    principal.claims[kExchangeStageClaim] = runtime.exchange->SignStage(principal.name, stage.Serialize());
    return runtime.mint_token(principal);
  };
  const std::string produce_token = token_for("produce");
  const std::string consume_token = token_for("consume");
  std::string consumer_sql = consumer;
  const std::string scan = "hardcharger_exchange_scan('" + stage.statement + "', 0)";
  for (size_t at; (at = consumer_sql.find("{exchange}")) != std::string::npos;) consumer_sql.replace(at, 10, scan);

  const auto began = std::chrono::steady_clock::now();
  // Each node's producer and consumer is a part of the run, on a thread of the run's, under a stop
  // of its own. The first part that fails ends the run: the others are cancelled, never waited
  // for. (The run waited for every part: a producer on a live node sends to a lost one only into
  // its retained frames, so it ran to its end, and the statement with it. On a laptop the
  // producers ended a few seconds after a node froze; on a 3-CPU macOS runner they ran on for
  // 30 s and more, and a stopped node aborted at exit with their sessions still open.)
  const InternalStatement producer_query = caller.BindInternal(producer);
  const InternalStatement consumer_query = caller.BindInternal(consumer_sql);
  const std::stop_token statement = producer_query.cancellation;  // the caller's statement
  struct Part {
    bool consume = false;
    std::string node;
    std::stop_source stop;
    NodeAnswer answer;
    bool after_stop = false;  // ended once the run was stopping: its error says little of why
  };
  std::vector<Part> parts(2 * nodes.size());
  for (size_t i = 0; i < nodes.size(); ++i) {
    parts[i].node = parts[nodes.size() + i].node = nodes[i];
    parts[nodes.size() + i].consume = true;
  }
  std::mutex mutex;
  std::condition_variable changed;
  size_t ended = 0;
  std::optional<size_t> failed;  // the first part that failed
  bool stopping = false;
  std::vector<std::thread> threads;
  threads.reserve(parts.size());
  // Every thread here is joined before this frame ends, whatever happens (on a way out by an
  // error, the parts still running are stopped first).
  struct JoinAll {
    std::vector<Part>& parts;
    std::vector<std::thread>& threads;
    ~JoinAll() {
      bool running = false;
      for (auto& thread : threads) running = running || thread.joinable();
      if (running)
        for (auto& part : parts) part.stop.request_stop();
      for (auto& thread : threads)
        if (thread.joinable()) thread.join();
    }
  } join_all{parts, threads};
  for (size_t i = 0; i < parts.size(); ++i) {
    threads.emplace_back([&, i] {
      Part& part = parts[i];
      InternalStatement query = part.consume ? consumer_query : producer_query;
      query.cancellation = part.stop.get_token();
      NodeAnswer answer;
      try {
        auto got = runtime.cluster->AskAs(part.consume ? consume_token : produce_token, query, true, nullptr, {part.node});
        answer = got.empty() ? NamedAnswer(part.node, "", "no answer") : std::move(got.front());
      } catch (const std::exception& e) {
        answer = NamedAnswer(part.node, "", e.what());
      }
      std::lock_guard lock(mutex);
      part.answer = std::move(answer);
      part.after_stop = stopping;
      if (!part.answer.error.empty() && !stopping) {
        failed = i;
        stopping = true;
      }
      ++ended;
      changed.notify_all();
    });
  }
  {
    std::unique_lock lock(mutex);
    while (ended < parts.size() && !stopping) {
      changed.wait_for(lock, std::chrono::milliseconds(100));
      if (statement.stop_requested()) stopping = true;  // the caller cancelled
    }
  }
  if (stopping) {
    // Each part is told to stop at once, side by side: a part's cancel goes to its node on a
    // connection of its own and may wait for a node that froze, which must not hold up the others'.
    std::vector<std::thread> cancels;
    cancels.reserve(parts.size());
    for (auto& part : parts) cancels.emplace_back([&part] { part.stop.request_stop(); });
    for (auto& cancel : cancels) cancel.join();
  }
  for (auto& thread : threads) thread.join();
  std::vector<NodeAnswer> consumed;
  for (auto& part : parts)
    if (part.consume) consumed.push_back(part.answer);
  // The first failure is the reason; others are named too unless they only say the run stopped them.
  std::string errors;
  auto add = [&](const Part& part) {
    const std::string& error = part.answer.error;
    if (error.empty() || errors.find(error) != std::string::npos) return;
    errors += (errors.empty() ? "" : "; ") + std::string("node ") + part.node + ": " + error;
  };
  if (failed) add(parts[*failed]);
  for (const auto& part : parts)
    if (!part.after_stop || part.answer.error.find("cancel") == std::string::npos) add(part);
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
  Log(errors.empty() ? LogLevel::kInfo : LogLevel::kWarning, "exchange run",
      {{"session_id", caller.id()}, {"statement", stage.statement}, {"nodes", std::to_string(nodes.size())},
       {"duration_ms", std::to_string(ms)}, {"error", errors}});
  if (!failed && statement.stop_requested())
    throw Error(ErrorCode::kStatementCancelled, "exchange " + stage.statement + " was cancelled", "57014");
  if (!errors.empty()) throw Error(ErrorCode::kExecutionError, "exchange " + stage.statement + " failed: " + errors);
  return Assemble(consumed, stage.statement);
}

}  // namespace hardcharger
