// The exchange's network transport (exchange_net.hpp) between in-process nodes over real loopback sockets
// (plaintext with the shared-key handshake; the TLS path runs in the server suites).
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <iostream>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "duckdb.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "exchange.hpp"
#include "exchange_net.hpp"
#include "exchange_operators.hpp"
#include "platform.hpp"

namespace dd = duckdb;
using namespace hardcharger::exchange;
using namespace std::chrono_literals;

namespace {

NetworkOptions Options(const std::string& name, std::chrono::milliseconds timeout = 5000ms,
                       const std::string& key = "the-cluster-key") {
  NetworkOptions o;
  o.cluster_id = "test";
  o.node_name = name;
  o.instance_id = name + "-" + std::to_string(hardcharger::ProcessId());
  o.tls = false;
  o.secret_key = key;
  o.bind_host = "127.0.0.1";
  o.advertise_host = "127.0.0.1";
  o.heartbeat = 200ms;
  o.peer_timeout = timeout;
  return o;
}

using Rows = std::vector<std::vector<dd::Value>>;
Rows Collect(dd::Connection& con, const std::string& sql) {
  auto r = con.Query(sql);
  if (r->HasError()) throw std::runtime_error(r->GetError());
  Rows rows;
  while (auto chunk = r->Fetch())
    for (dd::idx_t i = 0; i < chunk->size(); ++i) {
      std::vector<dd::Value> row;
      for (dd::idx_t c = 0; c < chunk->ColumnCount(); ++c) row.push_back(chunk->GetValue(c, i));
      rows.push_back(std::move(row));
    }
  return rows;
}

struct NetNode {
  explicit NetNode(const std::string& name, std::chrono::milliseconds timeout = 5000ms,
                   const std::string& key = "the-cluster-key")
      : name(name), net(Options(name, timeout, key)) {
    dd::DBConfig config;
    config.SetOptionByName("threads", dd::Value::BIGINT(4));
    db = std::make_unique<dd::DuckDB>(nullptr, &config);
    node = std::make_unique<ExchangeNode>(net, &dd::BufferManager::GetBufferManager(*db->instance));
    AttachExchange(*db->instance, node.get());
    net.Attach(node.get());
    net.Start();
  }
  ~NetNode() {
    net.Stop();
    DetachExchange(*db->instance);
  }
  // The spec in this node's ids: partition p on nodes[p % n], every node sends.
  ExchangeSpec Spec(const std::string& statement, const std::vector<std::string>& nodes, uint32_t partitions) {
    ExchangeSpec spec;
    spec.key = {statement, 0};
    spec.partitions = partitions;
    for (uint32_t p = 0; p < partitions; ++p) spec.owners.push_back(net.IdOf(nodes[p % nodes.size()]));
    for (auto& n : nodes) spec.senders.push_back(net.IdOf(n));
    spec.types = {dd::LogicalType::BIGINT, dd::LogicalType::VARCHAR};
    return spec;
  }
  int64_t Produce(const ExchangeSpec& spec, const std::string& select) {
    RegisterSink(*db->instance, SinkSpec{spec, {0}, 256 << 10});
    dd::Connection c(*db);
    AuthorizeExchangeStage(*c.context, spec.key.statement);
    auto set = c.Query("SET hardcharger_exchange_sink = '" + spec.key.ToString() + "'");
    if (set->HasError()) throw std::runtime_error(set->GetError());
    Collect(c, select);
    return static_cast<int64_t>(node->FindOutbound(spec.key)->rows_sent());
  }
  Rows Consume(const std::string& statement, const std::string& select) {
    dd::Connection c(*db);
    AuthorizeExchangeStage(*c.context, statement);
    return Collect(c, select);
  }
  std::string name;
  ExchangeNetwork net;
  std::unique_ptr<dd::DuckDB> db;
  std::unique_ptr<ExchangeNode> node;
};

StatementGrant Grant(const std::string& statement, const std::vector<NetNode*>& nodes, const std::string& secret) {
  StatementGrant g;
  g.statement = statement;
  for (auto* n : nodes) {
    g.nodes.push_back(n->name);
    g.endpoints.push_back(n->net.endpoint());
  }
  g.secret = secret;
  return g;
}

template <class F>
auto WithDeadline(F f, std::chrono::seconds limit) {
  auto fut = std::async(std::launch::async, std::move(f));
  if (fut.wait_for(limit) != std::future_status::ready) {
    ADD_FAILURE() << "did not finish within " << limit.count() << " s";
    std::abort();
  }
  return fut.get();
}

// Runs one all-to-all exchange of `rows` per node; returns (count, sum) per node.
std::vector<std::pair<int64_t, int64_t>> Shuffle(std::vector<NetNode*> nodes, const std::string& statement, int64_t rows) {
  std::vector<std::string> names;
  for (auto* n : nodes) names.push_back(n->name);
  for (auto* n : nodes) n->net.Register(Grant(statement, nodes, std::string(32, 's')));
  for (auto* n : nodes) n->node->OpenInbound(n->Spec(statement, names, static_cast<uint32_t>(nodes.size() * 4)));
  std::vector<std::future<int64_t>> producers;
  for (size_t i = 0; i < nodes.size(); ++i)
    producers.push_back(std::async(std::launch::async, [&, i] {
      auto* n = nodes[i];
      return n->Produce(n->Spec(statement, names, static_cast<uint32_t>(nodes.size() * 4)),
                        "SELECT i, 'v' || i FROM range(" + std::to_string(i * rows) + ", " + std::to_string((i + 1) * rows) + ") t(i)");
    }));
  for (auto& p : producers) EXPECT_EQ(p.get(), rows);
  std::vector<std::pair<int64_t, int64_t>> out;
  for (auto* n : nodes) {
    auto r = WithDeadline(
        [&] { return n->Consume(statement, "SELECT count(*), coalesce(sum(c0), 0) FROM hardcharger_exchange_scan('" + statement + "', 0)"); },
        60s);
    out.emplace_back(r[0][0].GetValue<int64_t>(), r[0][1].GetValue<int64_t>());
  }
  return out;
}

class Counter : public FrameHandler {
 public:
  void OnFrame(NodeId, Frame frame) override {
    bytes += frame.bytes();
    frames++;
  }
  void OnPeerLost(NodeId, const std::string& why) override {
    std::lock_guard<std::mutex> lock(mutex);
    lost.push_back(why);
  }
  std::atomic<uint64_t> bytes{0}, frames{0};
  std::mutex mutex;
  std::vector<std::string> lost;
};

}  // namespace

