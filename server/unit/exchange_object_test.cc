// The exchange through object storage (exchange_object.hpp), on a local directory as the store.
#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <set>
#include <thread>

#include "duckdb.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "exchange.hpp"
#include "exchange_object.hpp"
#include "exchange_operators.hpp"
#include "platform.hpp"

namespace dd = duckdb;
using namespace hardcharger::exchange;
using namespace std::chrono_literals;

namespace {

std::string TempDir(const std::string& name) {
  auto dir = std::filesystem::temp_directory_path() / ("hc-objx-" + name + "-" + std::to_string(hardcharger::ProcessId()));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  return dir.string();
}

using Rows = std::vector<std::vector<dd::Value>>;
Rows Collect(dd::Connection& con, const std::string& sql) {
  auto r = con.Query(sql);
  if (r->HasError()) throw std::runtime_error(r->GetError());
  Rows rows;
  while (auto chunk = r->Fetch()) {
    for (dd::idx_t i = 0; i < chunk->size(); ++i) {
      std::vector<dd::Value> row;
      for (dd::idx_t c = 0; c < chunk->ColumnCount(); ++c) row.push_back(chunk->GetValue(c, i));
      rows.push_back(std::move(row));
    }
  }
  return rows;
}

// A transport that must never be used: in object-storage mode nothing crosses between nodes.
class NoTransport : public Transport {
 public:
  explicit NoTransport(NodeId self) : self_(self) {}
  NodeId self() const override { return self_; }
  void Send(NodeId, Frame) override { sends++; }
  std::atomic<uint64_t> sends{0};

