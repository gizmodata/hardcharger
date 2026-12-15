// Push-based exchange: partitioning, loopback transport, credits, cancellation, re-send, counts, spill.
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <future>
#include <set>
#include <thread>

#include "duckdb.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "exchange.hpp"
#include "exchange_operators.hpp"
#include "platform.hpp"

namespace dd = duckdb;
using namespace hardcharger::exchange;
using namespace std::chrono_literals;

namespace {

std::string TempDir(const std::string& name) {
  auto dir = std::filesystem::temp_directory_path() / ("hc-xops-" + name + "-" + std::to_string(hardcharger::ProcessId()));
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

// One "node": its own DuckDB, ExchangeNode and loopback port.
// Attaches a handler for a scope; on the way out detaches it, waiting out a frame being delivered,
// so the network (which outlives the nodes) never hands a frame to a destroyed node. Declare it
// after the node and after everything a landing delay captures.
struct Attachment {
  Attachment(LoopbackNetwork& net, NodeId id, FrameHandler* handler) : net(net), id(id) { net.Attach(id, handler); }
  ~Attachment() { net.Attach(id, nullptr); }
  Attachment(const Attachment&) = delete;
  Attachment& operator=(const Attachment&) = delete;
  LoopbackNetwork& net;
  NodeId id;
};

struct Node {
  Node(LoopbackNetwork& net, NodeId id, ExchangeOptions options = {}, const std::string& memory_limit = "")
      : net_(net), id_(id) {
    dd::DBConfig config;
    config.SetOptionByName("threads", dd::Value::BIGINT(4));
    config.SetOptionByName("temp_directory", dd::Value(TempDir("node" + std::to_string(id))));
    if (!memory_limit.empty()) config.SetOptionByName("memory_limit", dd::Value(memory_limit));
    db = std::make_unique<dd::DuckDB>(nullptr, &config);
    node = std::make_unique<ExchangeNode>(net.transport(id), &dd::BufferManager::GetBufferManager(*db->instance),
                                          options);
    net.Attach(id, node.get());
    AttachExchange(*db->instance, node.get());
    con = std::make_unique<dd::Connection>(*db);
    // These connections stand in for the server's stage sessions.
    for (const char* statement : {"all-once", "cancel", "credits", "interrupt", "marked", "read-twice", "resend", "spill", "attempts"})
      AuthorizeExchangeStage(*con->context, statement);
  }
  // Off the network first (waiting out a frame in delivery), so no frame reaches a destroyed node:
  // the network outlives the nodes and keeps delivering frames still in flight when a test ends.
  ~Node() {
    net_.Attach(id_, nullptr);
    DetachExchange(*db->instance);
  }
  LoopbackNetwork& net_;
  NodeId id_;
  void Run(const std::string& sql) {
    auto r = con->Query(sql);
    if (r->HasError()) throw std::runtime_error(r->GetError());
  }
  Rows Query(const std::string& sql) { return Collect(*con, sql); }
  // Runs `select` into the registered sink `key`; returns the rows sent.
  int64_t Produce(const SinkSpec& spec, const std::string& select) {
    RegisterSink(*db->instance, spec);
    dd::Connection c(*db);
    AuthorizeExchangeStage(*c.context, spec.exchange.key.statement);
    auto set = c.Query("SET hardcharger_exchange_sink = '" + spec.exchange.key.ToString() + "'");
    if (set->HasError()) throw std::runtime_error(set->GetError());
    auto rows = Collect(c, select);
    if (!rows.empty()) throw std::runtime_error("the sink answered rows");
    return static_cast<int64_t>(node->FindOutbound(spec.exchange.key)->rows_sent());
  }
  std::unique_ptr<dd::DuckDB> db;
  std::unique_ptr<ExchangeNode> node;
  std::unique_ptr<dd::Connection> con;
};

ExchangeSpec Spec(const std::string& statement, uint32_t partitions, std::vector<NodeId> receivers,
                  std::vector<NodeId> senders, std::vector<dd::LogicalType> types) {
  ExchangeSpec spec;
  spec.key = {statement, 1};
  spec.partitions = partitions;
  for (uint32_t p = 0; p < partitions; ++p) spec.owners.push_back(receivers[p % receivers.size()]);
  spec.senders = std::move(senders);
  spec.types = std::move(types);
  return spec;
}

template <class F>
auto WithDeadline(F f, std::chrono::seconds limit) {
  auto fut = std::async(std::launch::async, std::move(f));
  if (fut.wait_for(limit) != std::future_status::ready) {
    ADD_FAILURE() << "did not finish within " << limit.count() << " s";
    std::abort();  // a hang must not stall the suite
  }
  return fut.get();
}

std::shared_ptr<const std::string> Bytes(size_t n) { return std::make_shared<const std::string>(n, 'x'); }

}  // namespace

// ---------------------------------------------------------------------------------------------------------------

TEST(Exchange, HashPartitioningIsTheSameOnEveryNodeWithNullsAndSeveralKeys) {
  // Two separate databases ("nodes") hash the same rows: identical partitions. NULL keys all land in one
  // partition; a two-column key partitions differently from its first column alone.
  auto partitions_on = [](const std::string& select, std::vector<dd::idx_t> keys, uint32_t parts) {
    dd::DuckDB db(nullptr);
    dd::Connection con(db);
    auto r = con.Query(select);
    EXPECT_FALSE(r->HasError()) << r->GetError();
    std::vector<uint32_t> out;
    dd::Vector hashes(dd::LogicalType::HASH);
    while (auto chunk = r->Fetch()) {
      PartitionHash(*chunk, keys, hashes);
      hashes.Flatten(chunk->size());
      auto h = dd::FlatVector::GetData<dd::hash_t>(hashes);
      for (dd::idx_t i = 0; i < chunk->size(); ++i) out.push_back(PartitionOf(h[i], parts));
    }
    return out;
  };
  const std::string rows =
      "SELECT CASE WHEN i % 10 = 0 THEN NULL ELSE i END AS k, CASE WHEN i % 7 = 0 THEN NULL ELSE 'v' || (i % 13) END AS s "
      "FROM range(20000) t(i) ORDER BY i";
  auto a = partitions_on(rows, {0}, 16);
  auto b = partitions_on(rows, {0}, 16);
  ASSERT_EQ(a.size(), 20000u);
  EXPECT_EQ(a, b);
  std::set<uint32_t> null_parts;
  std::vector<uint32_t> per(16);
  for (size_t i = 0; i < a.size(); ++i) {
    per[a[i]]++;
    if (i % 10 == 0) null_parts.insert(a[i]);
  }
  EXPECT_EQ(null_parts.size(), 1u);
  for (auto n : per) EXPECT_GT(n, 20000u / 16 / 2) << "partitions are skewed";
  auto multi1 = partitions_on(rows, {0, 1}, 16);
  auto multi2 = partitions_on(rows, {0, 1}, 16);
  EXPECT_EQ(multi1, multi2);
  EXPECT_NE(multi1, a);
  // Equal keys, different row order: same partition per key.
  auto reversed = partitions_on(
      "SELECT CASE WHEN i % 10 = 0 THEN NULL ELSE i END AS k FROM range(20000) t(i) ORDER BY i DESC", {0}, 16);
  std::reverse(reversed.begin(), reversed.end());
  EXPECT_EQ(reversed, a);
}

TEST(Exchange, EveryRowArrivesExactlyOnceFromNSendersToMReceivers) {
  // 3 senders x 2 receivers (one node both), 12 partitions; each sender pushes its own 300k rows through the
  // parallel sink. Every row arrives once, on the node owning its key.
  constexpr uint32_t kNodes = 4;
  LoopbackNetwork net(kNodes);
  std::vector<std::unique_ptr<Node>> nodes;
  ExchangeOptions options;
  options.credit_window_bytes = 2 << 20;
  for (NodeId n = 0; n < kNodes; ++n) nodes.push_back(std::make_unique<Node>(net, n, options));
  auto spec = Spec("all-once", 12, {2, 3}, {0, 1, 2}, {dd::LogicalType::BIGINT, dd::LogicalType::BIGINT, dd::LogicalType::VARCHAR});
  for (NodeId r : {2u, 3u}) nodes[r]->node->OpenInbound(spec);
  SinkSpec sink{spec, {1}, 64 << 10};
  std::vector<std::future<int64_t>> producers;
  for (NodeId s : {0u, 1u, 2u}) {
    producers.push_back(std::async(std::launch::async, [&, s] {
      return nodes[s]->Produce(sink, "SELECT i AS id, i % 50021 AS k, 'r' || i AS s FROM range(" + std::to_string(s * 300000) +
                                          ", " + std::to_string((s + 1) * 300000) + ") t(i)");
    }));
  }
  for (auto& p : producers) {
    ASSERT_EQ(p.wait_for(120s), std::future_status::ready);
    EXPECT_EQ(p.get(), 300000);
  }
  std::map<int64_t, NodeId> key_node;
  int64_t rows = 0, id_sum = 0;
  for (NodeId r : {2u, 3u}) {
    auto res = WithDeadline([&] { return nodes[r]->Query("SELECT c0, c1, c2 FROM hardcharger_exchange_scan('all-once', 1)"); }, 60s);
    for (dd::idx_t i = 0; i < res.size(); ++i) {
      auto id = res[i][0].GetValue<int64_t>();
      auto k = res[i][1].GetValue<int64_t>();
      ASSERT_EQ(res[i][2].ToString(), "r" + std::to_string(id));
      auto [it, inserted] = key_node.emplace(k, r);
      ASSERT_EQ(it->second, r) << "key " << k << " arrived on two nodes";
      rows++;
      id_sum += id;
    }
  }
  const int64_t n = 900000;
  EXPECT_EQ(rows, n);
  EXPECT_EQ(id_sum, n * (n - 1) / 2);
  EXPECT_EQ(key_node.size(), 50021u);
}

TEST(Exchange, CreditsBoundBytesInFlightWithASlowReceiver) {
  // Window 256 KiB, frames of 64 KiB, the receiver lands a frame every 5 ms; four sender threads push 8 MiB.
  LoopbackNetwork net(2);
  ExchangeOptions options;
  options.credit_window_bytes = 256 << 10;
  ExchangeNode a(net.transport(0), nullptr, options), b(net.transport(1), nullptr, options);
  std::atomic<int64_t> landed{0}, sent{0}, peak{0};
  Attachment attach_a(net, 0, &a), attach_b(net, 1, &b);  // after `landed`, which the landing delay counts into
  net.SetLandingDelay(1, [&](const Frame& f) {
    std::this_thread::sleep_for(5ms);
    landed += f.bytes();
  });
  auto spec = Spec("credits", 4, {1}, {0}, {dd::LogicalType::BIGINT});
  b.OpenInbound(spec);
  auto out = a.OpenOutbound(spec, false);
  const auto began = std::chrono::steady_clock::now();
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < 32; ++i) {
        out->SendBlocking(t, Bytes(64 << 10), 1, nullptr);
        sent += 64 << 10;
        int64_t now = sent - landed;
        int64_t prev = peak;
        while (now > prev && !peak.compare_exchange_weak(prev, now)) {
        }
      }
    });
  }
  for (auto& t : threads) t.join();
  out->Finish();
  auto in = b.FindInbound(spec.key);
  in->WaitComplete({0, 1, 2, 3}, nullptr);
  const auto took = std::chrono::steady_clock::now() - began;
  EXPECT_LE(out->max_in_flight(), 256u << 10);
  EXPECT_LE(peak.load(), int64_t(256 << 10) + (64 << 10)) << "observed sent - landed";  // + one frame being counted
  EXPECT_GE(took, 128 * 5ms * 9 / 10) << "the sender did not wait for the receiver";
  EXPECT_EQ(in->rows_received(), 128u);
}

