// Node identities (the SAN URI a node certificate carries) and the memory limit a node
// records about itself (cluster.hpp).
#include <gtest/gtest.h>

#include "cluster.hpp"
#include "cluster_memory.hpp"
#include "cluster_planner.hpp"
#include "cluster_stages.hpp"
#include "cluster_transaction.hpp"
#include "duckdb_sql.hpp"
#include "platform.hpp"
#include "sql_functions.hpp"
#include "stage_failure.hpp"
#include "write_orphans.hpp"

#include <arrow/api.h>

#include <algorithm>
#include <atomic>

#include <filesystem>

using hardcharger::IsNodeIdentity;
using hardcharger::MemoryLimitBytes;
using hardcharger::NodeIdentityUri;
using hardcharger::ParseNodeIdentityUri;

TEST(WriteSweepCatalogs, WaitsForTheLastCatalogTransactionAcrossCommitRollbackAndClose) {
  hardcharger::WriteSweepCatalogs catalogs;
  using Change = hardcharger::WriteSweepCatalogs::Change;
  hardcharger::ClusterObjectTransaction committed, rolled_back;
  committed.ArmCatalogChange(std::make_shared<Change>(catalogs), true);
  rolled_back.ArmCatalogChange(std::make_shared<Change>(catalogs), true);
  {
    hardcharger::ClusterObjectTransaction closing;
    closing.ArmCatalogChange(std::make_shared<Change>(catalogs), true);
    EXPECT_FALSE(catalogs.TrySweep().owns_lock());
    committed.Committed();
    rolled_back.RolledBack();
    EXPECT_FALSE(catalogs.TrySweep().owns_lock());
  }
  EXPECT_TRUE(catalogs.TrySweep().owns_lock());
}

TEST(FeedingStageFailure, PrefersTheOriginToTheFirstAbortOrCancellationInEitherOrder) {
  using hardcharger::FeedingStageFailure;
  using hardcharger::NamedAnswer;
  using hardcharger::NodeAnswer;
  for (const std::string cause : {
           "execution_error: Invalid Input Error: cannot cancel an exchange order",
           "client_connection_failed: node-c closed the connection",
           "execution_error: Invalid Error: exchange xp/0 partition 0: node node-c was lost before its final frame: "
           "node node-c closed its exchange connection"}) {
    NodeAnswer origin = NamedAnswer("node-c", "", cause);
    for (const std::string reason : {"the producing statement ended before its final frame", "Invalid Input Error: cannot cancel an exchange order"}) {
      NodeAnswer receiver = NamedAnswer("node-a", "", "execution_error: Invalid Error: exchange xp/0: node node-c: " + reason);
      receiver.stopped_siblings = true;
      NodeAnswer cancelled = NamedAnswer("node-b", "", "statement_cancelled: the statement was cancelled (cancelled)");
      std::vector<NodeAnswer> answers{receiver, cancelled, origin};
      EXPECT_EQ(FeedingStageFailure(answers), &answers.back());
      std::reverse(answers.begin(), answers.end());
      EXPECT_EQ(FeedingStageFailure(answers), &answers.front());
    }
  }
}

TEST(ClusterNodeUnreachable, CountsAClosedOrResetExchangeConnectionAsALostNode) {
  using hardcharger::ClusterNodeUnreachable;
  const std::string lost =
      "execution_error: Invalid Error: exchange xp/0 partition 0: node node-c was lost before its final frame: ";
  EXPECT_TRUE(ClusterNodeUnreachable(lost + "node node-c closed its exchange connection"));
  // How a node killed on Windows shows: its sockets are reset, not closed.
  EXPECT_TRUE(ClusterNodeUnreachable(lost +
                                     "node node-c: the exchange connection broke: An existing connection was forcibly "
                                     "closed by the remote host"));
  EXPECT_TRUE(ClusterNodeUnreachable(lost + "node node-c: the exchange connection broke: Connection reset by peer"));
  // An error the statement raised on a live node is not a lost node.
  EXPECT_FALSE(ClusterNodeUnreachable(
      "execution_error: Invalid Input Error: Conversion Error: Could not convert string 'x' to INT32"));
}

TEST(ClusterLostNodeNamedIn, IsTheNodeWhereTheErrorBeganNotTheOnesThatPassedItOn) {
  using hardcharger::ClusterLostNodeNamedIn;
  const std::vector<std::string> nodes{"node-a", "node-b", "node-c"};
  // As a node killed on Windows reached the coordinator: through a live peer, which named itself first.
  const std::string relayed =
      "Invalid Input Error: fragment: reading node node-b's rows failed: execution_error: Invalid Error: exchange "
      "xp-4f6e1148a9e5988b/0 partition 1: node node-c was lost before its final frame: node node-c: the exchange "
      "connection broke: An existing connection was forcibly closed by the remote host";
  EXPECT_EQ(ClusterLostNodeNamedIn(relayed, nodes, "node-a"), std::vector<std::string>{"node-c"});
  // Through the coordinator itself, which is never the lost one.
  const std::string direct =
      "reading node node-a's rows failed: execution_error: Invalid Error: exchange xp/0 partition 0: node node-c "
      "was lost before its final frame: node node-c closed its exchange connection";
  EXPECT_EQ(ClusterLostNodeNamedIn(direct, nodes, "node-a"), std::vector<std::string>{"node-c"});
  EXPECT_EQ(ClusterLostNodeNamedIn("node node-b has not answered on its cluster port for 10 seconds", nodes, "node-a"),
            std::vector<std::string>{"node-b"});
  EXPECT_TRUE(ClusterLostNodeNamedIn("node node-a has not answered", nodes, "node-a").empty());
  EXPECT_TRUE(ClusterLostNodeNamedIn("the exchange connection broke", nodes, "node-a").empty());
  // A longer name is not a shorter one.
  EXPECT_EQ(ClusterLostNodeNamedIn("node node-10 closed its exchange connection", {"node-1", "node-10"}, "node-2"),
            std::vector<std::string>{"node-10"});
}

TEST(NodeIdentity, RoundTrips) {
  const std::string uri = NodeIdentityUri("5F4A3A1E-7F0E-4C9F-9A7E-2F0C7A5A1D11", "node-a");
  EXPECT_EQ(uri, "hardcharger://5f4a3a1e-7f0e-4c9f-9a7e-2f0c7a5a1d11/node-a");  // the cluster id lowered
  ASSERT_TRUE(IsNodeIdentity(uri));
  const auto parsed = ParseNodeIdentityUri(uri);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->first, "5f4a3a1e-7f0e-4c9f-9a7e-2f0c7a5a1d11");
  EXPECT_EQ(parsed->second, "node-a");
}

TEST(NodeIdentity, SchemeIsCaseInsensitiveNodeNameIsNot) {
  const auto parsed = ParseNodeIdentityUri("HardCharger://abc/Node-A");
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->first, "abc");
  EXPECT_EQ(parsed->second, "Node-A");
}

TEST(NodeIdentity, RefusesWhatIsNotOne) {
  for (const char* bad : {"", "hardcharger://", "hardcharger:///node", "hardcharger://cluster", "hardcharger://cluster/",
                          "hardcharger://cluster/a/b", "spiffe://cluster/node", "ops@example.com", "node-a"}) {
    EXPECT_FALSE(ParseNodeIdentityUri(bad)) << bad;
  }
  EXPECT_FALSE(IsNodeIdentity("spiffe://x/y"));
  EXPECT_TRUE(IsNodeIdentity("hardcharger://x/y"));
  EXPECT_FALSE(IsNodeIdentity("hardcharger://"));
}