 private:
  NodeId self_;
};

// One "node": its own DuckDB and ExchangeNode, with no network at all.
struct Node {
  explicit Node(NodeId id) : transport(id) {
    dd::DBConfig config;
    config.SetOptionByName("threads", dd::Value::BIGINT(4));
    config.SetOptionByName("temp_directory", dd::Value(TempDir("node" + std::to_string(id))));
    db = std::make_unique<dd::DuckDB>(nullptr, &config);
    node = std::make_unique<ExchangeNode>(transport, &dd::BufferManager::GetBufferManager(*db->instance));
    AttachExchange(*db->instance, node.get());
  }
  ~Node() { DetachExchange(*db->instance); }
  // Runs `select` as task `task` attempt `attempt` of the exchange; returns rows written.
  int64_t Produce(ExchangeSpec spec, std::vector<dd::idx_t> keys, const std::string& select,
                  std::shared_ptr<ObjectRoute> route) {
    spec.object = route;
    RegisterSink(*db->instance, SinkSpec{spec, keys, 64 << 10});
    dd::Connection c(*db);
    AuthorizeExchangeStage(*c.context, spec.key.statement);
    auto set = c.Query("SET hardcharger_exchange_sink = '" + spec.key.ToString() + "'");
    if (set->HasError()) throw std::runtime_error(set->GetError());
    auto rows = Collect(c, select);
    if (!rows.empty()) throw std::runtime_error("the sink answered rows");
    auto out = node->FindOutbound(spec.key);
    const auto sent = static_cast<int64_t>(out->rows_sent());
    node->Release(spec.key);
    UnregisterSink(*db->instance, spec.key);
    return sent;
  }
  Rows Consume(ExchangeSpec spec, std::shared_ptr<ObjectRoute> route, const std::string& select) {
    spec.object = route;
    node->OpenInbound(spec);
    dd::Connection c(*db);
    AuthorizeExchangeStage(*c.context, spec.key.statement);
    std::string sql = select;
    const std::string scan = "hardcharger_exchange_scan('" + spec.key.statement + "', " + std::to_string(spec.key.exchange) + ")";
    for (size_t at; (at = sql.find("{x}")) != std::string::npos;) sql.replace(at, 3, scan);
    try {
      auto rows = Collect(c, sql);
      node->Release(spec.key);
      return rows;
    } catch (...) {
      node->Release(spec.key);
      throw;
    }
  }
  NoTransport transport;
  std::unique_ptr<dd::DuckDB> db;
  std::unique_ptr<ExchangeNode> node;
};

std::shared_ptr<ObjectRoute> Route(std::shared_ptr<ObjectStore> store, const std::string& prefix, Node& node,
                                   uint32_t task = 0, uint32_t attempt = 0, uint32_t consumer = 0) {
  auto r = std::make_shared<ObjectRoute>();
  r->store = std::move(store);
  r->prefix = prefix;
  r->task = task;
  r->attempt = attempt;
  r->consumer = consumer;
  r->database = node.db->instance.get();
  r->writer_version = "test";
  r->wait = 20s;
  return r;
}

// Rows of every kind the Arrow round trip must keep (DuckDB-only types included), task t's share.
std::string Producer(uint32_t task, uint32_t tasks, int64_t rows) {
  return "SELECT i AS id, i % 5003 AS k, 'r' || i AS s, "
         "CASE WHEN i % 11 = 0 THEN NULL ELSE (i * 7)::DECIMAL(15,2) / 100 END AS d, "
         "(i::HUGEINT * 1000000000000000000::HUGEINT) AS h, (i % 200)::UTINYINT AS u8, "
         "DATE '2020-01-01' + (i % 1000)::INTEGER AS dt, "
         "TIMESTAMPTZ '2024-03-10 01:30:00+00' + to_seconds(i) AS ts, "
         "TIME '10:11:12' AS tm, INTERVAL (i % 40) DAY + INTERVAL 3 HOUR AS iv, "
         "i % 2 = 0 AS b, "
         "CASE WHEN i % 13 = 0 THEN NULL ELSE [i, i + 1] END AS l, {'a': i, 'b': 's' || (i % 3)} AS st, "
         "md5(i::VARCHAR)::UUID AS id2, (i % 3)::VARCHAR::ENUM('0', '1', '2') AS e, "
         "MAP {'k': i} AS m, i::VARCHAR::BLOB AS bl "
         "FROM range(" + std::to_string(task) + ", " + std::to_string(rows) + ", " + std::to_string(tasks) + ") t(i)";
}

// The same rows' checksum on one database (the oracle).
const char* kChecksum =
    "SELECT count(*), sum(id), count(DISTINCT k), sum(hash(id, k, s, d, h, u8, dt, ts, tm, iv, b, l, st, id2, e, m, bl)) "
    "FROM ";

ExchangeSpec Spec(Node& any, const std::string& statement, uint32_t partitions, uint32_t tasks, uint32_t consumers) {
  dd::Connection c(*any.db);
  auto r = c.Query(Producer(0, 1, 1) + " LIMIT 0");
  if (r->HasError()) throw std::runtime_error(r->GetError());
  ExchangeSpec spec;
  spec.key = {statement, 1};
  spec.partitions = partitions;
  spec.owners = ContiguousOwners(partitions, consumers);
  for (uint32_t t = 0; t < tasks; ++t) spec.senders.push_back(t);
  for (dd::idx_t i = 0; i < r->ColumnCount(); ++i) {
    spec.names.push_back(r->ColumnName(i).GetIdentifierName());
    spec.types.push_back(r->GetTypes()[i]);
  }
  return spec;
}

std::map<uint32_t, uint32_t> AllAttempt(uint32_t tasks, uint32_t attempt) {
  std::map<uint32_t, uint32_t> m;
  for (uint32_t t = 0; t < tasks; ++t) m[t] = attempt;
  return m;
}

// Runs consumers 0..C-1 on `nodes`, checksum over the union of what they read (rows land in a temp table each).
std::vector<dd::Value> ConsumeAll(std::vector<std::unique_ptr<Node>>& nodes, const ExchangeSpec& spec,
                                  std::shared_ptr<ObjectStore> store, const std::string& prefix, uint32_t consumers,
                                  std::chrono::milliseconds wait = 20s) {
  std::vector<std::future<Rows>> futures;
  for (uint32_t c = 0; c < consumers; ++c) {
    futures.push_back(std::async(std::launch::async, [&, c] {
      auto route = Route(store, prefix, *nodes[c], 0, 0, c);
      route->wait = wait;
      return nodes[c]->Consume(spec, route, "SELECT * FROM {x}");
    }));
  }
  std::vector<Rows> parts;
  std::string error;
  for (auto& f : futures) {
    try {
      parts.push_back(f.get());
    } catch (const std::exception& e) {
      if (error.empty()) error = e.what();
    }
  }
  if (!error.empty()) throw std::runtime_error(error);
  // Every key on one consumer only; then the checksum over all rows in one database.
  std::map<int64_t, size_t> key_owner;
  dd::DuckDB oracle(nullptr);
  dd::Connection con(oracle);
  auto describe = Collect(con, "DESCRIBE " + Producer(0, 1, 1));
  std::string columns;
  for (size_t i = 0; i < describe.size(); ++i)
    columns += (i ? ", " : "") + describe[i][0].ToString() + " " + describe[i][1].ToString();
  if (con.Query("CREATE TABLE got (" + columns + ")")->HasError()) throw std::runtime_error("create");
  dd::Appender appender(con, "got");
  for (size_t c = 0; c < parts.size(); ++c) {
    for (auto& row : parts[c]) {
      auto [it, inserted] = key_owner.emplace(row[1].GetValue<int64_t>(), c);
      if (it->second != c) throw std::runtime_error("key on two consumers");
      appender.BeginRow();
      for (auto& v : row) appender.Append(v);
      appender.EndRow();
    }
  }
  appender.Close();
  return Collect(con, std::string(kChecksum) + "got")[0];
}

std::vector<dd::Value> Expected(int64_t rows, uint32_t tasks) {
  dd::DuckDB db(nullptr);
  dd::Connection con(db);
  std::string all;
  for (uint32_t t = 0; t < tasks; ++t) all += (t ? " UNION ALL " : "") + Producer(t, tasks, rows);
  return Collect(con, std::string(kChecksum) + "(" + all + ")")[0];
}

}  // namespace