TEST(Exchange, CancelUnblocksABlockedSenderPromptly) {
  // Core: a sender out of credit (the receiver never opens) wakes and throws within 100 ms of Cancel.
  LoopbackNetwork net(2);
  ExchangeNode a(net.transport(0), nullptr), b(net.transport(1), nullptr);
  Attachment attach_a(net, 0, &a), attach_b(net, 1, &b);
  auto spec = Spec("cancel", 1, {1}, {0}, {dd::LogicalType::BIGINT});
  auto out = a.OpenOutbound(spec, false);
  auto blocked = std::async(std::launch::async, [&] {
    try {
      out->SendBlocking(0, Bytes(1024), 1, nullptr);
      out->SendBlocking(0, Bytes(1024), 1, nullptr);  // first went alone (nothing in flight); this one waits
      return std::string("sent");
    } catch (const std::exception& e) {
      return std::string(e.what());
    }
  });
  EXPECT_EQ(blocked.wait_for(200ms), std::future_status::timeout);
  const auto at = std::chrono::steady_clock::now();
  out->Cancel("statement cancelled by the test");
  ASSERT_EQ(blocked.wait_for(1s), std::future_status::ready);
  EXPECT_LT(std::chrono::steady_clock::now() - at, 100ms);
  EXPECT_NE(blocked.get().find("statement cancelled by the test"), std::string::npos);
}