TEST(MemoryLimit, ReadsDuckDBsSpellings) {
  EXPECT_EQ(MemoryLimitBytes("8GB", 0), 8'000'000'000);
  EXPECT_EQ(MemoryLimitBytes("512MiB", 0), 536'870'912);
  EXPECT_EQ(MemoryLimitBytes("1.5 GiB", 0), 1'610'612'736);
  EXPECT_EQ(MemoryLimitBytes("75%", 1'000'000), 750'000);
  EXPECT_EQ(MemoryLimitBytes("80%", 64LL << 30), (64LL << 30) * 8 / 10);
  EXPECT_EQ(MemoryLimitBytes("1024", 0), 1024);
}

TEST(MemoryLimit, RefusesWhatItCannotRead) {
  EXPECT_FALSE(MemoryLimitBytes("", 1));
  EXPECT_FALSE(MemoryLimitBytes("lots", 1));
  EXPECT_FALSE(MemoryLimitBytes("8 parsecs", 1));
  EXPECT_FALSE(MemoryLimitBytes("75%", 0));  // no total to take a share of
}

// ---- Cluster objects: what a statement makes that every node must make (cluster_objects.hpp) ----

#include "cluster_objects.hpp"
#include "sessions.hpp"
#include "duckdb_v2.hpp"

using hardcharger::ClassifyClusterObject;
using hardcharger::ClusterObjectContext;
using hardcharger::DecryptClusterPayload;
using hardcharger::EncryptClusterPayload;

namespace {

class ClusterObjects : public ::testing::Test {
 protected:
  static void SetUpTestSuite() {
    chargewire_duckdb::Call([](auto* e) { return duckdb_v2_environment_create(environment_.out(), e); });
    chargewire_duckdb::Call([](auto* e) {
      return duckdb_v2_instance_create_with_options(environment_.get(), nullptr, nullptr, 0, instance_.out(), e);
    });
    chargewire_duckdb::Call([](auto* e) { return duckdb_v2_connection_create(instance_.get(), connection_.out(), e); });
  }
  static void TearDownTestSuite() {
    connection_.reset();
    instance_.reset();
    environment_.reset();
  }
  // Classifies `sql` as a statement of `type` that just ran, in a session whose current
  // catalog "memory" is a DuckDB one and whose "lake" is a DuckLake.
  std::optional<hardcharger::ClusterObject> Classify(DUCKDB_V2_STATEMENT_TYPE type, const std::string& sql) {
    sql_ = sql;
    auto pieces = hardcharger::SplitStatements(connection_.get(), sql_);
    if (pieces.size() != 1) return std::nullopt;
    ClusterObjectContext context;
    context.catalog_type = [](const std::string& catalog) {
      return catalog == "memory" || catalog == "local" ? "duckdb" : catalog == "lake" ? "ducklake" : "";
    };
    context.current_catalog = [] { return "memory"; };
    return ClassifyClusterObject(type, pieces[0], context);
  }
  std::string sql_;
  static chargewire_duckdb::Environment environment_;
  static chargewire_duckdb::Instance instance_;
  static chargewire_duckdb::Connection connection_;
};
chargewire_duckdb::Environment ClusterObjects::environment_;
chargewire_duckdb::Instance ClusterObjects::instance_;
chargewire_duckdb::Connection ClusterObjects::connection_;

TEST_F(ClusterObjects, SecretsPersistentOnly) {
  auto s = Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE, "CREATE PERSISTENT SECRET s3_main (TYPE s3, KEY_ID 'k', SECRET 'v')");
  ASSERT_TRUE(s);
  EXPECT_EQ(s->kind, "secret");
  EXPECT_EQ(s->name, "s3_main");
  EXPECT_FALSE(Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE, "CREATE SECRET tmp (TYPE s3, KEY_ID 'k', SECRET 'v')"));
  EXPECT_FALSE(Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE, "CREATE TEMPORARY SECRET tmp (TYPE s3, KEY_ID 'k', SECRET 'v')"));
  auto d = Classify(DUCKDB_V2_STATEMENT_TYPE_DROP, "DROP PERSISTENT SECRET IF EXISTS s3_main");
  ASSERT_TRUE(d);
  EXPECT_EQ(d->name, "s3_main");
  EXPECT_FALSE(Classify(DUCKDB_V2_STATEMENT_TYPE_DROP, "DROP SECRET tmp"));
  auto unnamed = Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE, "CREATE OR REPLACE PERSISTENT SECRET (TYPE s3, KEY_ID 'k', SECRET 'v')");
  ASSERT_TRUE(unnamed);
  EXPECT_EQ(unnamed->name, "__default");
}

TEST_F(ClusterObjects, ObjectsInLocalCatalogsOnly) {
  auto m = Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE_FUNC, "CREATE MACRO twice(x) AS 2 * x");
  ASSERT_TRUE(m);
  EXPECT_EQ(m->kind, "macro");
  EXPECT_EQ(m->name, "twice");
  EXPECT_FALSE(Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE_FUNC, "CREATE TEMP MACRO once(x) AS x"));
  auto v = Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE, "CREATE OR REPLACE VIEW local.main.v AS SELECT 1");
  ASSERT_TRUE(v);
  EXPECT_EQ(v->kind, "view");
  EXPECT_EQ(v->name, "local.main.v");
  EXPECT_FALSE(Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE, "CREATE VIEW lake.main.v AS SELECT 1"));  // the lake has it
  // catalog.name, as DuckDB's binder reads it: the lake's view, or one of the catalog "local".
  EXPECT_FALSE(Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE, "CREATE VIEW lake.v AS SELECT 1"));
  EXPECT_FALSE(Classify(DUCKDB_V2_STATEMENT_TYPE_DROP, "DROP VIEW IF EXISTS lake.v"));
  auto in_local = Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE, "CREATE VIEW local.v AS SELECT 1");
  ASSERT_TRUE(in_local);
  EXPECT_EQ(in_local->name, "local.v");
  auto in_schema = Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE, "CREATE VIEW main.v AS SELECT 1");  // schema main of memory
  ASSERT_TRUE(in_schema);
  EXPECT_EQ(in_schema->name, "main.v");
  EXPECT_FALSE(Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE, "CREATE TABLE t (i INTEGER)"));           // data, not an object
  auto t = Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE, "CREATE TYPE mood AS ENUM ('sad', 'ok')");
  ASSERT_TRUE(t);
  EXPECT_EQ(t->kind, "type");
  auto drop = Classify(DUCKDB_V2_STATEMENT_TYPE_DROP, "DROP MACRO IF EXISTS main.twice");
  ASSERT_TRUE(drop);
  EXPECT_EQ(drop->name, "main.twice");
}

