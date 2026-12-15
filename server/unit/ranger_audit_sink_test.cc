// The Ranger audit sink (src/authz/ranger/audit_sink.hpp) against a fake audit store: the
// documents it writes (Ranger's audit schema), Solr and Elasticsearch requests, the spool that
// keeps what an outage did not take and sends it first, what is dropped and counted, and the
// sender thread.
#include "authz/ranger/audit_sink.hpp"

#include <gtest/gtest.h>

#include <boost/json.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "platform.hpp"

namespace {

using namespace hardcharger::authz::ranger;
using hardcharger::HttpRequestOptions;
using hardcharger::HttpResponse;
namespace json = boost::json;

class TempDir {
 public:
  TempDir()
      : path_(std::filesystem::temp_directory_path() /
              ("hc_ranger_audit_" + std::to_string(hardcharger::ProcessId()) + "_" + std::to_string(counter_++))) {}
  ~TempDir() { std::filesystem::remove_all(path_); }
  const std::filesystem::path& path() const { return path_; }

 private:
  static inline int counter_ = 0;
  std::filesystem::path path_;
};

// The audit store, faked: answers with `status` (0: unreachable), records what it was sent.
struct FakeStore {
  std::mutex mutex;
  int status = 200;
  std::string answer = R"({"responseHeader": {"status": 0}})";
  struct Call {
    std::string url;
    std::string body;
    std::string content_type;
    std::vector<std::pair<std::string, std::string>> headers;
  };
  std::vector<Call> calls;

  Poster poster() {
    return [this](const std::string& url, const std::string& body, const std::string& type,
                  const HttpRequestOptions& options) {
      std::lock_guard<std::mutex> lock(mutex);
      calls.push_back({url, body, type, options.headers});
      if (status == 0) throw std::runtime_error("connection refused");
      return HttpResponse{status, answer, "", ""};
    };
  }
  // Every document the store was sent, in order (Solr bodies).
  std::vector<json::object> SolrDocuments() {
    std::lock_guard<std::mutex> lock(mutex);
    std::vector<json::object> docs;
    for (const auto& call : calls) {
      const json::value body = json::parse(call.body);  // kept: the loop reads into it
      for (const auto& doc : body.as_array()) docs.push_back(doc.as_object());
    }
    return docs;
  }
  size_t calls_made() {
    std::lock_guard<std::mutex> lock(mutex);
    return calls.size();
  }
};

AuditSinkOptions Options(const std::filesystem::path& spool = {}) {
  AuditSinkOptions options;
  options.url = "https://solr.test:8983/solr/ranger_audits/";
  options.service_name = "hc";
  options.cluster_name = "east";
  options.agent_host = "db1";
  options.flush_interval = std::chrono::milliseconds(0);
  options.batch_size = 2;
  options.spool_dir = spool;
  return options;
}

AuditEvent Event(const std::string& table, bool allowed = true, int64_t policy = 7) {
  AuditEvent event;
  event.event_time_ms = 1796635800123;  // 2026-12-07T09:30:00.123Z
  event.user = "bob";
  event.resource.parts = {{"catalog", "lake"}, {"schema", "sales"}, {"table", table}};
  event.access_type = "select";
  event.action = "SELECT";
  event.allowed = allowed;
  event.policy_id = policy;
  event.policy_version = 3;
  event.session_id = "s_1";
  event.request_data = "SELECT * FROM lake.sales." + table;
  event.repo_type = 205;
  return event;
}

}  // namespace

