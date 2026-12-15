// The Apache Ranger policy client (src/authz/ranger/client.hpp) against a fake Ranger Admin:
// the endpoints and parameters it asks with, 304s, outages that keep the last good set, the disk
// cache that survives a restart, and the poller.
#include "authz/ranger/client.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "platform.hpp"

namespace {

using namespace hardcharger::authz::ranger;
using hardcharger::HttpRequestOptions;
using hardcharger::HttpResponse;

std::optional<std::string> AcceptAll(const std::string&, const std::string&) { return std::nullopt; }

std::string PolicyDocument(int version) {
  return R"({"serviceName": "hc", "policyVersion": )" + std::to_string(version) +
         R"(, "policies": [{"id": 1, "policyType": 0, "resources": {"catalog": {"values": ["lake"]}},
            "policyItems": [{"accesses": [{"type": "select"}], "users": ["alice"]}]}]})";
}

// A policy document whose tag policies deny (so the tags are downloaded), and the tags: the
// table lake.hr.payroll carries PII.
std::string TaggedPolicyDocument(int version) {
  return R"({"serviceName": "hc", "policyVersion": )" + std::to_string(version) +
         R"(, "policies": [], "tagPolicies": {"serviceName": "hc_tag", "policies": [
            {"id": 7, "name": "no pii", "policyType": 0, "resources": {"tag": {"values": ["PII"]}},
             "denyPolicyItems": [{"accesses": [{"type": "hardcharger:select"}], "groups": ["public"]}]}]}})";
}
const char* kTags = R"({"serviceName": "hc", "tagVersion": 3, "tags": {"1": {"type": "PII"}},
  "serviceResources": [{"id": 4, "resourceElements": {"catalog": {"values": ["lake"]},
    "schema": {"values": ["hr"]}, "table": {"values": ["payroll"]}}}], "resourceToTagIds": {"4": [1]}})";

// Ranger Admin, faked: answers each endpoint from what the test set, and records the calls.
struct FakeAdmin {
  std::mutex mutex;
  int policy_version = 7;
  int policy_status = 200;  // 0: the request fails (Ranger Admin unreachable)
  int roles_status = 200;
  int users_status = 200;
  int tags_status = 200;
  std::string policy_body_override;  // not empty: sent instead of a policy document
  std::vector<std::string> urls;
  std::vector<HttpRequestOptions> options;

  Fetcher fetcher() {
    return [this](const std::string& url, const HttpRequestOptions& o) {
      std::lock_guard lock(mutex);
      urls.push_back(url);
      options.push_back(o);
      if (policy_status == 0) throw std::runtime_error("HTTP request to " + url + " failed: Connection refused");
      if (url.find("/policies/") != std::string::npos) {
        if (policy_status != 200) return HttpResponse{policy_status, {}, {}, {}};
        const std::string known = "lastKnownVersion=" + std::to_string(policy_version) + "&";
        if (url.find(known) != std::string::npos) return HttpResponse{304, {}, {}, {}};
        return HttpResponse{
            200, policy_body_override.empty() ? PolicyDocument(policy_version) : policy_body_override, {}, {}};
      }
      if (url.find("/roles/") != std::string::npos) {
        if (roles_status != 200) return HttpResponse{roles_status, {}, {}, {}};
        if (url.find("lastKnownRoleVersion=2&") != std::string::npos) return HttpResponse{304, {}, {}, {}};
        return HttpResponse{200,
                            R"({"serviceName": "hc", "roleVersion": 2, "rangerRoles": [
                                      {"name": "analyst", "users": [{"name": "alice"}]}]})",
                            {},
                            {}};
      }
      if (url.find("/tags/") != std::string::npos) {
        if (tags_status != 200) return HttpResponse{tags_status, {}, {}, {}};
        if (url.find("lastKnownVersion=3&") != std::string::npos) return HttpResponse{304, {}, {}, {}};
        return HttpResponse{200, kTags, {}, {}};
      }
      if (users_status != 200) return HttpResponse{users_status, {}, {}, {}};
      if (url.find("lastKnownUserStoreVersion=5&") != std::string::npos) return HttpResponse{304, {}, {}, {}};
      return HttpResponse{200, R"({"userStoreVersion": 5, "userGroupMapping": {"alice": ["bi"]}})", {}, {}};
    };
  }
  size_t calls() {
    std::lock_guard lock(mutex);
    return urls.size();
  }
  std::string url(size_t i) {
    std::lock_guard lock(mutex);
    return urls.at(i);
  }
};