TEST(Exchange, AnUnfinishedSinkSendsItsOwnSqlErrorToTheReceiver) {
  LoopbackNetwork net(2);
  Node sender(net, 0), receiver(net, 1);
  auto spec = Spec("sender-error", 1, {1}, {0}, {dd::LogicalType::BIGINT});
  receiver.node->OpenInbound(spec);
  AuthorizeExchangeStage(*receiver.con->context, spec.key.statement);
  const std::string cause = "order 71 is not counted";
  try {
    sender.Produce(SinkSpec{spec, {0}}, "SELECT CASE WHEN i = 71 THEN error('" + cause + "') ELSE i END FROM range(100) t(i)");
    FAIL() << "the producer succeeded";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string(error.what()).find(cause), std::string::npos) << error.what();
  }
  auto result = WithDeadline([&] { return receiver.con->Query("SELECT * FROM hardcharger_exchange_scan('sender-error', 1)"); }, 5s);
  ASSERT_TRUE(result->HasError());
  EXPECT_NE(result->GetError().find(cause), std::string::npos) << result->GetError();
}

TEST(Exchange, InterruptingAStatementBlockedInTheSinkEndsItPromptly) {
  // SQL: the sink's tasks are parked (BLOCKED) because the receiver never grants credit; Interrupt() from
  // another thread ends the statement quickly and frees the threads.
  LoopbackNetwork net(2);
  ExchangeOptions options;
  options.credit_window_bytes = 64 << 10;
  Node producer(net, 0, options), receiver(net, 1, options);
  auto spec = Spec("interrupt", 4, {1}, {0}, {dd::LogicalType::BIGINT});
  RegisterSink(*producer.db->instance, SinkSpec{spec, {0}, 32 << 10});
  producer.Run("SET hardcharger_exchange_sink = 'interrupt/1'");
  auto result = std::async(std::launch::async, [&] {
    auto r = producer.con->Query("SELECT i FROM range(10000000) t(i)");
    return r->HasError() ? r->GetError() : std::string("finished");
  });
  EXPECT_EQ(result.wait_for(500ms), std::future_status::timeout) << "the sink did not block without credit";
  const auto at = std::chrono::steady_clock::now();
  producer.con->Interrupt();
  ASSERT_EQ(result.wait_for(5s), std::future_status::ready);
  const auto took = std::chrono::steady_clock::now() - at;
  EXPECT_LT(took, 1s);
  EXPECT_NE(result.get().find("INTERRUPT"), std::string::npos);
  std::cout << "interrupt took " << std::chrono::duration_cast<std::chrono::milliseconds>(took).count() << " ms\n";
  // the connection works afterwards
  producer.Run("RESET hardcharger_exchange_sink");
  EXPECT_EQ(producer.Query("SELECT 42")[0][0].GetValue<int64_t>(), 42);
}

TEST(Exchange, ALostReceiversPartitionsAreResentFromRetainedOutput) {
  // Senders 0 and 1 push to receiver 2, which is lost before anything lands. The producers finish (their
  // output retained, spillable); a replacement (node 3) opens the exchange and the senders re-send the
  // partitions without running the producer again. Everything arrives once, counts check.
  LoopbackNetwork net(4);
  std::vector<std::unique_ptr<Node>> nodes;
  for (NodeId n = 0; n < 4; ++n) nodes.push_back(std::make_unique<Node>(net, n));
  auto spec = Spec("resend", 6, {2}, {0, 1}, {dd::LogicalType::BIGINT});
  net.Kill(2);
  SinkSpec sink{spec, {0}, 32 << 10};
  for (NodeId s : {0u, 1u}) {
    auto sent = WithDeadline(
        [&] { return nodes[s]->Produce(sink, "SELECT i FROM range(" + std::to_string(s * 200000) + ", " +
                                                std::to_string((s + 1) * 200000) + ") t(i)"); },
        60s);
    EXPECT_EQ(sent, 200000);
  }
  auto moved = spec;
  for (auto& o : moved.owners) o = 3;
  nodes[3]->node->OpenInbound(moved);
  std::vector<uint32_t> all{0, 1, 2, 3, 4, 5};
  for (NodeId s : {0u, 1u}) {
    auto out = nodes[s]->node->FindOutbound(spec.key);
    ASSERT_TRUE(out);
    EXPECT_GT(out->retained_bytes(), 0u);
    WithDeadline([&] { out->Resend(all, 3, nullptr); return 0; }, 30s);
    EXPECT_EQ(out->rows_sent(), 200000u) << "the producer ran again";
  }
  auto res = WithDeadline(
      [&] { return nodes[3]->Query("SELECT count(*), count(DISTINCT c0), sum(c0) FROM hardcharger_exchange_scan('resend', 1)"); },
      30s);
  EXPECT_EQ(res[0][0].GetValue<int64_t>(), 400000);
  EXPECT_EQ(res[0][1].GetValue<int64_t>(), 400000);
  EXPECT_EQ(res[0][2].ToString(), std::to_string(int64_t(400000) * 399999 / 2));
}