TEST(RangerAuditSink, WritesRangersAuditSchema) {
  AuditEvent event = Event("orders");
  event.resource.parts.emplace_back("column", "id,total");
  const auto doc = json::parse(RangerAuditSink::Document(event, Options(), "p-1", 1)).as_object();
  EXPECT_EQ(doc.at("id").as_string(), "p-1");
  EXPECT_EQ(doc.at("access").as_string(), "select");
  EXPECT_EQ(doc.at("action").as_string(), "SELECT");
  EXPECT_EQ(doc.at("enforcer").as_string(), "ranger-acl");
  EXPECT_EQ(doc.at("agent").as_string(), "hardcharger");
  EXPECT_EQ(doc.at("agentHost").as_string(), "db1");
  EXPECT_EQ(doc.at("repo").as_string(), "hc");
  EXPECT_EQ(doc.at("repoType").as_int64(), 205);
  EXPECT_EQ(doc.at("reqUser").as_string(), "bob");
  EXPECT_EQ(doc.at("resource").as_string(), "lake/sales/orders/id,total");
  EXPECT_EQ(doc.at("resType").as_string(), "@column");
  EXPECT_EQ(doc.at("result").as_int64(), 1);
  EXPECT_EQ(doc.at("policy").as_int64(), 7);
  EXPECT_EQ(doc.at("policyVersion").as_int64(), 3);
  EXPECT_EQ(doc.at("evtTime").as_string(), "2026-12-07T09:30:00.123Z");
  EXPECT_EQ(doc.at("logType").as_string(), "RangerAudit");
  EXPECT_EQ(doc.at("sess").as_string(), "s_1");
  EXPECT_EQ(doc.at("cluster").as_string(), "east");
  EXPECT_EQ(doc.at("reqData").as_string(), "SELECT * FROM lake.sales.orders");
  EXPECT_EQ(doc.at("seq_num").to_number<uint64_t>(), 1u);
  // A default deny: no deciding policy, so no version; the reason when there is one.
  AuditEvent denied = Event("orders", false, -1);
  denied.reason = "unknown or disabled user";
  denied.repo_type = -1;
  const auto deny = json::parse(RangerAuditSink::Document(denied, Options(), "p-2", 2)).as_object();
  EXPECT_EQ(deny.at("result").as_int64(), 0);
  EXPECT_EQ(deny.at("policy").as_int64(), -1);
  EXPECT_FALSE(deny.contains("policyVersion"));
  EXPECT_FALSE(deny.contains("repoType"));
  EXPECT_EQ(deny.at("reason").as_string(), "unknown or disabled user");
}

TEST(RangerAuditSink, PostsBatchesToSolr) {
  FakeStore store;
  AuditSinkOptions options = Options();
  options.username = "audit";
  options.password = "pw";
  auto sink = RangerAuditSink::Start(options, store.poster());
  for (const char* table : {"a", "b", "c"}) sink->Submit(Event(table));
  EXPECT_TRUE(sink->Flush());
  ASSERT_EQ(store.calls_made(), 2u);  // batch_size 2
  EXPECT_EQ(store.calls[0].url, "https://solr.test:8983/solr/ranger_audits/update?commitWithin=5000");
  EXPECT_EQ(store.calls[0].content_type, "application/json");
  ASSERT_EQ(store.calls[0].headers.size(), 1u);
  EXPECT_EQ(store.calls[0].headers[0].first, "Authorization");
  const auto docs = store.SolrDocuments();
  ASSERT_EQ(docs.size(), 3u);
  EXPECT_EQ(docs[2].at("resource").as_string(), "lake/sales/c");
  EXPECT_NE(docs[0].at("id").as_string(), docs[1].at("id").as_string());
  EXPECT_EQ(sink->stats().sent, 3u);
  EXPECT_EQ(sink->stats().queued, 0u);
}

