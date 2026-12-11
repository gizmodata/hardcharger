// Downloads a service's policies, roles and user groups (and, when its tag-based policies need
// them, which resources carry tags) from Apache Ranger Admin, the way a Ranger plugin does, and keeps the last good
// set: in memory for the evaluator, and on disk (when a cache directory is configured) so a restart while Ranger Admin
// is down still enforces the policies it last gave.
//
// A background thread polls every poll_interval. Each round asks for what changed since the
// versions it holds (Ranger answers 304 when nothing did). A new set is built only from
// complete, parseable downloads; anything else keeps the last good set, and the outage is logged
// (the first failure, then at most every 30 s, and the return). Nothing here refuses a user: the
// caller asks has_policies() and SecondsSinceAnswer() and decides (rbac_ranger_max_policy_age).
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include "authz/ranger/policy_set.hpp"
#include "http_client.hpp"
#include "thread_annotations.hpp"

namespace hardcharger::authz::ranger {

struct ClientOptions {
  std::string url;           // Ranger Admin's base URL, e.g. https://ranger.example.com:6182
  std::string service_name;  // the Ranger service holding this server's policies
  std::string cluster_name;  // reported to Ranger Admin (Plugin Status); may be empty
  std::string host_name;     // this host, for the plugin id Ranger Admin lists it under
  // Basic auth for Ranger Admin's secure download endpoints. With neither these nor a client
  // certificate, the unauthenticated endpoints are used (a Ranger Admin that allows them).
  std::string username;
  std::string password;
  HttpTlsOptions tls;
  std::chrono::milliseconds poll_interval = std::chrono::seconds(30);  // 0: no thread (tests)
  std::chrono::milliseconds timeout = std::chrono::seconds(10);        // each request
  std::filesystem::path cache_dir;                                     // empty: no disk cache
  PolicySqlValidator validator;
};

// One HTTP GET, as the client makes it: HttpGet in the server, a fake in tests.
using Fetcher = std::function<HttpResponse(const std::string& url, const HttpRequestOptions& options)>;

class RangerPolicyClient {
 public:
  // Called with each new policy set, from the thread that built it (the poller, or Start's
  // caller for the cached and first sets). It must not call back into the client.
  using Listener = std::function<void(std::shared_ptr<const PolicySet>)>;

  // Loads the disk cache, if any; asks Ranger Admin once (within `timeout`); then starts the
  // poller. Neither the cache nor Ranger answering is required: has_policies() says whether a
  // set is held. Throws std::invalid_argument for options it cannot use.
  static std::unique_ptr<RangerPolicyClient> Start(ClientOptions options, Listener listener, Fetcher fetcher = nullptr);
  ~RangerPolicyClient();
  RangerPolicyClient(const RangerPolicyClient&) = delete;
  RangerPolicyClient& operator=(const RangerPolicyClient&) = delete;

  // The policies held: nullptr until the cache or Ranger Admin gave a set.
  std::shared_ptr<const PolicySet> current() const;
  bool has_policies() const { return current() != nullptr; }
  // Seconds since Ranger Admin last answered every download (a set read from the cache:
  // since it was saved). Infinity when it never has.
  double SecondsSinceAnswer() const;
  // One poll round now, on the calling thread; true when Ranger Admin answered every
  // download. The poller calls it; tests call it directly with poll_interval 0.
  bool PollOnce();
  // Stops the poller (idempotent; the destructor calls it).
  void Stop();

  // The plugin id Ranger Admin lists this server under: hardcharger@<host>-<service>.
  std::string plugin_id() const;
  // The cache file for `service` in `dir`.
  static std::filesystem::path CacheFile(const std::filesystem::path& dir, const std::string& service);

 private:
  RangerPolicyClient(ClientOptions options, Listener listener, Fetcher fetcher);

  void PollLoop();
  // GETs one download. The body when it changed, "" when it did not (304, or 404 for an
  // `optional` endpoint this Ranger Admin lacks, which sets `missing` when given); nullopt (with
  // `error` set) when it failed.
  std::optional<std::string> Download(const std::string& path, const std::string& query, bool optional,
                                      std::string& error, bool* missing = nullptr);
  void LoadCache();
  void SaveCache(const PolicySet& set) const;
  void Adopt(std::shared_ptr<const PolicySet> set, int64_t answered_ms);
  void NoteAnswer(bool answered, const std::string& error);

  const ClientOptions options_;
  const Listener listener_;
  const Fetcher fetcher_;
  HttpRequestOptions request_options_;
  bool secure_ = false;  // use /secure/ endpoints (credentials configured)

  mutable Mutex set_mutex_;
  std::shared_ptr<const PolicySet> set_ HC_GUARDED_BY(set_mutex_);
  std::atomic<int64_t> answered_ms_{0};  // wall clock of the last complete answer; 0: never

  // Outage logging, from the polling thread only.
  bool up_ = true;
  int64_t outage_started_ms_ = 0;
  int64_t outage_logged_ms_ = 0;

  Mutex poll_mutex_;
  std::condition_variable poll_cv_;
  bool stopping_ HC_GUARDED_BY(poll_mutex_) = false;
  std::mutex stop_mutex_;
  std::thread poller_;
};

}  // namespace hardcharger::authz::ranger