// Stage attempts (ExchangeSpec::commit_on_final): at-least-once producers, exactly-once rows.
namespace {
struct AttemptRig {
  LoopbackNetwork net{3};
  ExchangeNode a{net.transport(0), nullptr}, b{net.transport(1), nullptr}, c{net.transport(2), nullptr};
  Attachment attach_a{net, 0, &a}, attach_b{net, 1, &b}, attach_c{net, 2, &c};
  ExchangeSpec spec;
  std::shared_ptr<Inbound> in;
  explicit AttemptRig(const std::string& statement) {
    // One sender slot (node 0) into node 2's two partitions; node 1 may run attempts of it.
    spec = Spec(statement, 2, {2}, {0}, {dd::LogicalType::BIGINT});
    spec.commit_on_final = true;
    spec.attempt_nodes = {1};
    in = c.OpenInbound(spec);
  }
  // A data frame of `rows` rows: payload tagged so the test can tell which attempt it came from.
  void Data(NodeId from, uint32_t attempt, uint32_t partition, uint64_t rows) {
    Frame f;
    f.kind = FrameKind::kData;
    f.key = spec.key;
    f.sender = from;
    f.partition = partition;
    f.rows = rows;
    f.attempt = attempt;
    f.task = 0;
    f.payload = std::make_shared<const std::string>("attempt-" + std::to_string(from) + "-" + std::to_string(attempt));
    f.format = c.payload_format();
    net.transport(from).Send(2, f);
  }
  void Final(NodeId from, uint32_t attempt, uint64_t rows0, uint64_t batches0, uint64_t rows1, uint64_t batches1) {
    Frame f;
    f.kind = FrameKind::kFinal;
    f.key = spec.key;
    f.sender = from;
    f.attempt = attempt;
    f.task = 0;
    f.counts = {{0, rows0, batches0}, {1, rows1, batches1}};
    net.transport(from).Send(2, f);
  }
  // Every frame readable once both partitions completed.
  std::vector<std::string> ReadAll() {
    in->WaitComplete({0, 1}, nullptr);
    std::vector<std::string> out;
    std::shared_ptr<StoredBytes> frame;
    while (in->Take({0, 1}, frame, nullptr) == Inbound::Next::kFrame) {
      auto view = frame->Load();
      out.emplace_back(reinterpret_cast<const char*>(view.data), view.size);
    }
    return out;
  }
};
}  // namespace

TEST(ExchangeAttempts, TheFirstAttemptToCompleteWinsAndTheOtherIsDiscarded) {
  // Two attempts of one producer task race: attempt 0 on node 0 (the original) and attempt 1 on node 1 (a
  // speculative re-run). Both send all their rows; attempt 1's final arrives first. Rows: attempt 1's, once.
  AttemptRig rig("attempts");
  rig.Data(0, 0, 0, 10);
  rig.Data(1, 1, 0, 10);
  rig.Data(1, 1, 1, 5);
  rig.Final(1, 1, 10, 1, 5, 1);
  // Nothing of attempt 0 is readable, and the slot is decided before attempt 0 is done.
  WithDeadline([&] { rig.in->WaitComplete({0, 1}, nullptr); return 0; }, 10s);
  rig.Data(0, 0, 1, 5);           // late frames of the loser
  rig.Final(0, 0, 10, 1, 5, 1);   // and its own complete final
  WithDeadline([&] { while (rig.in->discarded_frames() < 2) std::this_thread::sleep_for(1ms); return 0; }, 10s);
  auto frames = rig.ReadAll();
  ASSERT_EQ(frames.size(), 2u);
  for (const auto& f : frames) EXPECT_EQ(f, "attempt-1-1");
  EXPECT_EQ(rig.in->discarded_frames(), 2u);
}

TEST(ExchangeAttempts, TheWinnerIsDecidedByTheFinalNotByWhoStartedFirst) {
  // The same race the other way round: attempt 0 completes first, attempt 1's earlier frames are dropped.
  AttemptRig rig("attempts");
  rig.Data(1, 1, 0, 10);
  rig.Data(0, 0, 0, 10);
  rig.Data(0, 0, 1, 5);
  rig.Final(0, 0, 10, 1, 5, 1);
  rig.Data(1, 1, 1, 5);
  rig.Final(1, 1, 10, 1, 5, 1);
  WithDeadline([&] { while (rig.in->discarded_frames() < 2) std::this_thread::sleep_for(1ms); return 0; }, 10s);
  auto frames = WithDeadline([&] { return rig.ReadAll(); }, 10s);
  ASSERT_EQ(frames.size(), 2u);
  for (const auto& f : frames) EXPECT_EQ(f, "attempt-0-0");
}

TEST(ExchangeAttempts, ALostAttemptsNodeDoesNotFailTheExchangeAndARetryCompletesIt) {
  AttemptRig rig("attempts");
  rig.Data(0, 0, 0, 10);
  WithDeadline([&] { while (rig.in->rows_received() < 10) std::this_thread::sleep_for(1ms); return 0; }, 10s);
  rig.net.Kill(0);  // the original attempt's node dies before its final
  WithDeadline([&] { while (rig.in->discarded_frames() < 1) std::this_thread::sleep_for(1ms); return 0; }, 10s);
  EXPECT_FALSE(rig.in->Complete(0));
  rig.Data(1, 1, 0, 10);
  rig.Data(1, 1, 1, 5);
  rig.Final(1, 1, 10, 1, 5, 1);
  auto frames = WithDeadline([&] { return rig.ReadAll(); }, 10s);
  ASSERT_EQ(frames.size(), 2u);
  for (const auto& f : frames) EXPECT_EQ(f, "attempt-1-1");
}

