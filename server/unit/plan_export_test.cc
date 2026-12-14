// The plan-based planner's lowest layer (src/plan/extract.hpp, export.hpp): DuckDB's
// optimized plan of a statement, and SQL written back from pieces of it. Every test compares
// with the statement itself run on the same instance.
#include <gtest/gtest.h>

#include <duckdb.hpp>
#include <duckdb/catalog/catalog_entry/table_catalog_entry.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/planner/operator/logical_aggregate.hpp>
#include <duckdb/planner/operator/logical_get.hpp>
#include <duckdb/planner/operator/logical_limit.hpp>
#include <duckdb/planner/operator/logical_top_n.hpp>
#include <functional>
#include <string>
#include <vector>

#include "plan/export.hpp"
#include "plan/extract.hpp"
#include "plan_test_support.hpp"

namespace dd = duckdb;
using namespace hardcharger::plan;           // NOLINT
using namespace hardcharger::plan::testing;  // NOLINT

namespace {

class PlanExport : public ::testing::Test {
 protected:
  void SetUp() override { MakeStarSchema(connection_); }

  dd::DuckDB database_{nullptr};
  dd::Connection connection_{database_};
};

struct Case {
  const char* sql;
  bool ordered;
};

TEST_F(PlanExport, TheWholeOptimizedPlanAnswersLikeTheStatement) {
  const std::vector<Case> cases = {
      {"SELECT g, count(*), sum(v), avg(f), min(s), max(t) FROM fact GROUP BY g", false},
      {"SELECT name, sum(v) AS total FROM fact JOIN dim USING (d) WHERE region < 3 GROUP BY name ORDER BY total DESC, name LIMIT 7", true},
      {"SELECT k, v FROM fact WHERE s IS NULL ORDER BY v DESC, k LIMIT 10 OFFSET 5", true},
      {"SELECT segment, count(DISTINCT d), median(v) FROM fact JOIN customer USING (c) GROUP BY segment", false},
      {"SELECT d.name, (SELECT max(f2.v) FROM fact f2 WHERE f2.d = d.d) FROM dim d", false},
      {"SELECT * FROM dim d WHERE NOT EXISTS (SELECT 1 FROM fact f WHERE f.d = d.d AND f.g = 8 AND f.k < 100)", false},
      {"SELECT g, k, row_number() OVER (PARTITION BY g ORDER BY v DESC, k) AS rn FROM fact QUALIFY rn <= 3", false},
      {"WITH totals AS MATERIALIZED (SELECT d, sum(v) AS total FROM fact GROUP BY d) "
       "SELECT a.d, a.total + b.total FROM totals a JOIN totals b ON a.d = b.d + 1", false},
      {"SELECT g FROM fact WHERE k < 50 EXCEPT SELECT region FROM dim", false},
      {"SELECT region, g, GROUPING(region, g), sum(v) FROM fact JOIN dim USING (d) GROUP BY ROLLUP (region, g)", false},
      {"SELECT c.cname, d.name, f.v FROM customer c LEFT JOIN fact f ON f.c = c.c AND f.k < 300 LEFT JOIN dim d ON d.d = f.d", false},
      {"SELECT DISTINCT s, g FROM fact", false},
  };
  for (const auto& test : cases) {
    std::string exported;
    InTransaction(*connection_.context, [&] {
      auto plan = Optimize(*connection_.context, test.sql);
      exported = ToSql(Export(*connection_.context, *plan.root, {}, &plan.names));
    });
    auto expected = Query(connection_, test.sql);
    ASSERT_FALSE(expected.rows.empty()) << test.sql;  // a comparison of nothing proves nothing
    EXPECT_EQ(Difference(std::move(expected), Query(connection_, exported), test.ordered), "") << test.sql << "\n=> " << exported;
  }
}

TEST_F(PlanExport, OnlyOneSelectWithoutParametersIsPlanned) {
  auto refusal = [&](const std::string& sql) -> std::string {
    std::string why = "planned";
    InTransaction(*connection_.context, [&] {
      try {
        Optimize(*connection_.context, sql);
      } catch (const NotPlaced& e) {
        why = e.what();
      }
    });
    return why;
  };
  EXPECT_EQ(refusal("SELECT 1; SELECT 2"), "not a single statement");
  EXPECT_EQ(refusal("INSERT INTO dim VALUES (99, 'x', 1)"), "not a SELECT");
  EXPECT_EQ(refusal("SELECT * FROM dim WHERE d = $1"), "the statement has parameters");
  EXPECT_EQ(refusal("SELECT count(*) FROM dim"), "planned");
}

// A scan cut into shares, the aggregate's partial half on each share, its final half over the
// shares' states: the plan pieces a worker stage and the final stage are made of.
TEST_F(PlanExport, AVolatileFunctionAnywhereInThePlanIsNamed) {
  ASSERT_FALSE(connection_.Query("CREATE SEQUENCE ids")->HasError());
  ASSERT_FALSE(connection_.Query("CREATE MACRO next_id() AS nextval('ids')")->HasError());
  auto volatile_in = [&](const std::string& sql) {
    std::string found = "not planned";
    InTransaction(*connection_.context, [&] {
      auto plan = Optimize(*connection_.context, sql);
      found = VolatileFunction(*plan.root);
    });
    return found;
  };
  EXPECT_EQ(volatile_in("SELECT nextval('ids') AS id, k FROM fact"), "nextval");
  EXPECT_EQ(volatile_in("SELECT next_id() AS id, k FROM fact"), "nextval");  // a macro's body, as bound
  EXPECT_EQ(volatile_in("SELECT count(*) FROM fact WHERE random() < 0.5"), "random");
  EXPECT_EQ(volatile_in("SELECT g, max(k) FROM fact GROUP BY g HAVING max(v) > random()"), "random");
  EXPECT_EQ(volatile_in("SELECT uuid() AS u, k FROM fact"), "uuid");
  EXPECT_EQ(volatile_in("SELECT d.name FROM dim d WHERE d.d IN (SELECT f.d FROM fact f WHERE f.v > random())"), "random");
  EXPECT_EQ(volatile_in("SELECT setseed(0.5)"), "setseed");
  // Within one statement these answer the same everywhere (folded once, when it is planned).
  EXPECT_EQ(volatile_in("SELECT count(*) FROM fact WHERE now() > TIMESTAMPTZ '2000-01-01' AND current_date > DATE '2000-01-01'"), "");
  EXPECT_EQ(volatile_in("SELECT g, sum(v) FROM fact GROUP BY g"), "");
  // A scalar subquery's check for more than one row calls error(), which answers alike everywhere.
  EXPECT_EQ(volatile_in("SELECT name, (SELECT v FROM fact f WHERE f.d = dim.d AND f.k = 7) FROM dim"), "");
  EXPECT_EQ(volatile_in("SELECT name, (SELECT v FROM fact f WHERE f.d = dim.d AND f.v > random()) FROM dim"), "random");
}

TEST_F(PlanExport, PartialAggregatesOverScanSharesFinishToTheOneNodeAnswer) {
  const std::vector<Case> cases = {
      {"SELECT g, count(*), count(s), sum(v), avg(f), min(s), max(t), sum(v) FILTER (WHERE k % 2 = 0) FROM fact GROUP BY g", false},
      {"SELECT count(*), sum(v), avg(v), min(t) FROM fact WHERE g <> 3", false},
      {"SELECT name, region, sum(v) AS total, count(*) FROM fact JOIN dim USING (d) GROUP BY name, region ORDER BY total DESC, name LIMIT 9", true},
      {"SELECT segment, s, avg(v), stddev_samp(f), arg_max(k, v) FROM fact JOIN customer USING (c) JOIN dim USING (d) "
       "WHERE region <> 2 GROUP BY segment, s HAVING count(*) > 10", false},
      // No rows on any share: still one row. (WHERE k < 0 or k % 7 = 9 would not do: the
      // optimizer proves those empty from the table's statistics and leaves no scan to cut.)
      {"SELECT count(*), sum(v) FROM fact WHERE s LIKE '%zz%'", false},
  };
  const int shares = 4;
  int exchange = 0;
  for (const auto& test : cases) {
    std::vector<std::string> task_sql;
    std::string final_sql;
    const std::string prefix = "x" + std::to_string(exchange++) + "_";
    InTransaction(*connection_.context, [&] {
      auto& context = *connection_.context;
      auto plan = Optimize(context, test.sql);
      auto* aggregate = FindOperator<dd::LogicalAggregate>(*plan.root, dd::LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
      ASSERT_NE(aggregate, nullptr) << test.sql;
      // The fact scan under the aggregate is the one that is cut.
      std::vector<dd::LogicalGet*> gets;
      std::function<void(dd::LogicalOperator&)> collect = [&](dd::LogicalOperator& op) {
        if (op.type == dd::LogicalOperatorType::LOGICAL_GET) gets.push_back(&op.Cast<dd::LogicalGet>());
        for (auto& child : op.children) collect(*child);
      };
      collect(*aggregate);
      AggregateSplit split;
      for (int share = 0; share < shares; ++share) {
        Replacements replacements;
        for (auto* get : gets) {
          if (!get->GetTable() || get->GetTable()->name.GetIdentifierName() != "fact") continue;
          replacements.push_back(dd::LogicalPlanSQLExportReplacement{
              *get, ScanWhere(context, *get, "hash(" + ScanColumn(*get, "k") + ") % " + std::to_string(shares) + " = " + std::to_string(share))});
        }
        ASSERT_EQ(replacements.size(), 1u) << test.sql;
        split = SplitAggregate(context, *aggregate, Export(context, *aggregate, replacements));
        task_sql.push_back(split.partial_sql);
      }
      std::string gathered;
      for (int share = 0; share < shares; ++share) {
        gathered += (share ? " UNION ALL " : "") + std::string("SELECT * FROM ") + prefix + std::to_string(share);
      }
      Replacements replacements;
      replacements.push_back(dd::LogicalPlanSQLExportReplacement{*aggregate, FinalAggregate(context, split, gathered)});
      final_sql = ToSql(Export(context, *plan.root, replacements, &plan.names));
    });
    ASSERT_EQ(task_sql.size(), static_cast<size_t>(shares));
    for (int share = 0; share < shares; ++share) {
      Must(connection_, "CREATE TEMP TABLE " + prefix + std::to_string(share) + " AS " + task_sql[share]);
    }
    auto expected = Query(connection_, test.sql);
    ASSERT_FALSE(expected.rows.empty()) << test.sql;
    EXPECT_EQ(Difference(std::move(expected), Query(connection_, final_sql), test.ordered), "") << test.sql << "\n=> " << final_sql;
  }
}

TEST_F(PlanExport, APartialTopNKeepsLimitPlusOffsetRowsPerShare) {
  const std::string sql = "SELECT k, v, s FROM fact WHERE g <> 1 ORDER BY v DESC, k LIMIT 10 OFFSET 15";
  const int shares = 3;
  std::vector<std::string> task_sql;
  std::string final_sql;
  InTransaction(*connection_.context, [&] {
    auto& context = *connection_.context;
    auto plan = Optimize(context, sql);
    auto* top = FindOperator<dd::LogicalTopN>(*plan.root, dd::LogicalOperatorType::LOGICAL_TOP_N);
    ASSERT_NE(top, nullptr);
    auto* get = FindOperator<dd::LogicalGet>(*top, dd::LogicalOperatorType::LOGICAL_GET);
    ASSERT_NE(get, nullptr);
    dd::vector<Field> fields;
    for (int share = 0; share < shares; ++share) {
      Replacements replacements;
      replacements.push_back(dd::LogicalPlanSQLExportReplacement{
          *get, ScanWhere(context, *get, ScanColumn(*get, "k") + " % " + std::to_string(shares) + " = " + std::to_string(share))});
      const auto names = StageColumns(top->GetColumnBindings().size());
      auto exported = Export(context, *top, replacements, &names);
      fields = exported.fields;
      task_sql.push_back(PartialLimitSql(std::move(exported), top->limit + top->offset));
    }
    std::string gathered;
    for (int share = 0; share < shares; ++share) gathered += (share ? " UNION ALL " : "") + std::string("SELECT * FROM top_") + std::to_string(share);
    Replacements replacements;
    replacements.push_back(dd::LogicalPlanSQLExportReplacement{*top->children[0], Input(context, fields, gathered)});
    final_sql = ToSql(Export(context, *plan.root, replacements, &plan.names));
  });
  for (int share = 0; share < shares; ++share) {
    Must(connection_, "CREATE TEMP TABLE top_" + std::to_string(share) + " AS " + task_sql[share]);
    // limit + offset rows from each share, no more: the point of the partial half.
    EXPECT_EQ(Query(connection_, "SELECT count(*) FROM top_" + std::to_string(share)).rows, std::vector<std::string>{"25|"});
  }
  auto expected = Query(connection_, sql);
  ASSERT_EQ(expected.rows.size(), 10u);
  EXPECT_EQ(Difference(std::move(expected), Query(connection_, final_sql), true), "") << final_sql;
}

}  // namespace