TEST_F(ClusterObjects, RecordsCarryTheNameAsItResolved) {
  // The record names the object as it resolved where it ran (catalog.schema.name), whatever
  // the statement wrote, so another node makes or drops exactly that one.
  auto v = Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE, "CREATE OR REPLACE VIEW public_report AS SELECT * FROM payroll");
  ASSERT_TRUE(v);
  EXPECT_TRUE(v->creates);
  EXPECT_EQ(v->parts, std::vector<std::string>{"public_report"});
  EXPECT_EQ(hardcharger::QualifiedClusterSql(*v, "memory", "sandbox", "public_report", std::nullopt),
            "CREATE OR REPLACE VIEW \"memory\".\"sandbox\".\"public_report\" AS SELECT * FROM payroll");
  auto m = Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE_FUNC, "CREATE MACRO IF NOT EXISTS \"Sand Box\".fee(x) AS 0");
  ASSERT_TRUE(m);
  EXPECT_EQ(m->parts, (std::vector<std::string>{"sand box", "fee"}));
  EXPECT_EQ(hardcharger::QualifiedClusterSql(*m, "memory", "Sand Box", "fee", std::nullopt),
            "CREATE MACRO IF NOT EXISTS \"memory\".\"Sand Box\".\"fee\"(x) AS 0");
  auto d = Classify(DUCKDB_V2_STATEMENT_TYPE_DROP, "DROP VIEW IF EXISTS public_report");
  ASSERT_TRUE(d);
  EXPECT_FALSE(d->creates);
  EXPECT_EQ(hardcharger::QualifiedClusterSql(*d, "memory", "main", "public_report", std::nullopt),
            "DROP VIEW IF EXISTS \"memory\".\"main\".\"public_report\"");
  // An ENUM made from a query is recorded with the labels the query gave, never the query.
  auto e = Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE, "CREATE TYPE leak AS ENUM (SELECT name FROM payroll) -- note");
  ASSERT_TRUE(e);
  EXPECT_NE(e->enum_query_begin, std::string::npos);
  EXPECT_EQ(hardcharger::QualifiedClusterSql(*e, "memory", "sandbox", "leak", std::vector<std::string>{"a", "it's"}),
            "CREATE TYPE \"memory\".\"sandbox\".\"leak\" AS ENUM ('a', 'it''s')");
  auto nested = Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE, "CREATE TYPE leak AS ENUM ((SELECT 'x'))");
  ASSERT_TRUE(nested);
  EXPECT_NE(nested->enum_query_begin, std::string::npos);
  auto literal = Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE, "CREATE TYPE mood AS ENUM ('sad', 'ok')");
  ASSERT_TRUE(literal);
  EXPECT_EQ(literal->enum_query_begin, std::string::npos);
  // A two-part name whose first part is a local catalog (and no schema of the current one).
  auto local = Classify(DUCKDB_V2_STATEMENT_TYPE_CREATE, "CREATE VIEW local.v AS SELECT 1");
  ASSERT_TRUE(local);
  EXPECT_EQ(local->parts, (std::vector<std::string>{"local", "v"}));
}

TEST(StageOwner, TwoTokensOfOneUserOwnOnlyTheirOwnStages) {
  // A stage is read only by the identity that made it: the same name with other limits on its
  // token (catalog rules, a readonly role) is someone else, and the name still comes first.
  chargewire::Principal full{.name = "admin", .role = "admin"};
  chargewire::Principal limited = full;
  limited.claims["catalog_access"] = boost::json::array{boost::json::object{{"catalog", "memory"}, {"access", "read"}}};
  chargewire::Principal readonly = full;
  readonly.role = "readonly";
  const std::string owner = hardcharger::StageOwnerOf(full);
  EXPECT_EQ(owner, hardcharger::StageOwnerOf(full));
  EXPECT_NE(owner, hardcharger::StageOwnerOf(limited));
  EXPECT_NE(owner, hardcharger::StageOwnerOf(readonly));
  EXPECT_EQ(owner.substr(0, owner.find('\n')), "admin");
}

TEST_F(ClusterObjects, CatalogsExtensionsSettings) {
  auto a = Classify(DUCKDB_V2_STATEMENT_TYPE_ATTACH, "ATTACH 'ducklake:postgres:dbname=lake' AS lake (DATA_PATH 's3://b/')");
  ASSERT_TRUE(a);
  EXPECT_EQ(a->kind, "catalog");
  EXPECT_EQ(a->name, "lake");
  auto unnamed = Classify(DUCKDB_V2_STATEMENT_TYPE_ATTACH, "ATTACH '/data/sales.duckdb'");
  ASSERT_TRUE(unnamed);
  EXPECT_EQ(unnamed->name, "sales");
  auto d = Classify(DUCKDB_V2_STATEMENT_TYPE_DETACH, "DETACH DATABASE IF EXISTS lake");
  ASSERT_TRUE(d);
  EXPECT_EQ(d->name, "lake");
  auto l = Classify(DUCKDB_V2_STATEMENT_TYPE_LOAD, "LOAD spatial");
  ASSERT_TRUE(l);
  EXPECT_EQ(l->kind, "extension");
  EXPECT_EQ(l->name, "spatial");
  auto i = Classify(DUCKDB_V2_STATEMENT_TYPE_LOAD, "FORCE INSTALL h3 FROM community");
  ASSERT_TRUE(i);
  EXPECT_EQ(i->name, "h3");
  for (const auto* sql : {"SET GLOBAL TimeZone = 'Asia/Tokyo'", "SET memory_limit = '1GB'",
                          "SET SESSION TimeZone = 'UTC'", "SET threads_per_session = 2",
                          "SET GLOBAL hardcharger.query_timeout = 5", "RESET GLOBAL TimeZone",
                          "SET GLOBAL threads = 4 ON CLUSTER", "RESET GLOBAL threads ON CLUSTER"}) {
    EXPECT_FALSE(Classify(DUCKDB_V2_STATEMENT_TYPE_SET, sql)) << sql;
  }
  EXPECT_FALSE(Classify(DUCKDB_V2_STATEMENT_TYPE_VARIABLE_SET, "SET VARIABLE x = 1"));
}

TEST_F(ClusterObjects, RowsStoredInTheEnginesBufferPoolComeBackAsTheyWere) {
  // The real pool (cluster_memory.cc): batches of every shape a split makes (whole, sliced,
  // with NULLs, empty strings, a few rows, many) are stored as blocks, evicted under a
  // small memory limit, and read back equal.
  auto buffers = hardcharger::EngineRowBuffers(instance_.get());
  auto schema = arrow::schema({arrow::field("k", arrow::int64()), arrow::field("s", arrow::utf8()),
                               arrow::field("d", arrow::decimal128(38, 2)), arrow::field("b", arrow::boolean())});
  auto make = [&](int64_t from, int64_t count) {
    arrow::Int64Builder keys;
    arrow::StringBuilder texts;
    arrow::Decimal128Builder decimals(arrow::decimal128(38, 2));
    arrow::BooleanBuilder flags;
    for (int64_t i = from; i < from + count; ++i) {
      (void)keys.Append(i);
      if (i % 7 == 0) {
        (void)texts.AppendNull();
      } else {
        (void)texts.Append(i % 5 == 0 ? std::string() : "row " + std::to_string(i) + std::string(static_cast<std::size_t>(i % 40), 'x'));
      }
      (void)decimals.Append(arrow::Decimal128(i * 100 + 7));
      if (i % 3 == 0) {
        (void)flags.AppendNull();
      } else {
        (void)flags.Append(i % 2 == 0);
      }
    }
    return arrow::RecordBatch::Make(schema, count, {keys.Finish().ValueOrDie(), texts.Finish().ValueOrDie(),
                                                    decimals.Finish().ValueOrDie(), flags.Finish().ValueOrDie()});
  };
  chargewire_duckdb::RunSql(connection_.get(), "SET memory_limit = '64MiB'");
  std::vector<std::vector<std::shared_ptr<arrow::RecordBatch>>> runs;
  std::vector<std::shared_ptr<hardcharger::StoredRows>> stored;
  // Tiny runs first (a partition of an aggregate's few groups), then 200 MiB of large ones.
  runs.push_back({make(0, 3), make(3, 2)});
  runs.push_back({make(100, 1)});
  runs.push_back({make(0, 1000)->Slice(13, 5), make(0, 1000)->Slice(990), make(0, 10)->Slice(10)});
  for (int64_t i = 0; i < 50; ++i) runs.push_back({make(i * 100000, 50000)->Slice(1), make(i * 100000 + 50000, 50000)});
  int64_t bytes = 0;
  for (const auto& run : runs) {
    stored.push_back(buffers->Store(run));
    EXPECT_EQ(stored.back()->batches(), static_cast<int64_t>(run.size()));
    bytes += stored.back()->bytes();
  }
  EXPECT_GT(bytes, int64_t{128} << 20);  // twice the limit: most of it was evicted
  EXPECT_TRUE(std::any_of(stored.begin(), stored.end(), [](const auto& rows) { return rows->evicted(); }));
  for (int pass = 0; pass < 2; ++pass) {
    for (std::size_t i = 0; i < runs.size(); ++i) {
      auto back = stored[i]->Load();
      ASSERT_EQ(back.size(), runs[i].size());
      for (std::size_t j = 0; j < back.size(); ++j) {
        ASSERT_TRUE(back[j]->Equals(*runs[i][j])) << "run " << i << " batch " << j << ": " << back[j]->num_rows()
                                                  << " rows, not " << runs[i][j]->num_rows();
      }
    }
  }
  // A batch read back keeps its block pinned for as long as it lives, whatever else is let go.
  auto held = stored[0]->Load();
  stored.clear();
  EXPECT_TRUE(held[0]->Equals(*runs[0][0]));
  held.clear();
  chargewire_duckdb::RunSql(connection_.get(), "RESET memory_limit");
}