TEST(ExchangeAttempts, AnAbortedAttemptIsDroppedAndACountMismatchStillFails) {
  {
    AttemptRig rig("attempts");
    rig.Data(0, 0, 0, 10);
    Frame abort;
    abort.kind = FrameKind::kAbort;
    abort.key = rig.spec.key;
    abort.sender = 0;
    abort.attempt = 0;
    abort.task = 0;
    abort.error = "attempt cancelled";
    rig.net.transport(0).Send(2, abort);
    rig.Data(1, 1, 0, 10);
    rig.Data(1, 1, 1, 5);
    rig.Final(1, 1, 10, 1, 5, 1);
    auto frames = WithDeadline([&] { return rig.ReadAll(); }, 10s);
    ASSERT_EQ(frames.size(), 2u);
    for (const auto& f : frames) EXPECT_EQ(f, "attempt-1-1");
  }
  {
    AttemptRig rig("attempts");
    rig.Data(1, 1, 0, 10);
    rig.Final(1, 1, 20, 2, 0, 0);  // claims a batch that never arrived
    try {
      WithDeadline([&] { rig.in->WaitComplete({0, 1}, nullptr); return 0; }, 10s);
      ADD_FAILURE() << "a mismatched attempt committed";
    } catch (const std::exception& e) {
      EXPECT_NE(std::string(e.what()).find("node 1 (attempt 1) sent 20 rows in 2 batches, node 2 received 10 rows in 1 batches"),
                std::string::npos) << e.what();
    }
  }
}

TEST(ExchangeAttempts, TwoAttemptsOfARealProducerRacingGiveEveryRowExactlyOnce) {
  // Two DuckDB producers run the same stage (the same 300k rows) at once, as attempts 0 and 1 of slot 0, on
  // nodes 0 and 1; node 2 reads exactly one attempt's rows.
  LoopbackNetwork net(3);
  std::vector<std::unique_ptr<Node>> nodes;
  for (NodeId n = 0; n < 3; ++n) nodes.push_back(std::make_unique<Node>(net, n));
  auto spec = Spec("attempts", 6, {2}, {0}, {dd::LogicalType::BIGINT});
  spec.commit_on_final = true;
  spec.attempt_nodes = {1};
  nodes[2]->node->OpenInbound(spec);
  auto run = [&](NodeId n, uint32_t attempt) {
    auto mine = spec;
    mine.attempt = attempt;
    mine.task = 0;
    SinkSpec sink{mine, {0}, 32 << 10};
    return nodes[n]->Produce(sink, "SELECT i FROM range(300000) t(i)");
  };
  auto first = std::async(std::launch::async, [&] { return run(0, 0); });
  auto second = std::async(std::launch::async, [&] { return run(1, 1); });
  EXPECT_EQ(first.get(), 300000);
  EXPECT_EQ(second.get(), 300000);
  auto res = WithDeadline(
      [&] { return nodes[2]->Query("SELECT count(*), count(DISTINCT c0), sum(c0) FROM hardcharger_exchange_scan('attempts', 1)"); },
      30s);
  EXPECT_EQ(res[0][0].GetValue<int64_t>(), 300000);
  EXPECT_EQ(res[0][1].GetValue<int64_t>(), 300000);
  EXPECT_EQ(res[0][2].ToString(), std::to_string(int64_t(300000) * 299999 / 2));
  EXPECT_GT(nodes[2]->node->FindInbound(spec.key)->discarded_frames(), 0u);
}

TEST(Exchange, ARowCountMismatchFailsThePartitionNamingNodeAndCounts) {
  for (const bool duplicate : {false, true}) {
    LoopbackNetwork net(2);
    ExchangeNode a(net.transport(0), nullptr), b(net.transport(1), nullptr);
    Attachment attach_a(net, 0, &a), attach_b(net, 1, &b);
    auto spec = Spec(duplicate ? "dup" : "drop", 2, {1}, {0}, {dd::LogicalType::BIGINT});
    auto in = b.OpenInbound(spec);
    auto data = [&](uint64_t rows) {
      Frame f;
      f.kind = FrameKind::kData;
      f.key = spec.key;
      f.sender = 0;
      f.partition = 1;
      f.rows = rows;
      f.payload = Bytes(16);
      f.format = PayloadFormat::Local();
      net.transport(0).Send(1, f);
    };
    data(10);
    if (duplicate) data(10);  // a batch delivered twice
    Frame final;
    final.kind = FrameKind::kFinal;
    final.key = spec.key;
    final.sender = 0;
    // claims: partition 1 had 10 rows in 1 batch, or (drop) 20 rows in 2 batches
    final.counts = {{0, 0, 0}, {1, duplicate ? 10u : 20u, duplicate ? 1u : 2u}};
    net.transport(0).Send(1, final);
    try {
      in->WaitComplete({0, 1}, nullptr);
      ADD_FAILURE() << "a mismatched partition completed";
    } catch (const std::exception& e) {
      const std::string expected = duplicate ? "partition 1: node 0 sent 10 rows in 1 batches, node 1 received 20 rows in 2 batches"
                                             : "partition 1: node 0 sent 20 rows in 2 batches, node 1 received 10 rows in 1 batches";
      EXPECT_NE(std::string(e.what()).find(expected), std::string::npos) << e.what();
    }
  }
}