TEST(ExchangeNetwork, RowsCrossTheNetworkExactlyOnceBetweenThreeNodes) {
  NetNode a("node-a"), b("node-b"), c("node-c");
  const int64_t rows = 300000, n = 3 * rows;
  auto got = Shuffle({&a, &b, &c}, "shuffle", rows);
  int64_t count = 0, sum = 0;
  for (auto [k, s] : got) {
    EXPECT_GT(k, 0) << "a node received nothing";
    count += k;
    sum += s;
  }
  EXPECT_EQ(count, n);
  EXPECT_EQ(sum, n * (n - 1) / 2);
  for (auto* x : {&a, &b, &c}) {
    EXPECT_EQ(x->net.stats().rejected, 0u);
    EXPECT_EQ(x->net.stats().losses, 0u);
    EXPECT_GE(x->net.stats().connections, 4u);  // two out, two in
  }
}

TEST(ExchangeNetwork, AStoppedNodeIsLostAtOnceAndANewStatementWorksAfterItCameBack) {
  NetNode a("node-a"), b("node-b");
  auto first = Shuffle({&a, &b}, "before", 1000);
  EXPECT_EQ(first[0].first + first[1].first, 2000);
  // node-b goes away while node-a waits for its rows of a new statement.
  a.net.Register(Grant("during", {&a, &b}, std::string(32, 'd')));
  auto in = a.node->OpenInbound(a.Spec("during", {"node-a", "node-b"}, 8));
  auto began = std::chrono::steady_clock::now();
  b.net.Stop();
  auto r = WithDeadline(
      [&] {
        try {
          a.Consume("during", "SELECT count(*) FROM hardcharger_exchange_scan('during', 0)");
          return std::string();
        } catch (const std::exception& e) {
          return std::string(e.what());
        }
      },
      30s);
  const auto took = std::chrono::steady_clock::now() - began;
  EXPECT_NE(r.find("node node-b was lost before its final frame"), std::string::npos) << r;
  EXPECT_LT(took, 3s) << "a closed connection is a lost node at once";
  // A new node-b (new process, new port): a statement registered from now on works.
  NetNode b2("node-b");
  auto after = Shuffle({&a, &b2}, "after", 1000);
  EXPECT_EQ(after[0].first + after[1].first, 2000);
}