TEST(ObjectExchange, EveryRowArrivesExactlyOnceThroughObjectStorageWithEveryType) {
  // 3 producing tasks, 2 consumers, 12 partitions; nothing crosses between the nodes.
  const auto dir = TempDir("once");
  auto store = MakeLocalObjectStore(dir);
  std::vector<std::unique_ptr<Node>> nodes;
  for (NodeId n = 0; n < 3; ++n) nodes.push_back(std::make_unique<Node>(n));
  const auto prefix = ExchangePrefix(NewStatementPrefix(), 1);
  auto spec = Spec(*nodes[0], "once", 12, 3, 2);
  const int64_t rows = 300000;
  int64_t written = 0;
  for (uint32_t t = 0; t < 3; ++t)
    written += nodes[t]->Produce(spec, {1}, Producer(t, 3, rows), Route(store, prefix, *nodes[t], t, 0));
  EXPECT_EQ(written, rows);
  // One object and one marker per task, nothing else yet.
  auto names = store->List(prefix);
  EXPECT_EQ(names.size(), 6u) << ::testing::PrintToString(names);
  WriteManifest(*store, prefix, AllAttempt(3, 0));
  EXPECT_EQ(ConsumeAll(nodes, spec, store, prefix, 2), Expected(rows, 3));
  for (auto& n : nodes) EXPECT_EQ(n->transport.sends.load(), 0u);
  // One range read per task per consumer (contiguous partitions), plus the manifest and the markers.
  store->RemovePrefix(prefix.substr(0, prefix.find('/')));
  EXPECT_TRUE(store->List("").empty());
}

