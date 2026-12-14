// Developer tool, not built by default and not a test: every TPC-H or TPC-DS query through the
// plan-based planner's placement (src/plan), its stages run on one DuckDB instance as a cluster
// would run them (unit/plan_test_cluster.hpp), against the statement itself on that instance.
// It covers where the plan is cut and what each piece computes under every rule set; real
// nodes, transport, memory limits and files are server/tests/test_cluster_suites.py's.
//
//   ninja -C server/build hardcharger-plan-harness
//   hardcharger-plan-harness tpch|tpcds <dir holding <suite>.duckdb> <tasks> [query number]
//
// <suite>.duckdb is a DuckDB file with the suite's tables (CALL dbgen(sf = 0.1) / dsdgen(sf = 1)).
// The tpch and tpcds extensions must be installed for this DuckDB version: they supply the
// queries.
#include <chrono>
#include <cstdio>
#include <duckdb.hpp>
#include <duckdb/main/client_context.hpp>
#include <map>
#include <set>

#include "plan/extract.hpp"
#include "plan/placement.hpp"
#include "plan_test_cluster.hpp"

namespace dd = duckdb;
using namespace hardcharger::plan;           // NOLINT
using namespace hardcharger::plan::testing;  // NOLINT

int main(int argc, char** argv) {
  if (argc < 4) {
    fprintf(stderr, "usage: %s tpch|tpcds <dir holding <suite>.duckdb> <tasks> [query number]\n", argv[0]);
    return 2;
  }
  const std::string suite = argv[1], dir = argv[2];
  const int tasks = std::stoi(argv[3]);
  const int only = argc > 4 ? std::stoi(argv[4]) : 0;
  dd::DuckDB database(nullptr);
  dd::Connection connection(database);
  auto must = [&](const std::string& sql) {
    auto r = connection.Query(sql);
    if (r->HasError()) {
      printf("FATAL %s\n  %s\n", r->GetError().c_str(), sql.c_str());
      exit(2);
    }
    return r;
  };
  must("ATTACH '" + dir + "/" + suite + ".duckdb' AS " + suite + " (READ_ONLY)");
  must("USE " + suite);
  must("LOAD " + suite);
  auto top = [&](const std::string& table, const std::string& column) {
    return must("SELECT max(" + column + ") + 1 FROM " + table)->Collection().GetValue(0, 0).GetValue<int64_t>();
  };
  std::map<std::string, TestTable> ranged, hashed;
  auto add = [&](const std::string& table, const std::string& column, int family, const std::string& of_table, const std::string& of_column) {
    ranged[table] = TestTable{true, "", column, top(of_table, of_column), family};
    hashed[table] = TestTable{true, column};
  };
  if (suite == "tpch") {
    add("lineitem", "l_orderkey", 1, "orders", "o_orderkey");
    add("orders", "o_orderkey", 1, "orders", "o_orderkey");
    add("partsupp", "ps_partkey", 2, "part", "p_partkey");
    add("part", "p_partkey", 2, "part", "p_partkey");
    add("customer", "c_custkey", 3, "customer", "c_custkey");
    for (auto* t : {"supplier", "nation", "region"}) ranged[t] = hashed[t] = TestTable{true};
  } else {
    for (auto& [t, c] : std::map<std::string, std::string>{{"store_sales", "ss_item_sk"}, {"store_returns", "sr_item_sk"},
                                                            {"catalog_sales", "cs_item_sk"}, {"catalog_returns", "cr_item_sk"},
                                                            {"web_sales", "ws_item_sk"}, {"web_returns", "wr_item_sk"},
                                                            {"inventory", "inv_item_sk"}, {"item", "i_item_sk"}}) {
      add(t, c, 1, "item", "i_item_sk");
    }
    add("customer", "c_customer_sk", 2, "customer", "c_customer_sk");
    auto tables = must("SELECT table_name FROM duckdb_tables() WHERE database_name = 'tpcds'");
    for (dd::idx_t i = 0; i < tables->RowCount(); ++i) {
      const auto name = tables->Collection().GetValue(0, i).ToString();
      if (!ranged.count(name)) ranged[name] = hashed[name] = TestTable{true};
    }
  }
  std::vector<std::pair<int, std::string>> queries;
  auto listed = must("SELECT query_nr, query FROM " + suite + "_queries() ORDER BY query_nr");
  for (dd::idx_t i = 0; i < listed->RowCount(); ++i) {
    queries.emplace_back(listed->Collection().GetValue(0, i).GetValue<int32_t>(), listed->Collection().GetValue(1, i).ToString());
  }
  const std::vector<std::pair<std::string, std::set<std::string>>> rule_sets = {
      {"all rules", {"single-scan"}},
      {"no broadcast", {"single-scan", "broadcast"}},
      {"no replicated", {"single-scan", "replicated"}},
      {"no replicated/broadcast", {"single-scan", "replicated", "broadcast"}},
      {"no partial", {"single-scan", "partial"}},
      {"no hash", {"single-scan", "hash"}},
      {"free choice", {}},
      // What cluster_placement.cc can run until the push exchange is in.
      {"gather only", {"hash", "broadcast"}},
  };
  int plans = 0, total_wrong = 0, total_not_placed = 0;
  double plan_ms_total = 0, plan_ms_max = 0;
  for (const auto* layout : {&ranged, &hashed}) {
    for (const auto& [label, off] : rule_sets) {
      int ok = 0, wrong = 0, not_placed = 0, on_workers = 0, stages = 0, exchanges = 0;
      std::string failures;
      for (const auto& [number, sql] : queries) {
        if (only && number != only) continue;
        StagePlan plan;
        const std::string prefix = "x" + std::to_string(++plans) + "_";
        std::string error;
        const auto started = std::chrono::steady_clock::now();
        try {
          InTransaction(*connection.context, [&] {
            auto optimized = Optimize(*connection.context, sql);
            PlacementOptions options;
            options.tasks = tasks;
            options.off = off;
            options.across = label == "gather only";
            options.scan = [&](dd::LogicalGet& get, int count) { return TestScan(*layout, get, count); };
            options.input_sql = [&](const InputRef& input, const std::vector<Stage>&) { return TestInputSql(prefix, input); };
            plan = Place(*connection.context, optimized, options);
          });
        } catch (const std::exception& e) {
          error = e.what();
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        plan_ms_total += ms;
        plan_ms_max = std::max(plan_ms_max, ms);
        if (!error.empty()) {
          ++not_placed;
          failures += "  q" + std::to_string(number) + " NOT PLACED: " + error.substr(0, 300) + "\n";
          continue;
        }
        bool workers = false;
        for (const auto& stage : plan.stages) {
          workers = workers || stage.on_workers;
          if (stage.output == Output::kHash || stage.output == Output::kBroadcast) ++exchanges;
        }
        on_workers += workers;
        stages += static_cast<int>(plan.stages.size());
        auto difference = Difference(Query(connection, sql), RunStages(connection, plan, prefix), false);
        if (difference.empty()) {
          ++ok;
        } else {
          ++wrong;
          failures += "  q" + std::to_string(number) + " WRONG: " + difference.substr(0, only ? 6000 : 400) + "\n" + (only ? plan.Explain() : Outputs(plan)) + "\n";
        }
        if (only) printf("q%d %s: %s\n%s", number, label.c_str(), Outputs(plan).c_str(), plan.Explain().c_str());
      }
      total_wrong += wrong;
      total_not_placed += not_placed;
      printf("%s %s, %d tasks, %s: ok %d, wrong %d, not placed %d; with stages on the tasks %d; stages %d, hash/broadcast exchanges %d\n%s",
             suite.c_str(), layout == &ranged ? "ranges" : "hashed", tasks, label.c_str(), ok, wrong, not_placed, on_workers, stages, exchanges,
             failures.c_str());
      fflush(stdout);
    }
  }
  printf("planning: %d plans, mean %.1f ms, max %.1f ms\n", plans, plan_ms_total / plans, plan_ms_max);
  return total_wrong || total_not_placed ? 1 : 0;
}