ClientOptions Options(const std::filesystem::path& cache = {}) {
  ClientOptions options;
  options.url = "https://ranger.test:6182/";
  options.service_name = "hc";
  options.cluster_name = "prod east";
  options.host_name = "db1";
  options.username = "hardcharger";
  options.password = "secret";
  options.poll_interval = std::chrono::milliseconds(0);
  options.cache_dir = cache;
  options.validator = AcceptAll;
  return options;
}

// A directory of its own for one test, removed after it.
class TempDir {
 public:
  TempDir()
      : path_(std::filesystem::temp_directory_path() /
              ("hc_ranger_" + std::to_string(hardcharger::ProcessId()) + "_" + std::to_string(counter_++))) {
    std::filesystem::remove_all(path_);
  }
  ~TempDir() { std::filesystem::remove_all(path_); }
  const std::filesystem::path& path() const { return path_; }

 private:
  static inline int counter_ = 0;
  std::filesystem::path path_;
};

}  // namespace

TEST(RangerClient, DownloadsPoliciesRolesAndUsersFromTheSecureEndpoints) {
  FakeAdmin admin;
  int adopted = 0;
  auto client = RangerPolicyClient::Start(Options(), [&](auto) { adopted++; }, admin.fetcher());
  ASSERT_TRUE(client->has_policies());
  EXPECT_EQ(adopted, 1);
  const auto set = client->current();
  EXPECT_EQ(set->policy_version(), 7);
  EXPECT_EQ(set->role_version(), 2);
  EXPECT_EQ(set->user_store_version(), 5);
  EXPECT_EQ(set->RolesOf("alice", set->GroupsOf("alice")), (std::set<std::string>{"analyst"}));
  EXPECT_LT(client->SecondsSinceAnswer(), 5.0);

  ASSERT_EQ(admin.calls(), 3u);
  EXPECT_EQ(admin.url(0).rfind("https://ranger.test:6182/service/plugins/secure/policies/download/hc?"
                               "lastKnownVersion=-1&supportsPolicyDeltas=false&lastActivationTime=0&",
                               0),
            0u)
      << admin.url(0);
  EXPECT_NE(admin.url(0).find("&pluginId=hardcharger%40db1-hc&clusterName=prod%20east"), std::string::npos)
      << admin.url(0);
  EXPECT_EQ(admin.url(1).rfind("https://ranger.test:6182/service/roles/secure/download/hc?lastKnownRoleVersion=-1&", 0),
            0u);
  EXPECT_EQ(
      admin.url(2).rfind("https://ranger.test:6182/service/xusers/secure/download/hc?lastKnownUserStoreVersion=-1&", 0),
      0u);
  ASSERT_EQ(admin.options[0].headers.size(), 1u);
  EXPECT_EQ(admin.options[0].headers[0].first, "Authorization");
  EXPECT_EQ(admin.options[0].headers[0].second, hardcharger::BasicAuthorization("hardcharger", "secret"));
  EXPECT_EQ(client->plugin_id(), "hardcharger@db1-hc");
}

TEST(RangerClient, UsesTheOpenEndpointsWithoutCredentials) {
  FakeAdmin admin;
  auto options = Options();
  options.username.clear();
  options.password.clear();
  auto client = RangerPolicyClient::Start(options, nullptr, admin.fetcher());
  EXPECT_TRUE(client->has_policies());
  EXPECT_NE(admin.url(0).find("/service/plugins/policies/download/hc?"), std::string::npos);
  EXPECT_NE(admin.url(1).find("/service/roles/download/hc?"), std::string::npos);
  EXPECT_NE(admin.url(2).find("/service/xusers/download/hc?"), std::string::npos);
  EXPECT_TRUE(admin.options[0].headers.empty());
}