TEST(ObjectExchange, OnlyTheAttemptTheManifestNamesIsReadWhenAttemptsAreDuplicatedOrFailed) {
  const auto dir = TempDir("attempts");
  auto store = MakeLocalObjectStore(dir);
  std::vector<std::unique_ptr<Node>> nodes;
  for (NodeId n = 0; n < 3; ++n) nodes.push_back(std::make_unique<Node>(n));
  const auto prefix = ExchangePrefix(NewStatementPrefix(), 1);
  auto spec = Spec(*nodes[0], "attempts", 8, 2, 2);
  const int64_t rows = 100000;
  // Task 0: attempt 0 and attempt 1 both commit (a speculative duplicate); task 1: attempt 0 fails before it
  // commits (its statement errors part way), attempt 1 commits.
  nodes[0]->Produce(spec, {1}, Producer(0, 2, rows), Route(store, prefix, *nodes[0], 0, 0));
  nodes[1]->Produce(spec, {1}, Producer(0, 2, rows), Route(store, prefix, *nodes[1], 0, 1));
  EXPECT_THROW(nodes[2]->Produce(spec, {1},
                                 "SELECT * FROM (" + Producer(1, 2, rows) + ") WHERE CASE WHEN id > 90000 THEN error('boom') ELSE true END",
                                 Route(store, prefix, *nodes[2], 1, 0)),
               std::exception);
  EXPECT_EQ(store->Get(MarkerName(prefix, 1, 0)), std::nullopt) << "a failed attempt committed";
  nodes[0]->Produce(spec, {1}, Producer(1, 2, rows), Route(store, prefix, *nodes[0], 1, 1));
  WriteManifest(*store, prefix, {{0, 1}, {1, 1}});
  EXPECT_EQ(ConsumeAll(nodes, spec, store, prefix, 2), Expected(rows, 2));
  // The manifest could as well have named task 0's first attempt: same rows, once.
  WriteManifest(*store, prefix, {{0, 0}, {1, 1}});
  EXPECT_EQ(ConsumeAll(nodes, spec, store, prefix, 2), Expected(rows, 2));
}

TEST(ObjectExchange, AConsumerWaitsForTheManifestAndNamesTheTasksThatNeverCommitted) {
  const auto dir = TempDir("barrier");
  auto store = MakeLocalObjectStore(dir);
  std::vector<std::unique_ptr<Node>> nodes;
  for (NodeId n = 0; n < 2; ++n) nodes.push_back(std::make_unique<Node>(n));
  const auto prefix = ExchangePrefix(NewStatementPrefix(), 1);
  auto spec = Spec(*nodes[0], "barrier", 4, 3, 1);
  nodes[1]->Produce(spec, {1}, Producer(1, 3, 3000), Route(store, prefix, *nodes[1], 1, 0));
  const auto began = std::chrono::steady_clock::now();
  try {
    ConsumeAll(nodes, spec, store, prefix, 1, 400ms);
    FAIL() << "no error";
  } catch (const std::exception& e) {
    const std::string m = e.what();
    EXPECT_NE(m.find("did not finish within 0 seconds"), std::string::npos) << m;
    EXPECT_NE(m.find("tasks with no committed output: 0, 2"), std::string::npos) << m;
  }
  EXPECT_LT(std::chrono::steady_clock::now() - began, 5s);
  // The manifest arriving while the consumer waits releases it.
  nodes[0]->Produce(spec, {1}, Producer(0, 3, 3000), Route(store, prefix, *nodes[0], 0, 0));
  nodes[0]->Produce(spec, {1}, Producer(2, 3, 3000), Route(store, prefix, *nodes[0], 2, 0));
  auto later = std::async(std::launch::async, [&] {
    std::this_thread::sleep_for(300ms);
    WriteManifest(*store, prefix, AllAttempt(3, 0));
  });
  EXPECT_EQ(ConsumeAll(nodes, spec, store, prefix, 1), Expected(3000, 3));
  later.get();
}