TEST(ClusterPayload, RoundTripsAndRefusesOtherKeys) {
  const std::string sql = "CREATE PERSISTENT SECRET s (TYPE s3, KEY_ID 'AKIA', SECRET 'hunter2')";
  const std::string payload = EncryptClusterPayload("key-one", sql);
  EXPECT_TRUE(payload.starts_with("v1:"));
  EXPECT_EQ(payload.find("hunter2"), std::string::npos);
  EXPECT_NE(payload, EncryptClusterPayload("key-one", sql));  // a fresh nonce each time
  EXPECT_EQ(DecryptClusterPayload("key-one", payload), sql);
  EXPECT_THROW(DecryptClusterPayload("key-two", payload), std::runtime_error);
  EXPECT_THROW(DecryptClusterPayload("key-one", payload.substr(0, payload.size() - 4) + "AAAA"), std::runtime_error);
  EXPECT_THROW(DecryptClusterPayload("key-one", "v0:nope"), std::runtime_error);
  EXPECT_EQ(DecryptClusterPayload("k", EncryptClusterPayload("k", "")), "");
}

}  // namespace

// ---- Sessions let go of on a node that did not answer ----

TEST(AbandonedSessions, AreEndedWhenTheNodeIsHeardAgainAndForgottenWhenItLeaves) {
  using hardcharger::AbandonedSession;
  using hardcharger::WhatOfAbandonedSession;
  using std::chrono::seconds;
  hardcharger::ClusterMember member;
  member.state = "ready";
  // Its last heartbeat is from before the session was let go of: silent still.
  member.heartbeat_age_seconds = 12.0;
  EXPECT_EQ(WhatOfAbandonedSession(&member, seconds(3)), AbandonedSession::kWait);
  EXPECT_EQ(WhatOfAbandonedSession(&member, seconds(12)), AbandonedSession::kWait);
  // Heard since.
  member.heartbeat_age_seconds = 0.4;
  EXPECT_EQ(WhatOfAbandonedSession(&member, seconds(3)), AbandonedSession::kEnd);
  // A node that takes no new work still has the session, and answers.
  member.state = "draining";
  EXPECT_EQ(WhatOfAbandonedSession(&member, seconds(3)), AbandonedSession::kEnd);
  // Never heard (a peer of the list that has not answered yet).
  member.state = "unreachable";
  member.heartbeat_age_seconds.reset();
  EXPECT_EQ(WhatOfAbandonedSession(&member, seconds(3)), AbandonedSession::kWait);
  // Its last word was that it stops: the process and its sessions are gone, however fresh the row.
  member.state = "gone";
  member.heartbeat_age_seconds = 0.4;
  EXPECT_EQ(WhatOfAbandonedSession(&member, seconds(3)), AbandonedSession::kForget);
  // In the membership no more.
  EXPECT_EQ(WhatOfAbandonedSession(nullptr, seconds(3)), AbandonedSession::kForget);
}

// ---- Stages (cluster_stages.hpp) ----

TEST(ClusterStages, HoldsRowsForTheirPrincipalOnly) {
  hardcharger::ClusterStages stages;
  auto schema = arrow::schema({arrow::field("k", arrow::int64())});
  auto shape = arrow::Table::MakeEmpty(schema).ValueOrDie();
  stages.Put("st-1", "alice", shape, true);
  ASSERT_NE(stages.Get("st-1", "alice"), nullptr);
  EXPECT_EQ(stages.Get("st-1", "alice")->num_rows(), 0);
  EXPECT_EQ(stages.Get("st-1", "bob"), nullptr);   // someone else's id names nothing
  EXPECT_EQ(stages.Get("st-2", "alice"), nullptr);
  auto listed = stages.List();
  ASSERT_EQ(listed.size(), 1u);
  EXPECT_TRUE(listed[0].declared_only);
  EXPECT_EQ(listed[0].principal, "alice");
  // The rows replace the shape.
  arrow::Int64Builder builder;
  ASSERT_TRUE(builder.AppendValues({1, 2, 3}).ok());
  auto rows = arrow::Table::Make(schema, {builder.Finish().ValueOrDie()});
  stages.Put("st-1", "alice", rows, false);
  EXPECT_EQ(stages.Get("st-1", "alice")->num_rows(), 3);
  EXPECT_FALSE(stages.List()[0].declared_only);
  EXPECT_GT(stages.List()[0].bytes, 0);
  stages.Remove("st-1");
  EXPECT_EQ(stages.Get("st-1", "alice"), nullptr);
  EXPECT_TRUE(stages.List().empty());
  stages.Remove("st-1");  // twice is fine
}

TEST(ClusterStages, AStageIdStaysWithTheUserThatCreatedIt) {
  // Whoever knows an id must not declare, fill or replace a stage under it while its
  // principal holds it: the reader of alice's stage would read bob's rows.
  hardcharger::ClusterStages stages;
  auto schema = arrow::schema({arrow::field("i", arrow::int64())});
  auto rows = [&](std::vector<int64_t> values) {
    arrow::Int64Builder builder;
    (void)builder.AppendValues(values);
    return arrow::Table::Make(schema, {builder.Finish().ValueOrDie()});
  };
  const std::string alice = "alice", bob = "bob";
  stages.Put("st-1", alice, rows({1, 2}), false);
  EXPECT_THROW(stages.Put("st-1", bob, arrow::Table::MakeEmpty(schema).ValueOrDie(), true), std::runtime_error);
  EXPECT_THROW(stages.Put("st-1", bob, rows({666}), false), std::runtime_error);
  EXPECT_THROW(stages.PutStream("st-1", bob, std::make_shared<arrow::TableBatchReader>(rows({666}))), std::runtime_error);
  // alice's stage is whole, and readable by her only.
  auto table = stages.Get("st-1", alice);
  ASSERT_NE(table, nullptr);
  EXPECT_EQ(table->num_rows(), 2);
  EXPECT_EQ(stages.Get("st-1", bob), nullptr);
  ASSERT_EQ(stages.List().size(), 1u);
  EXPECT_EQ(stages.List()[0].principal, alice);
  // She replaces her own.
  EXPECT_EQ(stages.PutStream("st-1", alice, std::make_shared<arrow::TableBatchReader>(rows({1, 2, 3}))).first, 3);
  EXPECT_EQ(stages.Get("st-1", alice)->num_rows(), 3);
  // Let go by alice, the id is free again for anyone, and names nothing to her.
  stages.Remove("st-1");
  stages.Put("st-1", bob, rows({7}), false);
  EXPECT_EQ(stages.Get("st-1", alice), nullptr);
  EXPECT_EQ(stages.Get("st-1", bob)->num_rows(), 1);
  EXPECT_THROW(stages.Put("st-1", alice, rows({8}), false), std::runtime_error);
}

// The memory the stages may take together (0: no cap of their own) and where the rest
// goes, as a server sets them from its configuration.
static void Configure(hardcharger::ClusterStages& stages, int64_t memory_bytes, const std::string& directory) {
  stages.SetMemoryLimit(memory_bytes);
  if (!directory.empty()) stages.SetSpillDirectory("", directory, [](const std::string&) {});
}