TEST(RangerClient, AsksForChangesSinceItsVersionsAndRebuildsOnlyOnChange) {
  FakeAdmin admin;
  int adopted = 0;
  auto client = RangerPolicyClient::Start(Options(), [&](auto) { adopted++; }, admin.fetcher());
  const auto first = client->current();

  EXPECT_TRUE(client->PollOnce());  // all 304
  EXPECT_EQ(adopted, 1);
  EXPECT_EQ(client->current(), first);
  EXPECT_NE(admin.url(3).find("lastKnownVersion=7&"), std::string::npos) << admin.url(3);
  EXPECT_NE(admin.url(4).find("lastKnownRoleVersion=2&"), std::string::npos);
  EXPECT_NE(admin.url(5).find("lastKnownUserStoreVersion=5&"), std::string::npos);

  {
    std::lock_guard lock(admin.mutex);
    admin.policy_version = 8;
  }
  EXPECT_TRUE(client->PollOnce());
  EXPECT_EQ(adopted, 2);
  EXPECT_EQ(client->current()->policy_version(), 8);
  EXPECT_EQ(client->current()->role_version(), 2);  // roles kept from the earlier download
  EXPECT_FALSE(client->current()->roles().empty());
}

TEST(RangerClient, KeepsTheLastGoodSetWhenRangerAdminFailsOrSendsNonsense) {
  FakeAdmin admin;
  auto client = RangerPolicyClient::Start(Options(), nullptr, admin.fetcher());
  const auto good = client->current();

  admin.policy_status = 0;
  EXPECT_FALSE(client->PollOnce());
  EXPECT_EQ(client->current(), good);

  admin.policy_status = 500;
  EXPECT_FALSE(client->PollOnce());
  EXPECT_EQ(client->current(), good);

  admin.policy_status = 200;
  admin.policy_version = 9;
  admin.policy_body_override = R"({"serviceName": "someone-else", "policyVersion": 9, "policies": []})";
  EXPECT_FALSE(client->PollOnce());
  EXPECT_EQ(client->current(), good);

  admin.policy_body_override = "<html>login</html>";
  EXPECT_FALSE(client->PollOnce());
  EXPECT_EQ(client->current(), good);

  admin.policy_body_override.clear();
  EXPECT_TRUE(client->PollOnce());
  EXPECT_EQ(client->current()->policy_version(), 9);
}

TEST(RangerClient, StartsWithoutPoliciesWhenRangerAdminIsDownAndThereIsNoCache) {
  FakeAdmin admin;
  admin.policy_status = 0;
  auto client = RangerPolicyClient::Start(Options(), nullptr, admin.fetcher());
  EXPECT_FALSE(client->has_policies());
  EXPECT_TRUE(std::isinf(client->SecondsSinceAnswer()));

  admin.policy_status = 200;
  EXPECT_TRUE(client->PollOnce());
  EXPECT_TRUE(client->has_policies());
}

TEST(RangerClient, AcceptsARangerAdminWithoutRoleOrUserStoreEndpoints) {
  FakeAdmin admin;
  admin.roles_status = 404;
  admin.users_status = 404;
  auto client = RangerPolicyClient::Start(Options(), nullptr, admin.fetcher());
  ASSERT_TRUE(client->has_policies());
  EXPECT_EQ(client->current()->role_version(), -1);
  EXPECT_TRUE(client->current()->roles().empty());

  // A missing service is not optional.
  FakeAdmin missing;
  missing.policy_status = 404;
  auto refused = RangerPolicyClient::Start(Options(), nullptr, missing.fetcher());
  EXPECT_FALSE(refused->has_policies());
}