TEST(ExchangeNetwork, RowsWrittenByAnotherVersionAreRefusedNamingBothFormats) {
  // node-b stands in for a node of another server version in the middle of a rolling upgrade:
  // its DATA frames say what their payload is written as, and node-a, which reads another
  // format, fails the exchange instead of reading them.
  NetNode a("node-a"), b("node-b");
  const PayloadFormat ours = PayloadFormat::Local();
  ASSERT_EQ(ours.layout, 1u);
  ASSERT_GT(ours.duckdb, 0u);
  EXPECT_EQ(a.node->payload_format(), ours);
  const PayloadFormat theirs{ours.layout, ours.duckdb + 1};
  b.node->SetPayloadFormat(theirs);
  const std::vector<std::string> names = {"node-a", "node-b"};
  for (auto* n : {&a, &b}) n->net.Register(Grant("upgrade", {&a, &b}, std::string(32, 'u')));
  for (auto* n : {&a, &b}) n->node->OpenInbound(n->Spec("upgrade", names, 8));
  auto consume = [](NetNode& node) {
    try {
      node.Consume("upgrade", "SELECT count(*) FROM hardcharger_exchange_scan('upgrade', 0)");
      return std::string();
    } catch (const std::exception& e) {
      return std::string(e.what());
    }
  };
  // Both produce: each one's rows for the other are refused there.
  std::vector<std::future<std::string>> producers;
  for (auto* n : {&a, &b})
    producers.push_back(std::async(std::launch::async, [&, n] {
      try {
        n->Produce(n->Spec("upgrade", names, 8), "SELECT i, 'v' || i FROM range(200000) t(i)");
        return std::string();
      } catch (const std::exception& e) {
        return std::string(e.what());
      }
    }));
  const std::string at_a = WithDeadline([&] { return consume(a); }, 30s);
  const std::string at_b = WithDeadline([&] { return consume(b); }, 30s);
  // Each node refuses the other's rows and tells it so, and the two refusals cross: a reader
  // fails with its own or with the one the other node sent it, whichever came first. Either
  // names both nodes and both formats; neither reads a row.
  const std::string a_refuses = "node node-b sent rows in the payload format " + theirs.ToString() + " and node node-a reads " + ours.ToString();
  const std::string b_refuses = "node node-a sent rows in the payload format " + ours.ToString() + " and node node-b reads " + theirs.ToString();
  bool own_refusal_seen = false;
  for (const auto* at : {&at_a, &at_b}) {
    const bool a_said = at->find(a_refuses) != std::string::npos, b_said = at->find(b_refuses) != std::string::npos;
    EXPECT_TRUE(a_said || b_said) << *at;
    EXPECT_NE(at->find("different versions of the server"), std::string::npos) << *at;
    own_refusal_seen = own_refusal_seen || (at == &at_a ? a_said : b_said);
  }
  // Whichever refusal was first anywhere, it was read by the node that made it.
  EXPECT_TRUE(own_refusal_seen) << at_a << "\n" << at_b;
  // The producers end (told by the node that refused their rows), they do not wait for credit for good.
  for (auto& producer : producers) {
    ASSERT_EQ(producer.wait_for(30s), std::future_status::ready);
    producer.get();
  }
  // Nodes of one format still exchange.
  b.node->SetPayloadFormat(ours);
  auto after = Shuffle({&a, &b}, "same", 1000);
  EXPECT_EQ(after[0].first + after[1].first, 2000);
}