TEST(ClusterStages, SpillsPastTheBudgetAndReadsBack) {
  const auto dir = std::filesystem::temp_directory_path() / ("hc-stages-" + std::to_string(hardcharger::ProcessId()));
  hardcharger::ClusterStages stages;
  Configure(stages, 64, dir.string());  // sixty-four bytes: anything real spills
  auto schema = arrow::schema({arrow::field("k", arrow::int64()), arrow::field("s", arrow::utf8())});
  arrow::Int64Builder keys;
  arrow::StringBuilder texts;
  for (int64_t i = 0; i < 1000; ++i) {
    ASSERT_TRUE(keys.Append(i).ok());
    ASSERT_TRUE(texts.Append("row " + std::to_string(i)).ok());
  }
  auto rows = arrow::Table::Make(schema, {keys.Finish().ValueOrDie(), texts.Finish().ValueOrDie()});
  stages.Put("st-1", "alice", rows, false);
  auto listed = stages.List();
  ASSERT_EQ(listed.size(), 1u);
  EXPECT_TRUE(listed[0].spilled);
  EXPECT_EQ(listed[0].rows, 1000);
  EXPECT_EQ(stages.in_memory_bytes(), 0);
  EXPECT_TRUE(std::filesystem::exists(dir / "st-1.arrow"));
  auto back = stages.Get("st-1", "alice");
  ASSERT_NE(back, nullptr);
  EXPECT_EQ(back->num_rows(), 1000);
  EXPECT_TRUE(back->Equals(*rows));
  EXPECT_EQ(stages.Get("st-1", "bob"), nullptr);
  // Read batch by batch, the same: all of it in the file, none of it kept in memory.
  EXPECT_EQ(stages.PutStream("st-2", "alice", std::make_shared<arrow::TableBatchReader>(rows)).first, 1000);
  EXPECT_TRUE(std::filesystem::exists(dir / "st-2.arrow"));
  EXPECT_EQ(stages.in_memory_bytes(), 0);
  EXPECT_TRUE(stages.Get("st-2", "alice")->Equals(*rows));
  // Let go: the files with them.
  stages.Remove("st-1");
  stages.Remove("st-2");
  EXPECT_FALSE(std::filesystem::exists(dir / "st-1.arrow"));
  EXPECT_FALSE(std::filesystem::exists(dir / "st-2.arrow"));
  EXPECT_TRUE(stages.List().empty());
  // A name that is not a plain name never becomes a path.
  EXPECT_THROW(stages.Put("../escape", "alice", rows, false), std::runtime_error);
  EXPECT_FALSE(std::filesystem::exists(dir.parent_path() / "escape.arrow"));
  // Without a directory, what does not fit is refused, never silently kept.
  hardcharger::ClusterStages tight;
  Configure(tight, 64, "");
  EXPECT_THROW(tight.Put("st-3", "alice", rows, false), std::runtime_error);
  // An empty table always fits (a shape).
  tight.Put("st-4", "alice", arrow::Table::MakeEmpty(schema).ValueOrDie(), true);
  EXPECT_NE(tight.Get("st-4", "alice"), nullptr);
  std::filesystem::remove_all(dir);
}

// Stands in for the engine's buffer pool (cluster_rows.hpp): keeps what it is given and
// counts the blocks alive.
class CountingBuffers : public hardcharger::RowBuffers {
 public:
  class Rows : public hardcharger::StoredRows {
   public:
    Rows(CountingBuffers& owner, std::vector<std::shared_ptr<arrow::RecordBatch>> batches)
        : owner_(owner), batches_(std::move(batches)) {
      owner_.alive += 1;
    }
    ~Rows() override { owner_.alive -= 1; }
    int64_t bytes() const override { return 0; }
    int64_t batches() const override { return static_cast<int64_t>(batches_.size()); }
    bool evicted() const override { return false; }
    std::vector<std::shared_ptr<arrow::RecordBatch>> Load() const override {
      owner_.loads += 1;
      return batches_;
    }

   private:
    CountingBuffers& owner_;
    std::vector<std::shared_ptr<arrow::RecordBatch>> batches_;
  };
  std::shared_ptr<hardcharger::StoredRows> Store(const std::vector<std::shared_ptr<arrow::RecordBatch>>& batches) override {
    if (full) throw std::runtime_error("no room in the engine's memory for staged rows");
    stores += 1;
    stored_batches += static_cast<int64_t>(batches.size());
    return std::make_shared<Rows>(*this, batches);
  }
  std::atomic<int64_t> alive{0}, stores{0}, stored_batches{0}, loads{0};
  std::atomic<bool> full{false};
};

TEST(ClusterStages, RowsWithinTheBudgetLiveInTheBufferPool) {
  const auto dir = std::filesystem::temp_directory_path() / ("hc-stages-pool-" + std::to_string(hardcharger::ProcessId()));
  CountingBuffers pool;
  hardcharger::ClusterStages stages;
  Configure(stages, 0, dir.string());  // no cap of the stages' own: the pool's limit is the limit
  stages.SetBuffers(&pool);
  auto schema = arrow::schema({arrow::field("i", arrow::int64())});
  // A stage, as a table (of several chunks) and read batch by batch.
  std::vector<std::shared_ptr<arrow::RecordBatch>> chunks;
  for (int64_t chunk = 0; chunk < 4; ++chunk) {
    arrow::Int64Builder builder;
    for (int64_t i = chunk * 250; i < (chunk + 1) * 250; ++i) (void)builder.Append(i);
    chunks.push_back(arrow::RecordBatch::Make(schema, 250, {builder.Finish().ValueOrDie()}));
  }
  auto rows = arrow::Table::FromRecordBatches(schema, chunks).ValueOrDie();
  stages.Put("st-1", "alice", rows, false);
  EXPECT_EQ(pool.alive, 1);
  EXPECT_EQ(pool.stored_batches, 4);  // every chunk, not the first alone
  ASSERT_NE(stages.Get("st-1", "alice"), nullptr);
  EXPECT_TRUE(stages.Get("st-1", "alice")->Equals(*rows));
  EXPECT_EQ(stages.List()[0].rows, 1000);
  EXPECT_FALSE(stages.List()[0].spilled);
  auto streamed = stages.PutStream("st-1", "alice", std::make_shared<arrow::TableBatchReader>(rows));
  EXPECT_EQ(streamed.first, 1000);
  EXPECT_EQ(pool.alive, 4);  // a block a batch as they are read; the one before was let go
  EXPECT_TRUE(stages.Get("st-1", "alice")->Equals(*rows));
  // Read block by block, by its own principal only, and to the end even when the stage is
  // let go meanwhile (the reader holds the blocks).
  EXPECT_EQ(stages.Read("st-1", "bob"), nullptr);
  EXPECT_EQ(stages.Read("st-none", "alice"), nullptr);
  std::optional<int64_t> cardinality;
  auto block_reader = stages.Read("st-1", "alice", &cardinality);
  ASSERT_NE(block_reader, nullptr);
  EXPECT_EQ(cardinality, 1000);
  std::shared_ptr<arrow::RecordBatch> first_chunk;
  ASSERT_TRUE(block_reader->ReadNext(&first_chunk).ok());
  ASSERT_NE(first_chunk, nullptr);
  stages.Remove("st-1");
  int64_t read_rows = first_chunk->num_rows();
  first_chunk.reset();
  for (;;) {
    std::shared_ptr<arrow::RecordBatch> chunk;
    ASSERT_TRUE(block_reader->ReadNext(&chunk).ok());
    if (!chunk) break;
    read_rows += chunk->num_rows();
  }
  EXPECT_EQ(read_rows, 1000);
  EXPECT_EQ(pool.alive, 0);  // each block was given back as the reader left it
  block_reader.reset();
  stages.PutStream("st-1", "alice", std::make_shared<arrow::TableBatchReader>(rows));
  EXPECT_EQ(pool.alive, 4);
  // A shape stays what it is.
  stages.Put("st-2", "alice", arrow::Table::MakeEmpty(schema).ValueOrDie(), true);
  EXPECT_EQ(pool.alive, 4);
  EXPECT_EQ(stages.Get("st-2", "alice")->num_rows(), 0);

  // Past a cap of the stages' own, a stage read batch by batch goes from the pool to its
  // spill file, the blocks it had with it, and reads the same.
  stages.Remove("st-1");
  EXPECT_EQ(pool.alive, 0);
  EXPECT_EQ(stages.in_memory_bytes(), 0);
  stages.SetMemoryLimit(2 * hardcharger::ClusterStages::Bytes(chunks[0]) + 1);  // two of the four chunks fit
  const int64_t stores = pool.stores;
  EXPECT_EQ(stages.PutStream("st-3", "alice", std::make_shared<arrow::TableBatchReader>(rows)).first, 1000);
  EXPECT_EQ(pool.stores, stores + 2);
  EXPECT_EQ(pool.alive, 0);
  EXPECT_EQ(stages.in_memory_bytes(), 0);
  EXPECT_TRUE(std::filesystem::exists(dir / "st-3.arrow"));
  EXPECT_TRUE(stages.Get("st-3", "alice")->Equals(*rows));
  EXPECT_EQ(stages.Read("st-3", "alice"), nullptr);  // not in blocks: Get() reads it
  stages.SetMemoryLimit(0);

  // A pool with no room: the stage that would store a block fails, with the pool's words,
  // and nothing of it stays.
  pool.full = true;
  try {
    stages.Put("st-4", "alice", rows, false);
    ADD_FAILURE() << "a full pool took a block";
  } catch (const std::runtime_error& e) {
    EXPECT_NE(std::string(e.what()).find("no room in the engine's memory"), std::string::npos) << e.what();
  }
  try {
    stages.PutStream("st-4", "alice", std::make_shared<arrow::TableBatchReader>(rows));
    ADD_FAILURE() << "a full pool took a block";
  } catch (const std::runtime_error& e) {
    EXPECT_NE(std::string(e.what()).find("no room in the engine's memory"), std::string::npos) << e.what();
  }
  EXPECT_EQ(stages.Get("st-4", "alice"), nullptr);
  EXPECT_EQ(stages.in_memory_bytes(), 0);
  pool.full = false;

  // Nothing outlives the pool.
  stages.SetBuffers(nullptr);
  EXPECT_EQ(pool.alive, 0);
  EXPECT_TRUE(stages.List().empty());
  std::filesystem::remove_all(dir);
}