TEST(ObjectExchange, AnObjectOfAnotherFormatVersionFailsTheConsumerSayingSo) {
  const auto dir = TempDir("version");
  auto store = MakeLocalObjectStore(dir);
  std::vector<std::unique_ptr<Node>> nodes;
  for (NodeId n = 0; n < 2; ++n) nodes.push_back(std::make_unique<Node>(n));
  const auto prefix = ExchangePrefix(NewStatementPrefix(), 1);
  auto spec = Spec(*nodes[0], "version", 4, 2, 1);
  nodes[0]->Produce(spec, {1}, Producer(0, 2, 2000), Route(store, prefix, *nodes[0], 0, 0));
  auto newer = Route(store, prefix, *nodes[1], 1, 0);
  newer->format_version = 2;
  newer->writer_version = "9.9.9";
  nodes[1]->Produce(spec, {1}, Producer(1, 2, 2000), newer);
  WriteManifest(*store, prefix, AllAttempt(2, 0));
  try {
    ConsumeAll(nodes, spec, store, prefix, 1);
    FAIL() << "no error";
  } catch (const std::exception& e) {
    const std::string m = e.what();
    EXPECT_NE(m.find("task 1 wrote its rows in exchange object format version 2 (server 9.9.9)"), std::string::npos) << m;
    EXPECT_NE(m.find("reads version 1"), std::string::npos) << m;
  }
}

TEST(ObjectExchange, AMarkerWhoseCountsDisagreeWithTheObjectFailsTheExchange) {
  const auto dir = TempDir("counts");
  auto store = MakeLocalObjectStore(dir);
  std::vector<std::unique_ptr<Node>> nodes;
  nodes.push_back(std::make_unique<Node>(0));
  const auto prefix = ExchangePrefix(NewStatementPrefix(), 1);
  auto spec = Spec(*nodes[0], "counts", 4, 1, 1);
  nodes[0]->Produce(spec, {1}, Producer(0, 1, 5000), Route(store, prefix, *nodes[0], 0, 0));
  // Tamper: claim one row more in partition 2.
  auto marker = *store->Get(MarkerName(prefix, 0, 0));
  auto at = marker.find("\"partitions\":[");
  ASSERT_NE(at, std::string::npos);
  // the third entry: [offset,length,rows,batches]
  size_t entry = at + 14;
  for (int i = 0; i < 2; ++i) entry = marker.find('[', entry + 1);
  size_t rows_at = entry;
  for (int i = 0; i < 2; ++i) rows_at = marker.find(',', rows_at + 1);
  const size_t rows_end = marker.find(',', rows_at + 1);
  const auto rows = std::stoull(marker.substr(rows_at + 1, rows_end - rows_at - 1));
  marker.replace(rows_at + 1, rows_end - rows_at - 1, std::to_string(rows + 1));
  std::filesystem::remove(std::filesystem::path(dir) / MarkerName(prefix, 0, 0));
  store->Put(MarkerName(prefix, 0, 0), marker);
  WriteManifest(*store, prefix, AllAttempt(1, 0));
  try {
    ConsumeAll(nodes, spec, store, prefix, 1);
    FAIL() << "no error";
  } catch (const std::exception& e) {
    const std::string m = e.what();
    EXPECT_NE(m.find("partition 2: task 0 wrote " + std::to_string(rows + 1) + " rows"), std::string::npos) << m;
  }
}

