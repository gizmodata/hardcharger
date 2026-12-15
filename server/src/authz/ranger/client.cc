#include "authz/ranger/client.hpp"

#include <boost/json.hpp>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "logging.hpp"
#include "platform.hpp"

namespace hardcharger::authz::ranger {

namespace json = boost::json;

namespace {

constexpr int64_t kCacheFormat = 1;
constexpr int64_t kOutageLogEveryMs = 30 * 1000;

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string TrimSlash(std::string url) {
  while (!url.empty() && url.back() == '/') url.pop_back();
  return url;
}

}  // namespace

std::unique_ptr<RangerPolicyClient> RangerPolicyClient::Start(ClientOptions options, Listener listener,
                                                              Fetcher fetcher) {
  if (!IsHttpBaseUrl(options.url)) throw std::invalid_argument("invalid Ranger Admin base URL");
  if (options.service_name.empty()) throw std::invalid_argument("the Ranger service name is empty");
  if (!options.validator) throw std::invalid_argument("no policy SQL validator");
  if (options.timeout.count() <= 0) throw std::invalid_argument("the Ranger Admin timeout must be positive");
  if (options.poll_interval.count() < 0) throw std::invalid_argument("the Ranger poll interval cannot be negative");
  if (!options.username.empty() && options.username.find(':') != std::string::npos) {
    throw std::invalid_argument("the Ranger Admin user name cannot hold ':'");
  }
  if (!fetcher) fetcher = [](const std::string& url, const HttpRequestOptions& o) { return HttpGet(url, o); };
  std::unique_ptr<RangerPolicyClient> client(
      new RangerPolicyClient(std::move(options), std::move(listener), std::move(fetcher)));
  client->LoadCache();
  client->PollOnce();
  if (client->options_.poll_interval.count() > 0) {
    client->poller_ = std::thread([raw = client.get()] { raw->PollLoop(); });
  }
  return client;
}

RangerPolicyClient::RangerPolicyClient(ClientOptions options, Listener listener, Fetcher fetcher)
    : options_(std::move(options)), listener_(std::move(listener)), fetcher_(std::move(fetcher)) {
  request_options_.tls = options_.tls;
  request_options_.timeout = options_.timeout;
  if (!options_.username.empty()) {
    request_options_.headers.emplace_back("Authorization", BasicAuthorization(options_.username, options_.password));
  }
  secure_ = !options_.username.empty() || !options_.tls.client_cert_file.empty();
}

RangerPolicyClient::~RangerPolicyClient() { Stop(); }

void RangerPolicyClient::Stop() {
  std::lock_guard<std::mutex> stop(stop_mutex_);
  {
    MutexLock lock(poll_mutex_);
    stopping_ = true;
  }
  poll_cv_.notify_all();
  if (poller_.joinable() && poller_.get_id() != std::this_thread::get_id()) poller_.join();
}

void RangerPolicyClient::PollLoop() {
  UniqueMutexLock lock(poll_mutex_);
  while (!stopping_) {
    poll_cv_.wait_for(lock.native(), options_.poll_interval, [this]() HC_REQUIRES(poll_mutex_) { return stopping_; });
    if (stopping_) break;
    lock.Unlock();
    PollOnce();  // a Ranger Admin that does not answer leaves the last good set in place
    lock.Lock();
  }
}

std::shared_ptr<const PolicySet> RangerPolicyClient::current() const {
  MutexLock lock(set_mutex_);
  return set_;
}

double RangerPolicyClient::SecondsSinceAnswer() const {
  const int64_t answered = answered_ms_.load();
  if (answered == 0) return std::numeric_limits<double>::infinity();
  return static_cast<double>(NowMs() - answered) / 1000.0;
}

std::string RangerPolicyClient::plugin_id() const {
  return "hardcharger@" + (options_.host_name.empty() ? std::string("localhost") : options_.host_name) + "-" +
         options_.service_name;
}

std::filesystem::path RangerPolicyClient::CacheFile(const std::filesystem::path& dir, const std::string& service) {
  std::string safe;
  for (char c : service) {
    const bool keep =
        (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    safe += keep ? c : '_';
  }
  return dir / ("ranger-policies-" + safe + ".json");
}

std::optional<std::string> RangerPolicyClient::Download(const std::string& path, const std::string& query,
                                                        bool optional, std::string& error, bool* missing) {
  const std::string url = TrimSlash(options_.url) + path + UrlEncode(options_.service_name) + "?" + query +
                          "&lastActivationTime=" + std::to_string(answered_ms_.load()) +
                          "&pluginId=" + UrlEncode(plugin_id()) + "&clusterName=" + UrlEncode(options_.cluster_name);
  HttpResponse response;
  try {
    response = fetcher_(url, request_options_);
  } catch (const std::exception&) {
    // Transport exceptions can include the full request URL or a redirect target.
    error = "Ranger Admin request failed. Check the URL, network and TLS settings.";
    return std::nullopt;
  }
  if (response.status == 200) return response.body;  // an empty body: nothing new
  if (response.status == 304) return std::string();
  if (response.status == 404 && optional) {  // an older Ranger Admin without it
    if (missing) *missing = true;
    return std::string();
  }
  error = "Ranger Admin answered HTTP " + std::to_string(response.status) + " for " + path;
  if (response.status == 401 || response.status == 403) {
    error += ": check rbac_ranger_username/password (or the client certificate), and that the service's " +
             std::string(path.find("/tags/") != std::string::npos ? "tag.download.auth.users"
                                                                  : "policy.download.auth.users") +
             " names that account";
  } else if (response.status == 404) {
    error += ": is there a Ranger service named '" + options_.service_name + "'?";
  }
  return std::nullopt;
}

bool RangerPolicyClient::PollOnce() {
  const auto held = current();
  Downloads next = held ? held->downloads() : Downloads{};
  const auto version = [](int64_t v) { return std::to_string(v); };
  std::string error;
  const auto policies = Download(
      secure_ ? "/service/plugins/secure/policies/download/" : "/service/plugins/policies/download/",
      "lastKnownVersion=" + version(held ? held->policy_version() : -1) + "&supportsPolicyDeltas=false", false, error);
  std::optional<std::string> roles, user_store;
  if (policies) {
    roles = Download(secure_ ? "/service/roles/secure/download/" : "/service/roles/download/",
                     "lastKnownRoleVersion=" + version(held ? held->role_version() : -1), true, error);
  }
  if (roles) {
    user_store = Download(secure_ ? "/service/xusers/secure/download/" : "/service/xusers/download/",
                          "lastKnownUserStoreVersion=" + version(held ? held->user_store_version() : -1), true, error);
  }
  // Which resources carry tags, only when tag-based policies that take access away need it
  // (PolicySet refuses those resources). A 404 (an older Ranger Admin) means it is not known,
  // and then every resource is refused.
  std::optional<std::string> tags = std::string();
  bool needs_tags = false;
  bool tags_missing = false;
  if (user_store) {
    needs_tags = PolicySet::NeedsTags(policies->empty() ? next.policies : *policies);
    if (needs_tags) {
      const bool held_tags = held && !held->downloads().tags.empty();
      tags = Download(secure_ ? "/service/tags/secure/download/" : "/service/tags/download/",
                      "lastKnownVersion=" + version(held_tags ? held->tag_version() : -1) + "&supportsTagDeltas=false",
                      true, error, &tags_missing);
    }
  }
  if (!policies || !roles || !user_store || !tags) {
    NoteAnswer(false, error);
    return false;
  }
  const bool dropped_tags = (!needs_tags || tags_missing) && !next.tags.empty();
  const bool changed = !policies->empty() || !roles->empty() || !user_store->empty() || !tags->empty() || dropped_tags;
  if (!policies->empty()) next.policies = *policies;
  if (!roles->empty()) next.roles = *roles;
  if (!user_store->empty()) next.user_store = *user_store;
  if (!tags->empty()) next.tags = *tags;
  if (!needs_tags || tags_missing) next.tags.clear();
  if (next.policies.empty()) {
    NoteAnswer(false, "Ranger Admin sent no policies for service '" + options_.service_name + "'");
    return false;
  }
  if (!held || changed) {
    std::shared_ptr<const PolicySet> set;
    try {
      set = PolicySet::Build(next, options_.service_name, options_.validator);
    } catch (const std::invalid_argument& e) {
      NoteAnswer(false, e.what());  // the last good set stays
      return false;
    }
    for (const auto& warning : set->warnings()) Log(LogLevel::kWarning, warning, {{"ranger_service", set->service()}});
    Log(LogLevel::kInfo, "Ranger policies loaded",
        {{"ranger_service", set->service()},
         {"policy_version", std::to_string(set->policy_version())},
         {"role_version", std::to_string(set->role_version())},
         {"user_store_version", std::to_string(set->user_store_version())},
         {"tag_version", std::to_string(set->tag_version())},
         {"access_policies", std::to_string(set->access_policies().size())},
         {"row_filter_policies", std::to_string(set->row_filter_policies().size())},
         {"mask_policies", std::to_string(set->mask_policies().size())},
         {"refused_resources", std::to_string(set->refused().size())}});
    SaveCache(*set);
    Adopt(std::move(set), NowMs());
  } else {
    answered_ms_.store(NowMs());
  }
  NoteAnswer(true, {});
  return true;
}

void RangerPolicyClient::Adopt(std::shared_ptr<const PolicySet> set, int64_t answered_ms) {
  {
    MutexLock lock(set_mutex_);
    set_ = set;
  }
  answered_ms_.store(answered_ms);
  if (listener_) listener_(std::move(set));
}

// Requests go on with the last set while Ranger Admin does not answer, but not silently: the
// first failure is logged, then one at most every 30 s, and its return.
void RangerPolicyClient::NoteAnswer(bool answered, const std::string& error) {
  const int64_t now = NowMs();
  if (answered) {
    if (!up_) {
      up_ = true;
      Log(LogLevel::kInfo, "Ranger Admin answers again",
          {{"ranger_service", options_.service_name},
           {"outage_seconds", std::to_string((now - outage_started_ms_) / 1000)}});
    }
    return;
  }
  const bool was_up = up_;
  up_ = false;
  if (was_up) outage_started_ms_ = now;
  if (!was_up && now - outage_logged_ms_ < kOutageLogEveryMs) return;
  outage_logged_ms_ = now;
  const double age = SecondsSinceAnswer();
  Log(LogLevel::kWarning,
      has_policies() ? "Ranger Admin does not answer: enforcing the last policies it gave"
                     : "Ranger Admin does not answer and no policies are held: store users are refused",
      {{"ranger_service", options_.service_name},
       {"policy_age_seconds", age == std::numeric_limits<double>::infinity() ? "never" : std::to_string(int64_t(age))},
       {"error", error}});
}

void RangerPolicyClient::LoadCache() {
  if (options_.cache_dir.empty()) return;
  const auto file = CacheFile(options_.cache_dir, options_.service_name);
  std::error_code exists_error;
  if (!std::filesystem::exists(file, exists_error)) return;
  try {
    std::ifstream in(file, std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    const json::value value = json::parse(text.str());
    const auto& object = value.as_object();
    if (object.at("format").to_number<int64_t>() != kCacheFormat) {
      throw std::invalid_argument("cache format " + json::serialize(object.at("format")) + " is not " +
                                  std::to_string(kCacheFormat));
    }
    if (object.at("service").as_string() != options_.service_name) {
      throw std::invalid_argument("it holds service " + json::serialize(object.at("service")));
    }
    const auto* tags = object.if_contains("tags");  // older cache files have none
    Downloads downloads{std::string(object.at("policies").as_string()), std::string(object.at("roles").as_string()),
                        std::string(object.at("user_store").as_string()),
                        tags ? std::string(tags->as_string()) : std::string()};
    auto set = PolicySet::Build(downloads, options_.service_name, options_.validator);
    const int64_t saved = object.at("saved_at_ms").to_number<int64_t>();
    Log(LogLevel::kInfo, "Ranger policies read from the cache until Ranger Admin answers",
        {{"ranger_service", options_.service_name},
         {"file", file.string()},
         {"policy_version", std::to_string(set->policy_version())},
         {"saved_seconds_ago", std::to_string((NowMs() - saved) / 1000)}});
    Adopt(std::move(set), saved);
  } catch (const std::exception& e) {
    Log(LogLevel::kWarning, "the Ranger policy cache cannot be used; it is ignored",
        {{"file", file.string()}, {"error", e.what()}});
  }
}

void RangerPolicyClient::SaveCache(const PolicySet& set) const {
  if (options_.cache_dir.empty()) return;
  const auto file = CacheFile(options_.cache_dir, options_.service_name);
  const auto temporary = file.string() + ".tmp-" + std::to_string(ProcessId());
  try {
    std::filesystem::create_directories(options_.cache_dir);
    json::object object{{"format", kCacheFormat},         {"service", set.service()},
                        {"saved_at_ms", NowMs()},         {"policies", set.downloads().policies},
                        {"roles", set.downloads().roles}, {"user_store", set.downloads().user_store},
                        {"tags", set.downloads().tags}};
    {
      // Created empty and made owner-only before the policies go in: they name users,
      // groups and the data they may see.
      std::ofstream(temporary, std::ios::binary | std::ios::trunc).close();
      std::filesystem::permissions(temporary, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                   std::filesystem::perm_options::replace);
      std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
      out << json::serialize(object);
      out.close();
      if (!out) throw std::runtime_error("cannot write " + temporary);
    }
    std::filesystem::rename(temporary, file);  // replaces the old cache in one step
  } catch (const std::exception& e) {
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);
    Log(LogLevel::kWarning,
        "cannot save the Ranger policy cache; a restart while Ranger Admin is down will "
        "have no policies",
        {{"file", file.string()}, {"error", e.what()}});
  }
}

}  // namespace hardcharger::authz::ranger