TEST(RangerClient, SavesAndRestartsFromTheCache) {
  TempDir dir;
  {
    FakeAdmin admin;
    auto client = RangerPolicyClient::Start(Options(dir.path()), nullptr, admin.fetcher());
    ASSERT_TRUE(client->has_policies());
  }
  const auto file = RangerPolicyClient::CacheFile(dir.path(), "hc");
  ASSERT_TRUE(std::filesystem::exists(file));
#ifndef _WIN32
  EXPECT_EQ(std::filesystem::status(file).permissions() & std::filesystem::perms::all,
            std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
#endif
  for (const auto& entry : std::filesystem::directory_iterator(dir.path())) {
    EXPECT_EQ(entry.path(), file) << "a temporary file was left behind";
  }

  // Ranger Admin is down at the restart: the cached set is enforced, with its age.
  FakeAdmin down;
  down.policy_status = 0;
  int adopted = 0;
  auto restarted = RangerPolicyClient::Start(Options(dir.path()), [&](auto) { adopted++; }, down.fetcher());
  ASSERT_TRUE(restarted->has_policies());
  EXPECT_EQ(adopted, 1);
  EXPECT_EQ(restarted->current()->policy_version(), 7);
  EXPECT_EQ(restarted->current()->user_store_version(), 5);
  EXPECT_LT(restarted->SecondsSinceAnswer(), 60.0);
  EXPECT_GE(restarted->SecondsSinceAnswer(), 0.0);

  // When it answers, it is asked only for what changed since the cached versions.
  down.policy_status = 200;
  EXPECT_TRUE(restarted->PollOnce());
  EXPECT_NE(down.urls.back().find("lastKnownUserStoreVersion=5&"), std::string::npos);
  EXPECT_EQ(adopted, 1);
}

TEST(RangerClient, IgnoresACacheItCannotUse) {
  TempDir dir;
  std::filesystem::create_directories(dir.path());
  FakeAdmin down;
  down.policy_status = 0;

  std::ofstream(RangerPolicyClient::CacheFile(dir.path(), "hc")) << "{not json";
  EXPECT_FALSE(RangerPolicyClient::Start(Options(dir.path()), nullptr, down.fetcher())->has_policies());

  std::ofstream(RangerPolicyClient::CacheFile(dir.path(), "hc"))
      << R"({"format": 99, "service": "hc", "saved_at_ms": 1, "policies": "", "roles": "", "user_store": ""})";
  EXPECT_FALSE(RangerPolicyClient::Start(Options(dir.path()), nullptr, down.fetcher())->has_policies());

  // Another service's cache, under this service's name (copied by hand): not used.
  std::ofstream(RangerPolicyClient::CacheFile(dir.path(), "hc"))
      << R"({"format": 1, "service": "other", "saved_at_ms": 1, "policies": "", "roles": "", "user_store": ""})";
  EXPECT_FALSE(RangerPolicyClient::Start(Options(dir.path()), nullptr, down.fetcher())->has_policies());
}

TEST(RangerClient, CacheFileNamesAreSafe) {
  EXPECT_EQ(RangerPolicyClient::CacheFile("/c", "../../etc/passwd").filename(),
            "ranger-policies-.._.._etc_passwd.json");
  EXPECT_EQ(RangerPolicyClient::CacheFile("/c", "../../etc/passwd").parent_path(), "/c");
}

TEST(RangerClient, PollsInTheBackgroundUntilStopped) {
  FakeAdmin admin;
  auto options = Options();
  options.poll_interval = std::chrono::milliseconds(20);
  std::atomic<int> adopted = 0;
  auto client = RangerPolicyClient::Start(options, [&](auto) { adopted++; }, admin.fetcher());
  {
    std::lock_guard lock(admin.mutex);
    admin.policy_version = 12;
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (client->current()->policy_version() != 12 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_EQ(client->current()->policy_version(), 12);
  EXPECT_EQ(adopted.load(), 2);
  client->Stop();
  const size_t calls = admin.calls();
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_EQ(admin.calls(), calls);  // stopped means stopped
}

TEST(RangerClient, RefusesOptionsItCannotUse) {
  FakeAdmin admin;
  auto options = Options();
  for (const char* bad : {"", "https:///path", "https://user@ranger.test", "https://ranger.test:65536",
                          "http://ranger.test:", "http://ranger.test/?", "http://ranger.test/#fragment"}) {
    options.url = bad;
    EXPECT_THROW(RangerPolicyClient::Start(options, nullptr, admin.fetcher()), std::invalid_argument);
  }
  EXPECT_EQ(admin.calls(), 0u);
  options.url = "https://[::1]:6182/ranger/";
  EXPECT_NO_THROW(RangerPolicyClient::Start(options, nullptr, admin.fetcher()));
  options = Options();
  options.service_name.clear();
  EXPECT_THROW(RangerPolicyClient::Start(options, nullptr, admin.fetcher()), std::invalid_argument);
  options = Options();
  options.validator = nullptr;
  EXPECT_THROW(RangerPolicyClient::Start(options, nullptr, admin.fetcher()), std::invalid_argument);
  options = Options();
  options.username = "a:b";
  EXPECT_THROW(RangerPolicyClient::Start(options, nullptr, admin.fetcher()), std::invalid_argument);
}

TEST(RangerClient, DownloadsWhichResourcesCarryTagsOnlyWhenTagPoliciesNeedThem) {
  TempDir cache;
  FakeAdmin admin;
  auto client = RangerPolicyClient::Start(Options(cache.path()), nullptr, admin.fetcher());
  ASSERT_EQ(admin.calls(), 3u);  // no tag policies: no tag download
  EXPECT_EQ(client->current()->tag_version(), -1);

  {
    std::lock_guard lock(admin.mutex);
    admin.policy_version = 8;
    admin.policy_body_override = TaggedPolicyDocument(8);
  }
  ASSERT_TRUE(client->PollOnce());
  ASSERT_EQ(admin.calls(), 7u);
  EXPECT_EQ(admin.url(6).rfind("https://ranger.test:6182/service/tags/secure/download/hc?"
                               "lastKnownVersion=-1&supportsTagDeltas=false&",
                               0),
            0u)
      << admin.url(6);
  auto set = client->current();
  EXPECT_EQ(set->tag_version(), 3);
  ASSERT_EQ(set->refused().size(), 1u);
  EXPECT_TRUE(set->refused()[0].resources[0].at("table").Matches("payroll", "u"));

  // Unchanged: asked from the version held, 304, the same set.
  ASSERT_TRUE(client->PollOnce());
  EXPECT_NE(admin.url(10).find("/tags/secure/download/hc?lastKnownVersion=3&"), std::string::npos) << admin.url(10);
  EXPECT_EQ(client->current(), set);

  // A tag download Ranger Admin refuses is an outage, not an empty set of tags.
  {
    std::lock_guard lock(admin.mutex);
    admin.policy_version = 9;
    admin.policy_body_override = TaggedPolicyDocument(9);
    admin.tags_status = 403;
  }
  EXPECT_FALSE(client->PollOnce());
  EXPECT_EQ(client->current(), set);

  // A restart while Ranger Admin is down has the tags from the cache.
  client.reset();
  {
    std::lock_guard lock(admin.mutex);
    admin.policy_status = 0;
  }
  auto restarted = RangerPolicyClient::Start(Options(cache.path()), nullptr, admin.fetcher());
  ASSERT_TRUE(restarted->has_policies());
  EXPECT_EQ(restarted->current()->tag_version(), 3);
  EXPECT_EQ(restarted->current()->refused().size(), 1u);

  // Tag policies gone: the tags are dropped, and nothing is refused.
  {
    std::lock_guard lock(admin.mutex);
    admin.policy_status = 200;
    admin.tags_status = 200;
    admin.policy_version = 10;
    admin.policy_body_override.clear();
  }
  ASSERT_TRUE(restarted->PollOnce());
  EXPECT_EQ(restarted->current()->tag_version(), -1);
  EXPECT_TRUE(restarted->current()->refused().empty());
  EXPECT_TRUE(restarted->current()->downloads().tags.empty());
}