TEST(ExchangeNetwork, ANodeWhoseExchangePortCannotBeReachedIsNamedWithThePort) {
  // A port nothing listens on (bound, so no other process takes it) stands in for a port a
  // firewall keeps closed between the nodes: the statement's error names the node, the
  // address dialed and the option that sets the port.
  NetNode a("node-a", 1500ms);
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
  socklen_t len = sizeof(addr);
  getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
  const std::string endpoint = "127.0.0.1:" + std::to_string(ntohs(addr.sin_port));
  StatementGrant g;
  g.statement = "closed";
  g.nodes = {"node-a", "node-z"};
  g.endpoints = {a.net.endpoint(), endpoint};
  g.secret = std::string(32, 'c');
  a.net.Register(g);
  auto in = a.node->OpenInbound(a.Spec("closed", {"node-a", "node-z"}, 4));
  auto r = WithDeadline(
      [&] {
        try {
          a.Consume("closed", "SELECT count(*) FROM hardcharger_exchange_scan('closed', 0)");
          return std::string();
        } catch (const std::exception& e) {
          return std::string(e.what());
        }
      },
      30s);
#ifdef _WIN32
  closesocket(fd);  // a Winsock handle: the CRT's close() fails fast on it
#else
  close(fd);
#endif
  EXPECT_NE(r.find("node node-z can't be reached on its exchange connection at " + endpoint), std::string::npos) << r;
  EXPECT_NE(r.find("cluster_exchange_port"), std::string::npos) << r;
}

TEST(ExchangeNetwork, ASilentNodeIsLostWithinTheTimeout) {
  // A peer whose connection carries no bytes at all (not even heartbeats) for the timeout is lost; a raw TCP
  // listener that accepts and never answers stands in for a frozen process.
  NetNode a("node-a", 1500ms);
  Counter counter;
  // (Winsock is started: the node's network above started it.)
  const auto fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
  ASSERT_EQ(listen(fd, 4), 0);
  socklen_t len = sizeof(addr);
  getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
  StatementGrant g;
  g.statement = "frozen";
  g.nodes = {"node-a", "node-z"};
  g.endpoints = {a.net.endpoint(), "127.0.0.1:" + std::to_string(ntohs(addr.sin_port))};
  g.secret = std::string(32, 'f');
  a.net.Register(g);
  auto in = a.node->OpenInbound(a.Spec("frozen", {"node-a", "node-z"}, 4));
  const auto began = std::chrono::steady_clock::now();
  auto r = WithDeadline(
      [&] {
        try {
          a.Consume("frozen", "SELECT count(*) FROM hardcharger_exchange_scan('frozen', 0)");
          return std::string();
        } catch (const std::exception& e) {
          return std::string(e.what());
        }
      },
      30s);
  const auto took = std::chrono::steady_clock::now() - began;
#ifdef _WIN32
  closesocket(fd);
#else
  close(fd);
#endif
  EXPECT_NE(r.find("node node-z"), std::string::npos) << r;
  EXPECT_LT(took, 12s) << r;  // the handshake limit (min(timeout, 10 s)) or the silence bound
  EXPECT_GT(took, 1s) << r;
}