TEST(RangerAuditSink, PostsBulkToElasticsearch) {
  FakeStore store;
  store.answer = R"({"errors": false, "items": []})";
  AuditSinkOptions options = Options();
  options.url = "https://es.test:9200/ranger_audits";
  options.destination = AuditDestination::kElasticsearch;
  auto sink = RangerAuditSink::Start(options, store.poster());
  sink->Submit(Event("orders"));
  EXPECT_TRUE(sink->Flush());
  ASSERT_EQ(store.calls_made(), 1u);
  EXPECT_EQ(store.calls[0].url, "https://es.test:9200/ranger_audits/_bulk");
  EXPECT_EQ(store.calls[0].content_type, "application/x-ndjson");
  const std::string& body = store.calls[0].body;
  const auto newline = body.find('\n');
  const auto action = json::parse(body.substr(0, newline)).as_object();
  const auto doc = json::parse(body.substr(newline + 1, body.find('\n', newline + 1) - newline - 1)).as_object();
  EXPECT_EQ(action.at("index").as_object().at("_id"), doc.at("id"));
  EXPECT_EQ(body.back(), '\n');

  // Per-document answers: a retryable one keeps the batch; a refused one is dropped.
  store.answer = R"({"errors": true, "items": [{"index": {"status": 429}}]})";
  sink->Submit(Event("orders"));
  EXPECT_FALSE(sink->Flush());
  store.answer = R"({"errors": true, "items": [{"index": {"status": 400}}]})";
  sink->Submit(Event("orders"));
  EXPECT_TRUE(sink->Flush());
  EXPECT_EQ(sink->stats().dropped, 2u);  // no spool: the 429 batch was lost too
  EXPECT_EQ(sink->stats().sent, 1u);
}