TEST(Exchange, ResultsStayCorrectWhenTheReceiverSpillsUnderASmallMemoryLimit) {
  // ~180 MB of rows into a receiver with a 64 MiB limit: frames are evicted to its temp directory while they
  // land and read back by the scan; sum and count are exact.
  LoopbackNetwork net(2);
  Node producer(net, 0), receiver(net, 1, {}, "64MiB");
  auto spec = Spec("spill", 8, {1}, {0}, {dd::LogicalType::BIGINT, dd::LogicalType::VARCHAR});
  auto in = receiver.node->OpenInbound(spec);
  const int64_t n = 3000000;
  auto sent = WithDeadline(
      [&] { return producer.Produce(SinkSpec{spec, {0}}, "SELECT i, repeat('x', 40) || i AS s FROM range(" + std::to_string(n) + ") t(i)"); },
      120s);
  EXPECT_EQ(sent, n);
  in->WaitComplete({0, 1, 2, 3, 4, 5, 6, 7}, nullptr);
  EXPECT_GT(in->bytes_received(), 150u << 20);
  EXPECT_GT(in->evicted_frames(), 0u) << "nothing spilled";
  std::cout << "received " << (in->bytes_received() >> 20) << " MiB, " << in->evicted_frames() << " frames evicted\n";
  auto res = WithDeadline(
      [&] { return receiver.Query("SELECT count(*), sum(c0), sum(length(c1)) FROM hardcharger_exchange_scan('spill', 1)"); }, 120s);
  EXPECT_EQ(res[0][0].GetValue<int64_t>(), n);
  EXPECT_EQ(res[0][1].ToString(), std::to_string(n * (n - 1) / 2));
  auto expected = receiver.Query("SELECT sum(length(repeat('x', 40) || i)) FROM range(" + std::to_string(n) + ") t(i)");
  EXPECT_EQ(res[0][2].ToString(), expected[0][0].ToString());
}

TEST(Exchange, OnlyAStageSessionOfTheStatementMayUseTheSinkOrTheScan) {
  // The gate is a connection state only server code sets: a plain connection (what any SQL user, the
  // administrator included, has) is refused SET (session and global scope) and the scan, naming the entry point;
  // a stage session of one statement is refused another statement's exchange.
  LoopbackNetwork net(2);
  Node a(net, 0), b(net, 1);
  auto spec = Spec("gated", 2, {0, 1}, {0, 1}, {dd::LogicalType::BIGINT});
  b.node->OpenInbound(spec);
  RegisterSink(*a.db->instance, SinkSpec{spec, {0}});
  dd::Connection plain(*a.db);
  const std::string refusal = "is internal to the cluster's exchange: only a stage session the server opened";
  for (const std::string sql : {"SET hardcharger_exchange_sink = 'gated/1'", "SET GLOBAL hardcharger_exchange_sink = 'gated/1'",
                                "SET SESSION hardcharger_exchange_sink = 'gated/1'"}) {
    auto r = plain.Query(sql);
    ASSERT_TRUE(r->HasError()) << sql;
    EXPECT_NE(r->GetError().find("SET hardcharger_exchange_sink " + refusal), std::string::npos) << r->GetError();
  }
  dd::Connection plain_b(*b.db);
  auto scan = plain_b.Query("SELECT * FROM hardcharger_exchange_scan('gated', 1)");
  ASSERT_TRUE(scan->HasError());
  EXPECT_NE(scan->GetError().find("hardcharger_exchange_scan " + refusal), std::string::npos) << scan->GetError();
  // A stage session of another statement.
  dd::Connection other(*b.db);
  AuthorizeExchangeStage(*other.context, "other");
  auto r = other.Query("SELECT * FROM hardcharger_exchange_scan('gated', 1)");
  ASSERT_TRUE(r->HasError());
  EXPECT_NE(r->GetError().find(refusal), std::string::npos) << r->GetError();
  // RESET is harmless and allowed; the authorized session may set it.
  EXPECT_FALSE(plain.Query("RESET hardcharger_exchange_sink")->HasError());
  dd::Connection stage(*a.db);
  AuthorizeExchangeStage(*stage.context, "gated");
  auto set = stage.Query("SET hardcharger_exchange_sink = 'gated/1'");
  EXPECT_FALSE(set->HasError()) << set->GetError();
}

// ---------------------------------------------------------------------------------------------------------------
// What a placed plan's stages add: broadcast, exact column types in a stage's claim, and binding a reader of an
// exchange in the session that plans the statement.

TEST(Exchange, ABroadcastGivesEveryReceiverEveryRowOnce) {
  // 2 senders, 3 receivers (one node both): one partition per receiver, and every row to each.
  constexpr uint32_t kNodes = 4;
  LoopbackNetwork net(kNodes);
  std::vector<std::unique_ptr<Node>> nodes;
  for (NodeId n = 0; n < kNodes; ++n) nodes.push_back(std::make_unique<Node>(net, n));
  auto spec = Spec("all-once", 3, {1, 2, 3}, {0, 1}, {dd::LogicalType::BIGINT, dd::LogicalType::VARCHAR});
  for (NodeId r : {1u, 2u, 3u}) nodes[r]->node->OpenInbound(spec);
  SinkSpec sink{spec, {}, 64 << 10};
  sink.broadcast = true;
  std::vector<std::future<int64_t>> producers;
  for (NodeId s : {0u, 1u}) {
    producers.push_back(std::async(std::launch::async, [&, s] {
      return nodes[s]->Produce(sink, "SELECT i AS id, 'r' || i AS s FROM range(" + std::to_string(s * 100000) + ", " +
                                          std::to_string((s + 1) * 100000) + ") t(i)");
    }));
  }
  for (auto& p : producers) {
    ASSERT_EQ(p.wait_for(120s), std::future_status::ready);
    EXPECT_EQ(p.get(), 3 * 100000);  // each row once to each of the three receivers
  }
  const int64_t n = 200000;
  for (NodeId r : {1u, 2u, 3u}) {
    // Estimates, even a severe underestimate, must never suppress rows or change DISTINCT.
    const std::string estimates = r == 1 ? "" : (r == 2 ? ", 200000" : ", 200000, [25, 0]");
    auto res = WithDeadline(
        [&] {
          return nodes[r]->Query(
              "SELECT count(*), count(DISTINCT c0), sum(c0), count(*) FILTER (c1 = 'r' || c0) "
              "FROM hardcharger_exchange_scan('all-once', 1" +
              estimates + ")");
        },
        60s);
    ASSERT_EQ(res.size(), 1u);
    EXPECT_EQ(res[0][0].GetValue<int64_t>(), n) << "receiver " << r;
    EXPECT_EQ(res[0][1].GetValue<int64_t>(), n) << "receiver " << r;
    EXPECT_EQ(res[0][2].GetValue<int64_t>(), n * (n - 1) / 2) << "receiver " << r;
    EXPECT_EQ(res[0][3].GetValue<int64_t>(), n) << "receiver " << r;
  }
}