TEST(ClusterMemory, AClusterNodeSetsTheStreamsPartAsideAndTheEngineGetsTheRest) {
  constexpr int64_t kMiB = int64_t{1} << 20, kGiB = int64_t{1} << 30;
  auto none = hardcharger::DivideNodeMemory(0, 0);
  EXPECT_EQ(none.limit, 0);
  EXPECT_EQ(none.engine, 0);
  auto small = hardcharger::DivideNodeMemory(1 * kGiB, 0);
  EXPECT_EQ(small.streams, 64 * kMiB);
  EXPECT_EQ(small.engine + small.streams, small.limit);
  EXPECT_EQ(small.stages, 0);  // no cap of their own: they live in the engine's pool
  auto tiny = hardcharger::DivideNodeMemory(256 * kMiB, 0);
  EXPECT_EQ(tiny.streams, 32 * kMiB);  // never more than an eighth
  auto large = hardcharger::DivideNodeMemory(100 * kGiB, 8 * kGiB);
  EXPECT_EQ(large.streams, 4 * kGiB);
  EXPECT_EQ(large.engine, 96 * kGiB);
  EXPECT_EQ(large.stages, 8 * kGiB);

  hardcharger::StreamMemory streams;
  EXPECT_TRUE(streams.TryReserve(int64_t{1} << 40));  // no budget: everything is granted
  streams.Release(int64_t{1} << 40);
  streams.SetBudget(100);
  EXPECT_TRUE(streams.TryReserve(60));
  EXPECT_FALSE(streams.TryReserve(41));
  EXPECT_EQ(streams.refused(), 1);
  EXPECT_TRUE(streams.TryReserve(40));
  streams.Release(100);
  EXPECT_EQ(streams.reserved(), 0);
}

TEST(ClusterStages, SpillDirectorySwitchPreservesRowsAndCleansOnlyOwnedChildren) {
  const auto parent = hardcharger::MakePrivateTempDirectory("hc-spill-test-");
  const auto other = parent + "/other";
  const auto fallback = parent + "/default";
  std::filesystem::create_directories(other);
  std::string first;
  std::vector<std::string> protected_paths;
  auto protect = [&](const std::string& path) { protected_paths.push_back(path); };
  {
    hardcharger::ClusterStages stages, neighbor;
    stages.SetMemoryLimit(1);
    stages.SetSpillDirectory(parent, fallback, protect);
    neighbor.SetSpillDirectory(parent, fallback, protect);
    first = stages.directory();
    EXPECT_NE(first, neighbor.directory());
    EXPECT_EQ(std::filesystem::path(first).parent_path().string(), parent);
    arrow::Int64Builder builder;
    ASSERT_TRUE(builder.AppendValues({1, 2, 3}).ok());
    auto rows = arrow::Table::Make(arrow::schema({arrow::field("k", arrow::int64())}), {builder.Finish().ValueOrDie()});
    stages.Put("st-test", "alice", rows, false);
    EXPECT_TRUE(std::filesystem::exists(first + "/st-test.arrow"));
    EXPECT_THROW(stages.SetSpillDirectory(other, fallback, protect), std::runtime_error);
    EXPECT_EQ(stages.directory(), first);
    EXPECT_TRUE(stages.Get("st-test", "alice")->Equals(*rows));
    EXPECT_NO_THROW(stages.SetSpillDirectory(parent, fallback, protect));
    stages.Remove("st-test");
    EXPECT_THROW(stages.SetSpillDirectory(other, fallback, [](const auto&) { throw std::runtime_error("protection failed"); }), std::runtime_error);
    EXPECT_TRUE(std::filesystem::is_empty(other));
    EXPECT_EQ(stages.directory(), first);
    stages.SetSpillDirectory(other, fallback, protect);
    stages.Put("st-test", "alice", rows, false);
    EXPECT_TRUE(std::filesystem::exists(stages.directory() + "/st-test.arrow"));
    stages.Remove("st-test");
    stages.SetSpillDirectory("", fallback, protect);
    EXPECT_EQ(stages.directory(), fallback);
    EXPECT_EQ(stages.spill_root(), "");
  }
  EXPECT_FALSE(std::filesystem::exists(first));
  EXPECT_TRUE(std::filesystem::is_empty(other));
  EXPECT_TRUE(std::filesystem::is_directory(fallback));
  std::filesystem::remove_all(parent);
}

TEST(ClusterPartBudget, MembershipCountsWorkerPinsThroughReleaseAndExpiry) {
  using Budget = hardcharger::ClusterPartBudget;
  Budget budget(8);
  const Budget::Key key{"a", "plan"};
  const auto now = Budget::Clock::now();
  EXPECT_EQ(budget.capacity(), 8);
  ASSERT_EQ(budget.Update(key, "acquire", 4, now, 7, true), 200);
  auto reducer = budget.Pin(key, now, true);
  EXPECT_EQ(budget.active(), 0);
  auto worker = budget.Pin(key, now);
  auto result = budget.Pin(key, now);
  ASSERT_EQ(budget.active(), 2);
  worker.reset();
  EXPECT_EQ(budget.active(), 1);
  EXPECT_FALSE(budget.Pin(key, now + Budget::lease));
  EXPECT_EQ(budget.active(), 1);
  result.reset();
  EXPECT_EQ(budget.active(), 0);
}