TEST(ObjectExchange, TheSweeperRemovesOnlyOldStatementPrefixes) {
  const auto dir = TempDir("sweep");
  auto store = MakeLocalObjectStore(dir);
  const auto fresh = NewStatementPrefix();
  store->Put(fresh + "/x1/manifest.json", "{}");
  // An old prefix: created an hour and a bit ago.
  char created[17];
  std::snprintf(created, sizeof(created), "%llx",
                static_cast<unsigned long long>(std::chrono::duration_cast<std::chrono::seconds>(
                                                    std::chrono::system_clock::now().time_since_epoch()).count() - 4000));
  const std::string old = std::string("hcx-") + created + "-" + std::string(32, 'a');
  ASSERT_GT(StatementPrefixCreated(old), 0);
  store->Put(old + "/x1/t0/a0.arrows", "x");
  store->Put(old + "/x1/t0/a0.commit", "x");
  store->Put("not-ours/file", "x");
  EXPECT_EQ(SweepOldPrefixes(*store, std::chrono::hours(1)), 1u + 2 + 1 + 1);  // remove_all counts directories too
  auto left = store->List("");
  EXPECT_EQ(left, (std::vector<std::string>{fresh + "/x1/manifest.json", "not-ours/file"}));
  // Prefixes are not guessable: 128 random bits, never the same twice.
  std::set<std::string> seen;
  for (int i = 0; i < 1000; ++i) EXPECT_TRUE(seen.insert(NewStatementPrefix()).second);
}

TEST(ObjectExchange, NoStatementCanReadListOrWriteTheExchangeLocation) {
  const auto dir = TempDir("guard");
  auto store = MakeLocalObjectStore(dir);
  store->Put("hcx-1-x/x1/t0/a0.arrows", "secret rows");
  dd::DuckDB db(nullptr);
  GuardExchangeLocation(*db.instance, dir);
  dd::Connection con(db);
  for (const std::string sql :
       {"SELECT * FROM read_text('" + dir + "/hcx-1-x/x1/t0/a0.arrows')", "SELECT * FROM read_blob('" + dir + "/**')",
        "SELECT * FROM glob('" + dir + "/*')", "COPY (SELECT 1) TO '" + dir + "/planted.csv'",
        "SELECT * FROM read_text('" + dir + "/../" + std::filesystem::path(dir).filename().string() + "/hcx-1-x/x1/t0/a0.arrows')"}) {
    auto r = con.Query(sql);
    ASSERT_TRUE(r->HasError()) << sql;
    EXPECT_NE(r->GetError().find("internal to the cluster"), std::string::npos) << sql << ": " << r->GetError();
  }
  // The exchange's own store still works.
  EXPECT_EQ(store->Get("hcx-1-x/x1/t0/a0.arrows"), std::optional<std::string>("secret rows"));
  EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(dir) / "planted.csv"));
}

TEST(ObjectExchange, NoStatementReachesTheLocationThroughAnotherSpellingOfIt) {
  // An object-store location, named the way another extension or endpoint spells the same objects: the guard
  // refuses every one before any extension is asked (none is loaded here).
  for (const auto& [location, path] : std::vector<std::pair<std::string, std::string>>{
           {"azure://container/prefix", "abfss://container@acct.dfs.core.windows.net/prefix/hcx-1/x.arrows"},
           {"azure://container/prefix", "az://acct.blob.core.windows.net/container/prefix/hcx-1/x.arrows"},
           {"azure://container/prefix", "https://acct.blob.core.windows.net/container/prefix/hcx-1/x.arrows"},
           {"s3://bucket/exchange", "https://bucket.s3.amazonaws.com/exchange/hcx-1/x.arrows"},
           {"s3://bucket/exchange", "s3://bucket/other/../exchange/hcx-1/x.arrows"},
           {"gs://bucket/exchange", "https://storage.googleapis.com/bucket/exchange/hcx-1/x.arrows"}}) {
    dd::DBConfig config;
    config.SetOptionByName("autoinstall_known_extensions", dd::Value::BOOLEAN(false));
    config.SetOptionByName("autoload_known_extensions", dd::Value::BOOLEAN(false));
    dd::DuckDB db(nullptr, &config);
    GuardExchangeLocation(*db.instance, location);
    dd::Connection con(db);
    auto r = con.Query("SELECT * FROM read_text('" + path + "')");
    ASSERT_TRUE(r->HasError()) << path;
    EXPECT_NE(r->GetError().find("internal to the cluster"), std::string::npos) << path << ": " << r->GetError();
  }
}