TEST(ExchangeNetwork, HeartbeatsKeepAnIdleConnectionAlivePastTheTimeout) {
  NetNode a("node-a", 1000ms), b("node-b", 1000ms);
  a.net.Register(Grant("idle", {&a, &b}, std::string(32, 'i')));
  b.net.Register(Grant("idle", {&a, &b}, std::string(32, 'i')));
  std::this_thread::sleep_for(3500ms);  // 3.5 x the timeout with no frames at all
  EXPECT_EQ(a.net.stats().losses, 0u);
  EXPECT_EQ(b.net.stats().losses, 0u);
  EXPECT_GT(a.net.stats().heartbeats_received, 5u);
  auto got = Shuffle({&a, &b}, "idle2", 5000);
  EXPECT_EQ(got[0].first + got[1].first, 10000);
}

TEST(ExchangeNetwork, FramesWithoutTheStatementsCredentialAreRefused) {
  // node-b registered the statement with another secret (not what the coordinator gave node-a): its frames to
  // node-a are refused, nothing lands.
  NetNode a("node-a"), b("node-b");
  a.net.Register(Grant("cred", {&a, &b}, std::string(32, 'A')));
  b.net.Register(Grant("cred", {&a, &b}, std::string(32, 'B')));
  Frame f;
  f.kind = FrameKind::kData;
  f.key = {"cred", 0};
  f.sender = b.net.self();
  f.rows = 1;
  f.payload = std::make_shared<const std::string>(100, 'x');
  b.net.Send(b.net.IdOf("node-a"), f);
  // and a node that is not a participant at all
  NetNode c("node-c");
  c.net.Register(Grant("cred", {&b, &c}, std::string(32, 'A')));
  c.net.Send(c.net.IdOf("node-b"), f);
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while ((a.net.stats().rejected < 1 || b.net.stats().rejected < 1) && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(20ms);
  EXPECT_EQ(a.net.stats().rejected, 1u);
  EXPECT_EQ(b.net.stats().rejected, 1u);
  EXPECT_EQ(a.node->FindInbound({"cred", 0}), nullptr) << "a refused frame reached the exchange";
  // A node may not register a running statement with another secret.
  EXPECT_THROW(a.net.Register(Grant("cred", {&a, &b}, std::string(32, 'C'))), std::runtime_error);
}

TEST(ExchangeNetwork, ThroughputBetweenTwoNodes) {
  // 1 MiB frames, one direction, plaintext loopback: what one ordered node pair carries.
  NetworkOptions oa = Options("node-a"), ob = Options("node-b");
  Counter ca, cb;  // outlive the networks' threads
  ExchangeNetwork a(oa), b(ob);
  a.Attach(&ca);
  b.Attach(&cb);
  a.Start();
  b.Start();
  StatementGrant g;
  g.statement = "throughput";
  g.nodes = {"node-a", "node-b"};
  g.endpoints = {a.endpoint(), b.endpoint()};
  g.secret = std::string(32, 't');
  a.Register(g);
  b.Register(g);
  const int frames = std::getenv("HC_XNET_FRAMES") ? std::atoi(std::getenv("HC_XNET_FRAMES")) : 2048;
  auto payload = std::make_shared<const std::string>(1 << 20, 'x');
  const auto began = std::chrono::steady_clock::now();
  for (int i = 0; i < frames; ++i) {
    Frame f;
    f.kind = FrameKind::kData;
    f.key = {"throughput", 0};
    f.sequence = static_cast<uint64_t>(i);
    f.payload = payload;
    a.Send(a.IdOf("node-b"), std::move(f));
  }
  while (cb.frames < static_cast<uint64_t>(frames) && std::chrono::steady_clock::now() - began < 120s)
    std::this_thread::sleep_for(1ms);
  const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
  ASSERT_EQ(cb.frames.load(), static_cast<uint64_t>(frames));
  std::cout << "exchange network throughput (plaintext, loopback, 1 MiB frames): " << frames << " MiB in " << s
            << " s = " << static_cast<int>(frames / s) << " MiB/s\n";
}