TEST(ClusterPartBudget, GrantsWholeRequestsInArrivalOrderAndPinsRetiringWorkers) {
  using Budget = hardcharger::ClusterPartBudget;
  Budget budget(4);
  const Budget::Key running{"a", "1"}, first{"b", "2"}, second{"a", "3"};
  EXPECT_EQ(budget.Update(running, "acquire", 3), 200);
  EXPECT_EQ(budget.Update(running, "acquire", 3), 200);
  auto part = budget.Pin(running);
  ASSERT_TRUE(part);
  EXPECT_EQ(budget.Update(first, "acquire", 4), 202);
  EXPECT_EQ(budget.Update(second, "acquire", 1), 202);
  EXPECT_FALSE(budget.Pin(first));
  EXPECT_EQ(budget.Update(running, "release", 0), 200);
  EXPECT_FALSE(budget.Pin(running));
  EXPECT_EQ(budget.Update(first, "acquire", 4), 202);
  part.reset();
  EXPECT_EQ(budget.Update(first, "acquire", 4), 200);
  EXPECT_EQ(budget.Update(second, "acquire", 1), 202);
  EXPECT_EQ(budget.Update(first, "release", 0), 200);
  EXPECT_EQ(budget.Update(second, "acquire", 1), 200);
}

TEST(ClusterPartBudget, CancellationFencesOneAttemptAndInterruptsItsWorkersOutsideTheBudgetLock) {
  using Budget = hardcharger::ClusterPartBudget;
  Budget budget(3);
  const Budget::Key owner{"coordinator-a", "attempt"}, unrelated{"coordinator-b", "attempt"};
  const Budget::Key next{"coordinator-a", "retry"};
  const auto now = Budget::Clock::now();
  ASSERT_EQ(budget.Update(owner, "acquire", 2, now), 200);
  ASSERT_EQ(budget.Update(unrelated, "acquire", 1, now), 200);
  std::stop_token first, second, other;
  auto one = budget.Pin(owner, now, false, &first);
  auto two = budget.Pin(owner, now, false, &second);
  auto three = budget.Pin(unrelated, now, false, &other);
  ASSERT_TRUE(one && two && three);
  int signals = 0;
  std::stop_callback interrupt(first, [&] {
    ++signals;
    EXPECT_FALSE(budget.Pin(owner, now));
    one.reset();
  });
  ASSERT_EQ(budget.Update(next, "acquire", 2, now), 202);
  EXPECT_EQ(budget.Update(owner, "cancel", 0, now), 200);
  EXPECT_EQ(budget.Update(owner, "cancel", 0, now), 200);
  EXPECT_EQ(signals, 1);
  EXPECT_TRUE(second.stop_requested());
  EXPECT_FALSE(other.stop_requested());
  EXPECT_EQ(budget.active(), 2);
  EXPECT_EQ(budget.Update(owner, "renew", 0, now), 409);
  EXPECT_EQ(budget.Update(next, "acquire", 2, now), 202);
  two.reset();
  EXPECT_EQ(budget.Update(next, "acquire", 2, now), 200);
  EXPECT_EQ(budget.Update(unrelated, "release", 0, now), 200);
  EXPECT_FALSE(other.stop_requested());
}

TEST(ClusterPartBudget, ExpiredAndAbandonedGrantsFenceNewWorkAndReclaimOnlyIdleSlots) {
  using Budget = hardcharger::ClusterPartBudget;
  Budget budget(2);
  const auto start = Budget::Clock::now(), late = start + Budget::lease * 2;
  const Budget::Key owner{"a", "1"}, other{"b", "1"}, waiting{"a", "2"};
  EXPECT_EQ(budget.Update(owner, "acquire", 2, start), 200);
  auto part = budget.Pin(owner, start);
  auto another = budget.Pin(owner, start);
  ASSERT_TRUE(part && another);
  EXPECT_FALSE(budget.Pin(owner, start));
  EXPECT_FALSE(budget.Pin(other, start));
  EXPECT_EQ(budget.Update(waiting, "acquire", 1, start), 202);
  EXPECT_EQ(budget.Update(other, "release", 0, start), 200);
  EXPECT_EQ(budget.Update(owner, "renew", 0, start + Budget::lease / 2), 200);
  EXPECT_EQ(budget.Update(owner, "renew", 0, late), 409);
  EXPECT_FALSE(budget.Pin(owner, late));
  EXPECT_EQ(budget.Update(other, "acquire", 1, late), 202);
  another.reset();
  EXPECT_EQ(budget.Update(other, "acquire", 1, late), 200);
  EXPECT_EQ(budget.Update(waiting, "acquire", 2, late), 202);
  EXPECT_EQ(budget.Update(other, "release", 0, late), 200);
  EXPECT_EQ(budget.Update(waiting, "acquire", 2, late), 202);
  part.reset();
  EXPECT_EQ(budget.Update(waiting, "acquire", 2, late), 200);
}

TEST(ClusterPartBudget, MemoryAdmissionQueuesWithSpareThreadsAndPreservesRunningGrants) {
  using Budget = hardcharger::ClusterPartBudget;
  constexpr int64_t mib = int64_t{1} << 20;
  EXPECT_EQ(Budget::MemoryCapacity(1920 * mib, 2), 7);
  EXPECT_EQ(Budget::MemoryCapacity(64 * mib, 2), 0);
  EXPECT_EQ(Budget::MemoryCapacity(0, 2), std::numeric_limits<int64_t>::max());
  EXPECT_EQ(Budget::MemoryCapacity(16 * 1024 * mib, 1), 64);
  EXPECT_EQ(Budget::MemoryCapacity(16 * 1024 * mib, 2), 32);
  Budget budget(64);
  const Budget::Key own{"a", "one"}, wide{"b", "two"}, narrow{"c", "three"};
  const auto start = Budget::Clock::now();
  // Three workers and their coordinator hold four units. A 12-part plan
  // queues despite 61 available worker slots. A smaller follower stays FIFO.
  ASSERT_EQ(budget.Update(own, "acquire", 3, start, 7, true), 200);
  auto reducer = budget.Pin(own, start, true);
  auto worker = budget.Pin(own, start);
  ASSERT_TRUE(reducer && worker);
  EXPECT_EQ(budget.Update(wide, "acquire", 12, start, 7), 202);
  EXPECT_EQ(budget.Update(narrow, "acquire", 1, start, 7), 202);
  // A live reduction of memory capacity never revokes the owner's worker slots.
  EXPECT_EQ(budget.Update(own, "acquire", 3, start, 0, true), 200);
  EXPECT_TRUE(budget.Pin(own, start));
  EXPECT_EQ(budget.Update(own, "release", 0, start), 200);
  worker.reset();
  EXPECT_EQ(budget.Update(wide, "acquire", 12, start, 0), 202);
  reducer.reset();
  // A physically feasible plan proceeds alone even under the lower memory limit.
  ASSERT_EQ(budget.Update(wide, "acquire", 12, start, 0), 200);
  auto result = budget.Pin(wide, start);
  ASSERT_TRUE(result);
  const auto late = start + Budget::lease * 2;
  EXPECT_FALSE(budget.Pin(wide, late));
  EXPECT_EQ(budget.Update(narrow, "acquire", 1, late, 7), 202);
  result.reset();
  EXPECT_EQ(budget.Update(narrow, "acquire", 1, late, 7), 200);
}

// ---- Stage parts a plan holds at once on a node (the planner's cap, kMaxStagePartsPerNode) ----