TEST(Exchange, EveryPlaceAStatementReadsAnExchangeGetsAllOfItsRows) {
  // The optimizer can copy the subtree that reads an exchange (a window over partitions becomes an aggregate
  // joined back to its input): the statement then scans the exchange in two places, and each must see every
  // row of the node. A stage that runs again later (its reader asked for it twice) reads them again.
  LoopbackNetwork net(2);
  Node sender(net, 0), receiver(net, 1);
  auto spec = Spec("read-twice", 2, {1}, {0}, {dd::LogicalType::BIGINT});
  receiver.node->OpenInbound(spec);
  SinkSpec sink{spec, {0}, 16 << 10};
  const int64_t n = 50000;
  EXPECT_EQ(WithDeadline([&] { return sender.Produce(sink, "SELECT i FROM range(" + std::to_string(n) + ") t(i)"); }, 60s), n);
  for (int run = 0; run < 2; ++run) {
    auto res = WithDeadline(
        [&] {
          return receiver.Query("SELECT count(*), sum(a.c0), sum(b.c0) FROM hardcharger_exchange_scan('read-twice', 1) a "
                                "JOIN hardcharger_exchange_scan('read-twice', 1) b ON a.c0 = b.c0");
        },
        60s);
    ASSERT_EQ(res.size(), 1u);
    EXPECT_EQ(res[0][0].GetValue<int64_t>(), n) << "run " << run;
    EXPECT_EQ(res[0][1].GetValue<int64_t>(), n * (n - 1) / 2) << "run " << run;
    EXPECT_EQ(res[0][2].GetValue<int64_t>(), n * (n - 1) / 2) << "run " << run;
  }
}

TEST(Exchange, OnlyTheStatementThatCarriesTheStagesMarkerFeedsItsExchange) {
  // A stage session runs more than its stage's statement (the server's own lookups), and one of those can have
  // the exchange's column types: it must not be sent in the stage's place.
  LoopbackNetwork net(2);
  Node sender(net, 0), receiver(net, 1);
  auto spec = Spec("marked", 1, {1}, {0}, {dd::LogicalType::VARCHAR});
  receiver.node->OpenInbound(spec);
  SinkSpec sink{spec, {}, 64 << 10};
  sink.broadcast = true;
  sink.marker = FeedMarker(spec.key);
  EXPECT_EQ(sink.marker, "__hc_feed_marked_1_");
  RegisterSink(*sender.db->instance, sink);
  dd::Connection stage(*sender.db);
  AuthorizeExchangeStage(*stage.context, "marked");
  ASSERT_FALSE(stage.Query("SET hardcharger_exchange_sink = 'marked/1'")->HasError());
  // The same columns, without the marker: an ordinary statement, answered to its caller.
  auto lookup = stage.Query("SELECT 'not a row of the stage' AS v");
  ASSERT_FALSE(lookup->HasError()) << lookup->GetError();
  EXPECT_EQ(lookup->RowCount(), 1u);
  EXPECT_FALSE(SinkStarted(*sender.db->instance, spec.key));
  // The marker with other columns than the exchange's is the stage's statement gone wrong: it fails.
  auto unlike = stage.Query("SELECT * FROM (SELECT 1 AS v) AS " + sink.marker);
  ASSERT_TRUE(unlike->HasError());
  EXPECT_NE(unlike->GetError().find("a stage's columns are (INTEGER) against its exchange's (VARCHAR)"), std::string::npos)
      << unlike->GetError();
  // The stage's statement: its rows are sent, and it answers none.
  auto sent = stage.Query("SELECT * FROM (SELECT 'k' || i AS v FROM range(7) t(i)) AS " + sink.marker);
  ASSERT_FALSE(sent->HasError()) << sent->GetError();
  EXPECT_EQ(sent->RowCount(), 0u);
  EXPECT_TRUE(SinkStarted(*sender.db->instance, spec.key));
  auto res = WithDeadline(
      [&] { return receiver.Query("SELECT count(*), min(c0), max(c0) FROM hardcharger_exchange_scan('marked', 1)"); }, 60s);
  ASSERT_EQ(res.size(), 1u);
  EXPECT_EQ(res[0][0].GetValue<int64_t>(), 7);
  EXPECT_EQ(res[0][1].ToString(), "k0");
  EXPECT_EQ(res[0][2].ToString(), "k6");
}

TEST(Exchange, AColumnsTypeIsExactlyItselfAfterTheWire) {
  // The SQL spelling of a type does not always give the type back; a claim carries the type itself.
  dd::DuckDB db(nullptr);
  dd::Connection con(db);
  auto described = con.Query(
      "SELECT 1.5::DECIMAL(18,4) AS d, [{'a': 1, 'b': 'x'}] AS l, TIMESTAMPTZ '2026-01-01 00:00:00+00' AS t, "
      "'x'::ENUM('x', 'y') AS e, MAP {'k': [1, 2]} AS m, 1::HUGEINT AS h, NULL::BLOB AS b, [1, 2, 3]::INTEGER[3] AS a");
  ASSERT_FALSE(described->HasError()) << described->GetError();
  for (const auto& type : described->GetTypes()) {
    const auto back = TypeFromWire(TypeToWire(type));
    EXPECT_EQ(back, type) << type.ToString();
    EXPECT_EQ(back.ToString(), type.ToString());
  }
  for (const std::string text : {"", "zz", "0", "00", "ffffffffffffffff"}) {
    EXPECT_ANY_THROW(TypeFromWire(text)) << "'" << text << "'";
  }
}