TEST(RangerAuditSink, SpoolsWhatAnOutageDidNotTakeAndSendsItFirst) {
  TempDir dir;
  FakeStore store;
  store.status = 0;
  auto sink = RangerAuditSink::Start(Options(dir.path()), store.poster());
  for (const char* table : {"a", "b", "c"}) sink->Submit(Event(table));
  EXPECT_FALSE(sink->Flush());
  // The first batch was tried; the second went straight to the spool.
  EXPECT_EQ(store.calls_made(), 1u);
  EXPECT_EQ(sink->stats().spooled, 3u);
  const auto file = RangerAuditSink::SpoolFile(dir.path(), "hc");
  ASSERT_TRUE(std::filesystem::exists(file));
#ifndef _WIN32  // Windows has no mode bits: the data directory's ACL guards the spool there
  EXPECT_EQ(std::filesystem::status(file).permissions() & std::filesystem::perms::all,
            std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
#endif

  // A restart while it is down: the spool is still there, and counted.
  sink->Stop();
  sink = RangerAuditSink::Start(Options(dir.path()), store.poster());
  EXPECT_GE(sink->stats().spool_bytes, 1u);

  store.status = 200;
  {
    std::lock_guard<std::mutex> lock(store.mutex);
    store.calls.clear();
  }
  sink->Submit(Event("d"));
  EXPECT_TRUE(sink->Flush());
  const auto docs = store.SolrDocuments();
  ASSERT_EQ(docs.size(), 4u);
  EXPECT_EQ(docs[0].at("resource").as_string(), "lake/sales/a");  // the spool, oldest first
  EXPECT_EQ(docs[3].at("resource").as_string(), "lake/sales/d");
  EXPECT_FALSE(std::filesystem::exists(file));
  EXPECT_EQ(sink->stats().spool_bytes, 0u);
}

TEST(RangerAuditSink, KeepsTheRestOfTheSpoolWhenItFailsPartWay) {
  TempDir dir;
  FakeStore store;
  int answered = 0;  // before the sink: its last flush (Stop) still posts through `flaky`
  store.status = 503;
  auto sink = RangerAuditSink::Start(Options(dir.path()), store.poster());
  for (const char* table : {"a", "b", "c", "d"}) sink->Submit(Event(table));
  EXPECT_FALSE(sink->Flush());
  EXPECT_EQ(sink->stats().spooled, 4u);
  // The store takes one batch, then fails again.
  Poster flaky = [&](const std::string& url, const std::string& body, const std::string& type,
                     const HttpRequestOptions& options) {
    if (answered++ == 0) return store.poster()(url, body, type, options);
    throw std::runtime_error("down again");
  };
  sink->Stop();
  store.status = 200;
  sink = RangerAuditSink::Start(Options(dir.path()), flaky);
  EXPECT_FALSE(sink->Flush());
  std::ifstream in(RangerAuditSink::SpoolFile(dir.path(), "hc"));
  std::vector<std::string> left;
  for (std::string line; std::getline(in, line);) left.push_back(line);
  ASSERT_EQ(left.size(), 2u);
  EXPECT_EQ(json::parse(left[0]).as_object().at("resource").as_string(), "lake/sales/c");
}

TEST(RangerAuditSink, DropsAndCountsWhatItCannotKeep) {
  FakeStore store;
  store.status = 0;
  AuditSinkOptions options = Options();  // no spool
  options.queue_capacity = 2;
  auto sink = RangerAuditSink::Start(options, store.poster());
  for (const char* table : {"a", "b", "c"}) sink->Submit(Event(table));
  EXPECT_EQ(sink->stats().dropped, 1u);  // the queue was full
  EXPECT_FALSE(sink->Flush());
  EXPECT_EQ(sink->stats().dropped, 3u);  // not taken, nowhere to spool
  EXPECT_EQ(sink->stats().post_failures, 1u);

  // A spool past its limit keeps what fits.
  TempDir dir;
  options = Options(dir.path());
  options.spool_max_bytes = 600;
  sink = RangerAuditSink::Start(options, store.poster());
  for (const char* table : {"a", "b", "c"}) sink->Submit(Event(table));
  EXPECT_FALSE(sink->Flush());
  const auto stats = sink->stats();
  EXPECT_GE(stats.spooled, 1u);
  EXPECT_EQ(stats.spooled + stats.dropped, 3u);
  EXPECT_LT(stats.spool_bytes, 601u);

  // A store that refuses the documents themselves (400): dropped, not retried forever.
  store.status = 400;
  sink = RangerAuditSink::Start(Options(), store.poster());
  sink->Submit(Event("a"));
  EXPECT_TRUE(sink->Flush());
  EXPECT_EQ(sink->stats().dropped, 1u);

  // After Stop.
  sink->Stop();
  sink->Submit(Event("a"));
  EXPECT_EQ(sink->stats().dropped, 2u);
}

TEST(RangerAuditSink, TheSenderFlushesOnItsOwnAndStopSendsWhatIsLeft) {
  FakeStore store;
  AuditSinkOptions options = Options();
  options.flush_interval = std::chrono::milliseconds(20);
  options.batch_size = 100;
  auto sink = RangerAuditSink::Start(options, store.poster());
  sink->Submit(Event("a"));
  for (int i = 0; i < 200 && sink->stats().sent == 0; i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  EXPECT_EQ(sink->stats().sent, 1u);

  options.flush_interval = std::chrono::hours(1);
  sink = RangerAuditSink::Start(options, store.poster());
  sink->Submit(Event("b"));
  sink->Stop();
  EXPECT_EQ(sink->stats().sent, 1u);
  // Submits from many threads while the sender runs.
  options.flush_interval = std::chrono::milliseconds(1);
  options.batch_size = 7;
  sink = RangerAuditSink::Start(options, store.poster());
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; t++) {
    threads.emplace_back([&] {
      for (int i = 0; i < 250; i++) sink->Submit(Event("t"));
    });
  }
  for (auto& thread : threads) thread.join();
  sink->Stop();
  EXPECT_EQ(sink->stats().sent, 1000u);
}

TEST(RangerAuditSink, RefusesOptionsItCannotUse) {
  AuditSinkOptions options = Options();
  for (const char* bad : {"", "https://user@solr.test/solr", "https://solr.test/?q=value", "https://solr.test/#"}) {
    options.url = bad;
    EXPECT_THROW(RangerAuditSink::Start(options), std::invalid_argument);
  }
  options = Options();
  options.batch_size = 0;
  EXPECT_THROW(RangerAuditSink::Start(options), std::invalid_argument);
  options = Options();
  options.username = "a:b";
  EXPECT_THROW(RangerAuditSink::Start(options), std::invalid_argument);
}