TEST(ClusterPartBudget, OnlyTheHeadMayGiveUpOptionalRecoverySlots) {
  using Budget = hardcharger::ClusterPartBudget;
  Budget budget(64);
  const Budget::Key first{"a", "one"}, next{"a", "two"}, follower{"b", "three"};
  const auto now = Budget::Clock::now();
  hardcharger::GatherRecovery recovery;
  recovery.required_slots = 1;
  ASSERT_EQ(budget.Update(first, "acquire", 3, now, 7, true, &recovery), 200);
  ASSERT_TRUE(recovery.reserved);
  // Four units remain in use. A full request needs four, a reduced one two.
  EXPECT_EQ(budget.Update(next, "acquire", 3, now, 5, true, &recovery), 202);
  EXPECT_EQ(budget.Update(follower, "acquire", 1, now, 7), 202);
  EXPECT_FALSE(budget.Pin(next, now));
  ASSERT_EQ(budget.Update(next, "acquire", 3, now, 7, true, &recovery), 200);
  EXPECT_FALSE(recovery.reserved);
  EXPECT_EQ(budget.Update(next, "acquire", 3, now, 7, true, &recovery), 200);
  EXPECT_FALSE(recovery.reserved);
  auto worker = budget.Pin(next, now);
  auto reducer = budget.Pin(next, now, true);
  ASSERT_TRUE(worker && reducer);
  EXPECT_FALSE(budget.Pin(next, now));
  EXPECT_EQ(budget.Update(follower, "acquire", 1, now, 7), 200);
  EXPECT_EQ(budget.Update(next, "release", 0, now), 200);
  const Budget::Key last{"b", "last"};
  EXPECT_EQ(budget.Update(last, "acquire", 2, now, 7), 202);
  worker.reset();
  EXPECT_EQ(budget.Update(last, "acquire", 2, now, 7), 202);
  reducer.reset();
  EXPECT_EQ(budget.Update(last, "acquire", 2, now, 7), 200);
}

TEST(ClusterPartBudget, ConcurrentWideGathersKeepOneSpareEachWithoutDiscountingRequiredWork) {
  using Budget = hardcharger::ClusterPartBudget;
  const auto now = Budget::Clock::now();
  const auto memory = Budget::MemoryCapacity(int64_t{76} << 30, 16);
  ASSERT_EQ(memory, 19);
  Budget budget(64);
  // One local scan plus 31 possible lost shares. A streaming gather must
  // keep a real slot for its first replacement, in addition to the reducer.
  hardcharger::GatherRecovery a, b;
  a.required_slots = b.required_slots = 2;
  a.spare_if_reduced = b.spare_if_reduced = true;
  const Budget::Key first{"a", "first"}, second{"a", "second"}, join{"a", "join"}, follow{"a", "follow"};
  for (auto* request : {&a, &b}) {
    const auto& id = request == &a ? first : second;
    ASSERT_EQ(budget.Update(id, "acquire", 32, now, memory, true, request), 200);
    ASSERT_FALSE(request->reserved);
    auto scan = budget.Pin(id, now);
    auto spare = budget.Pin(id, now);
    EXPECT_TRUE(scan && spare);
    EXPECT_FALSE(budget.Pin(id, now));
  }
  // The coordinator may already hold the smaller grant when later peers
  // stop responding to admission requests. Only the first loss is covered.
  EXPECT_TRUE(a.CanReplacePeer());
  a.unavailable.push_back("lost");
  EXPECT_FALSE(a.CanReplacePeer());
  // Six units are committed. An actual 14-part join must still wait and
  // nothing behind it may take a shortcut through a reduced grant.
  hardcharger::AdmissionBlock blocked;
  EXPECT_EQ(budget.Update(join, "acquire", 14, now, memory, false, nullptr, &blocked), 202);
  EXPECT_EQ(blocked.resource, "memory");
  EXPECT_EQ(budget.Update(follow, "acquire", 32, now, memory, true, &b, &blocked), 202);
  EXPECT_EQ(blocked.resource, "fifo");
  auto active = budget.Pin(first, now);
  ASSERT_TRUE(active);
  EXPECT_EQ(budget.Update(first, "cancel", 0, now), 200);
  EXPECT_FALSE(budget.Pin(first, now));
  EXPECT_EQ(budget.Update(join, "acquire", 14, now, memory), 202);
  active.reset();
  EXPECT_EQ(budget.Update(join, "acquire", 14, now, memory), 200);
  EXPECT_EQ(budget.Update(follow, "acquire", 32, now, memory, true, &b), 202);
  EXPECT_EQ(budget.Update(join, "release", 0, now), 200);
  EXPECT_EQ(budget.Update(follow, "acquire", 32, now, memory, true, &b), 200);
}

TEST(ClusterPartBudget, KeepsRequiredRecoveryAndBoundsOversizedRequests) {
  using Budget = hardcharger::ClusterPartBudget;
  Budget budget(64);
  const Budget::Key first{"a", "one"}, next{"a", "two"};
  const auto now = Budget::Clock::now();
  hardcharger::GatherRecovery recovery;
  recovery.required_slots = 1;
  ASSERT_EQ(budget.Update(first, "acquire", 32, now, 8, true, &recovery), 200);
  EXPECT_FALSE(recovery.reserved);
  EXPECT_FALSE(recovery.CanReplacePeer());
  hardcharger::GatherRecovery required;
  EXPECT_EQ(budget.Update(next, "acquire", 32, now, 8, true, &required), 202);
  required.required_slots = 1;
  required.unavailable.push_back("c");
  EXPECT_EQ(budget.Update(next, "acquire", 32, now, 8, true, &required), 202);
  EXPECT_TRUE(required.reserved);
  EXPECT_EQ(budget.Update(first, "release", 0, now), 200);
  EXPECT_EQ(budget.Update(next, "acquire", 32, now, 8, true, &required), 200);
  EXPECT_TRUE(required.reserved);
}

TEST(StageParts, CountsFeedsGathersAndTheAskingNodesStagePerNode) {
  hardcharger::DistributedPlan plan;
  plan.nodes = {"a", "b", "c"};
  hardcharger::DistributedStage feed;
  feed.feed = true;
  feed.nodes = {"a", "b"};
  plan.stages.push_back(feed);
  plan.stages.push_back(feed);
  hardcharger::DistributedStage here;  // a feed on the asking node alone
  here.feed = true;
  here.on_nodes = false;
  plan.stages.push_back(here);
  hardcharger::DistributedStage pulled;  // run by the asking node, one at a time
  pulled.distributed = true;
  plan.stages.push_back(pulled);
  plan.stages.push_back(pulled);
  plan.gathered_exchange_readers = {{1, "r1"}, {2, "r2"}};
  plan.fragment_sql = "SELECT 1";
  std::string node;
  // a: two feeds + its own feed as the asking node + two gathered readers + the result's fragment + one pulled stage.
  EXPECT_EQ(hardcharger::StagePartsOnBusiestNode(plan, "a", &node), 7);
  EXPECT_EQ(node, "a");
  // Asked from c: a and b hold 2 + 4, c holds 1 (its own feed as the asking node) + 4.
  EXPECT_EQ(hardcharger::StagePartsOnBusiestNode(plan, "c", &node), 6);
}

TEST(StageParts, ReplacementSlotsCountOnlyWhileTheCoordinatorHoldsThem) {
  hardcharger::DistributedPlan plan;
  plan.nodes = {"a", "b"};
  plan.part_slots = {{"a", 10}, {"b", 4}};
  plan.replacement_slots = {{"a", 60}};
  std::string node;
  EXPECT_EQ(hardcharger::StagePartsOnBusiestNode(plan, "a", &node), 70);
  EXPECT_EQ(node, "a");
  plan.local_replacements = false;  // fits the limit only without them (RefuseTooManyParts)
  EXPECT_EQ(hardcharger::StagePartsOnBusiestNode(plan, "a", &node), 10);
  EXPECT_EQ(hardcharger::StagePartsPerNode(plan, "a").at("b"), 4);
}

TEST(StageParts, AnEmptyPlanHoldsNone) {
  EXPECT_EQ(hardcharger::StagePartsOnBusiestNode(hardcharger::DistributedPlan{}, "a"), 0);
}