TEST(ObjectExchange, TheLocationIsGuardedUnderEverySpellingOfIt) {
  using hardcharger::exchange::ExchangeLocationCovers;
  // Object storage: scheme aliases, the providers' https endpoints, Azure's account forms, case of the bucket,
  // repeated and trailing slashes, "." and ".." segments, %-escapes.
  const std::string s3 = "s3://Bucket/exchange/";
  for (const std::string path : {"s3://bucket/exchange/x", "s3a://bucket//exchange/x", "S3N://BUCKET/exchange",
                                 "s3://bucket/other/../exchange/x", "s3://bucket/./exchange/x", "s3://bucket/exchange/../exchange/x",
                                 "s3://bucket/%65xchange/x", "https://bucket.s3.amazonaws.com/exchange/x",
                                 "https://bucket.s3.us-east-1.amazonaws.com/exchange/x",
                                 "https://s3.us-east-1.amazonaws.com/bucket/exchange/x", "s3://bucket/exchange/../other",
                                 // GCS, R2 and S3-compatible stores answer s3:// with an S3 secret's ENDPOINT, and
                                 // a gs:// or r2:// secret can point elsewhere: one bucket name, one guard.
                                 "gs://bucket/exchange/x", "gcs://BUCKET/exchange/x", "r2://bucket/exchange/x",
                                 "https://storage.googleapis.com/bucket/exchange/x",
                                 "https://acct.r2.cloudflarestorage.com/bucket/exchange/x"}) {
    EXPECT_TRUE(ExchangeLocationCovers(s3, path)) << path;
  }
  EXPECT_TRUE(ExchangeLocationCovers("gs://bucket/exchange", "s3://bucket/exchange/x"));
  EXPECT_TRUE(ExchangeLocationCovers("r2://bucket/exchange", "s3a://bucket/exchange/x"));
  for (const std::string path : {"s3://bucket/exchange2/x", "s3://bucket/other/x", "s3://other/exchange/x", "gs://other/exchange/x",
                                 "azure://bucket/exchange/x"}) {
    EXPECT_FALSE(ExchangeLocationCovers(s3, path)) << path;
  }
  const std::string az = "azure://container/prefix";
  for (const std::string path : {"az://container/prefix/x", "az://acct.blob.core.windows.net/container/prefix/x",
                                 "azure://acct.dfs.core.windows.net/container/prefix/x",
                                 "abfss://container@acct.dfs.core.windows.net/prefix/x",
                                 "abfss://acct.dfs.core.windows.net/container/prefix/x",
                                 "https://acct.blob.core.windows.net/container/prefix/x"}) {
    EXPECT_TRUE(ExchangeLocationCovers(az, path)) << path;
  }
  EXPECT_TRUE(ExchangeLocationCovers("abfss://container@acct.dfs.core.windows.net/prefix", "azure://container/prefix/x"));
  EXPECT_FALSE(ExchangeLocationCovers(az, "az://acct.blob.core.windows.net/other/prefix/x"));
  EXPECT_TRUE(ExchangeLocationCovers("gs://b/p", "https://storage.googleapis.com/b/p/x"));
  EXPECT_TRUE(ExchangeLocationCovers("gcs://b/p", "gs://b/p/x"));
  // A local directory: "..", a trailing slash, file://, a link to it and (on macOS and Windows) another case.
  const auto dir = TempDir("guard-spellings");
  const auto location = (std::filesystem::path(dir) / "Exchange").string();
  std::filesystem::create_directories(location);
  EXPECT_TRUE(ExchangeLocationCovers(location, location + "/../Exchange/x"));
  EXPECT_TRUE(ExchangeLocationCovers(location + "/", "file://" + location + "/x"));
  EXPECT_FALSE(ExchangeLocationCovers(location, location + "2/x"));
  const auto link = (std::filesystem::path(dir) / "via-link").string();
  std::filesystem::create_directory_symlink(location, link);
  EXPECT_TRUE(ExchangeLocationCovers(location, link + "/x"));
#if defined(__APPLE__) || defined(_WIN32)
  std::string upper = location;
  for (auto& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  EXPECT_TRUE(ExchangeLocationCovers(location, upper + "/x"));
#endif
}

TEST(ObjectExchange, Throughput) {
  // HC_OBJX_BENCH=1: rows through a local-directory store vs the loopback push exchange, laptop numbers.
  if (!std::getenv("HC_OBJX_BENCH")) GTEST_SKIP() << "set HC_OBJX_BENCH=1";
  const int64_t rows = std::getenv("HC_OBJX_ROWS") ? std::stoll(std::getenv("HC_OBJX_ROWS")) : 6000000;
  const auto dir = TempDir("bench");
  auto store = MakeLocalObjectStore(dir);
  std::vector<std::unique_ptr<Node>> nodes;
  for (NodeId n = 0; n < 2; ++n) nodes.push_back(std::make_unique<Node>(n));
  const std::string producer_sql = "SELECT i AS id, i % 100003 AS k, (i * 7)::DECIMAL(15,2) AS price, 'comment ' || (i % 977) AS s, "
                                   "DATE '1995-01-01' + (i % 2000)::INTEGER AS d FROM range({t}, " + std::to_string(rows) + ", 2) t(i)";
  ExchangeSpec spec;
  spec.key = {"bench", 1};
  spec.partitions = 16;
  spec.owners = ContiguousOwners(16, 2);
  spec.senders = {0, 1};
  spec.types = {dd::LogicalType::BIGINT, dd::LogicalType::BIGINT, dd::LogicalType::DECIMAL(15, 2),
                dd::LogicalType::VARCHAR, dd::LogicalType::DATE};
  spec.names = {"id", "k", "price", "s", "d"};
  const auto prefix = ExchangePrefix(NewStatementPrefix(), 1);
  auto t0 = std::chrono::steady_clock::now();
  std::vector<std::future<int64_t>> producers;
  for (uint32_t t = 0; t < 2; ++t)
    producers.push_back(std::async(std::launch::async, [&, t] {
      std::string sql = producer_sql;
      sql.replace(sql.find("{t}"), 3, std::to_string(t));
      return nodes[t]->Produce(spec, {1}, sql, Route(store, prefix, *nodes[t], t, 0));
    }));
  for (auto& p : producers) p.get();
  const double write_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  WriteManifest(*store, prefix, AllAttempt(2, 0));
  uint64_t bytes = 0;
  for (auto& n : store->List(prefix)) bytes += std::filesystem::file_size(std::filesystem::path(dir) / n);
  t0 = std::chrono::steady_clock::now();
  std::vector<std::future<Rows>> consumers;
  for (uint32_t c = 0; c < 2; ++c)
    consumers.push_back(std::async(std::launch::async, [&, c] {
      return nodes[c]->Consume(spec, Route(store, prefix, *nodes[c], 0, 0, c), "SELECT count(*), sum(id) FROM {x}");
    }));
  int64_t got = 0;
  for (auto& c : consumers) got += c.get()[0][0].GetValue<int64_t>();
  const double read_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  EXPECT_EQ(got, rows);
  std::printf("object exchange, local directory, 2 tasks x 2 consumers, %lld rows, %.1f MB written: write %.2f s (%.1f M rows/s), "
              "read %.2f s (%.1f M rows/s)\n",
              static_cast<long long>(rows), bytes / 1e6, write_s, rows / write_s / 1e6, read_s, rows / read_s / 1e6);
  store->RemovePrefix(prefix.substr(0, prefix.find('/')));
}