TEST(Exchange, LowDistinctBroadcastKeyDoesNotLookUniqueToTheWorker) {
  LoopbackNetwork net(1);
  Node node(net, 0);
  dd::Connection planning(*node.db);
  for (uint32_t i = 0; i < 3; ++i) {
    DeclarePlannedExchange(*planning.context, ExchangeKey{"estimates", i},
                           {dd::LogicalType::BIGINT, dd::LogicalType::BIGINT}, {"c0", "c1"});
  }
  auto explain = [&](const std::string& counts) {
    const auto rows = Collect(
        planning,
        "EXPLAIN (FORMAT JSON) SELECT count(*) FROM "
        "hardcharger_exchange_scan('estimates', 0, 375000000) AS l(order_id, supplier_id) "
        "JOIN hardcharger_exchange_scan('estimates', 1, 68579067" +
            counts +
            ") AS o(id, customer_nation) "
            "ON l.order_id = o.id JOIN hardcharger_exchange_scan('estimates', 2, 10000000) AS s(sid, supplier_nation) "
            "ON o.customer_nation = s.supplier_nation AND l.supplier_id = s.sid");
    return rows.at(0).back().ToString();
  };
  const auto normal = explain("");
  EXPECT_EQ(explain(", [0, NULL]"), normal);
  EXPECT_EQ(explain(", [25]"), normal);
  const auto informed = explain(", [0, 25]");
  EXPECT_NE(informed, normal);
  // The lower join is printed first in EXPLAIN JSON's nested children.
  EXPECT_LT(informed.find("supplier_id"), informed.find("customer_nation")) << informed;
}

TEST(Exchange, APlanningSessionBindsADeclaredExchangeAndNeverReadsIt) {
  LoopbackNetwork net(1);
  Node a(net, 0);
  dd::Connection planning(*a.db);
  const std::string refusal = "is internal to the cluster's exchange: only a stage session the server opened";
  // Not declared: the scan is refused there as for any user.
  auto before = planning.Query("DESCRIBE SELECT * FROM hardcharger_exchange_scan('planned', 3)");
  ASSERT_TRUE(before->HasError());
  EXPECT_NE(before->GetError().find(refusal), std::string::npos) << before->GetError();
  DeclarePlannedExchange(*planning.context, ExchangeKey{"planned", 3},
                         {dd::LogicalType::BIGINT, dd::LogicalType::DECIMAL(18, 4), dd::LogicalType::VARCHAR}, {"c0", "c1", "k0"});
  auto rows = Collect(planning, "DESCRIBE SELECT * FROM hardcharger_exchange_scan('planned', 3, 123456)");
  ASSERT_EQ(rows.size(), 3u);
  EXPECT_EQ(rows[0][0].ToString(), "c0");
  EXPECT_EQ(rows[1][1].ToString(), "DECIMAL(18,4)");
  EXPECT_EQ(rows[2][0].ToString(), "k0");
  // It binds in a statement over it, and that statement's plan carries the estimate it was given.
  auto plan = Collect(planning, "EXPLAIN SELECT c0, count(*) FROM hardcharger_exchange_scan('planned', 3, 123456) GROUP BY c0");
  std::string text;
  for (const auto& row : plan) text += row.back().ToString();
  std::erase(text, ',');
  EXPECT_NE(text.find("123456"), std::string::npos) << text;
  // Running it gives no rows, of any exchange: it is read on the nodes.
  auto run = planning.Query("SELECT * FROM hardcharger_exchange_scan('planned', 3)");
  ASSERT_TRUE(run->HasError());
  EXPECT_NE(run->GetError().find("an exchange is read on the nodes"), std::string::npos) << run->GetError();
  // Another exchange of the statement, and another session, are not declared.
  auto other = planning.Query("DESCRIBE SELECT * FROM hardcharger_exchange_scan('planned', 4)");
  ASSERT_TRUE(other->HasError());
  EXPECT_NE(other->GetError().find(refusal), std::string::npos) << other->GetError();
  dd::Connection elsewhere(*a.db);
  auto there = elsewhere.Query("DESCRIBE SELECT * FROM hardcharger_exchange_scan('planned', 3)");
  ASSERT_TRUE(there->HasError());
  EXPECT_NE(there->GetError().find(refusal), std::string::npos) << there->GetError();
  // Forgotten when the plan is made.
  ForgetPlannedExchanges(*planning.context, "planned");
  auto after = planning.Query("DESCRIBE SELECT * FROM hardcharger_exchange_scan('planned', 3)");
  ASSERT_TRUE(after->HasError());
  EXPECT_NE(after->GetError().find(refusal), std::string::npos) << after->GetError();
}

TEST(Exchange, AStageThatSentNothingIsKnownWithTheColumnsThatWereNotTheExchanges) {
  LoopbackNetwork net(2);
  Node a(net, 0), b(net, 1);
  auto spec = Spec("all-once", 2, {1}, {0}, {dd::LogicalType::BIGINT, dd::LogicalType::VARCHAR});
  b.node->OpenInbound(spec);
  SinkSpec sink{spec, {0}};
  RegisterSink(*a.db->instance, sink);
  std::string unlike;
  EXPECT_FALSE(SinkStarted(*a.db->instance, spec.key, &unlike));
  EXPECT_TRUE(unlike.empty());
  // A statement of the stage's session with other columns runs as itself and sends nothing.
  dd::Connection stage(*a.db);
  AuthorizeExchangeStage(*stage.context, "all-once");
  ASSERT_FALSE(stage.Query("SET hardcharger_exchange_sink = 'all-once/1'")->HasError());
  auto plain = Collect(stage, "SELECT i::INTEGER AS id, 'r' AS s FROM range(5) t(i)");
  EXPECT_EQ(plain.size(), 5u);
  EXPECT_FALSE(SinkStarted(*a.db->instance, spec.key, &unlike));
  EXPECT_NE(unlike.find("(INTEGER, VARCHAR) against the exchange's (BIGINT, VARCHAR)"), std::string::npos) << unlike;
  // The stage's own statement is wrapped, and known to have started.
  auto sent = Collect(stage, "SELECT i AS id, 'r' AS s FROM range(5) t(i)");
  EXPECT_TRUE(sent.empty());
  EXPECT_TRUE(SinkStarted(*a.db->instance, spec.key));
  UnregisterSink(*a.db->instance, spec.key);
  EXPECT_FALSE(SinkStarted(*a.db->instance, spec.key));
}
