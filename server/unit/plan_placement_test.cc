// The plan-based planner's placement (src/plan/placement.hpp): a statement's stages, run as a
// cluster would run them (every task on its own SQL, rows passed on as the stage says), give
// what the statement gives on one node. The cluster here is one DuckDB instance with a temp
// table per task's output; what is tested is where the plan is cut and what each piece
// computes, not the transport.
#include <gtest/gtest.h>

#include <algorithm>
#include <duckdb.hpp>
#include <duckdb/main/client_context.hpp>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <vector>

#include "cluster_ndv.hpp"
#include "cluster_runtime_filter.hpp"
#include "plan/extract.hpp"
#include "plan/placement.hpp"
#include "plan_test_support.hpp"

namespace dd = duckdb;
using namespace hardcharger::plan;           // NOLINT
using namespace hardcharger::plan::testing;  // NOLINT

namespace {

class Placement : public ::testing::Test {
 protected:
  void SetUp() override {
    hardcharger::RegisterRuntimeFilterFunctions(*database_.instance);
    hardcharger::RegisterNdvFunctions(*database_.instance);
    MakeStarSchema(connection_);
    Must(connection_, "CREATE TABLE local_only AS SELECT i AS d, i * 10 AS bonus FROM range(0, 50, 2) r(i)");
  }

  // The statement's stages over `tasks` tasks.
  StagePlan Plan(const std::string& sql, int tasks, const std::map<std::string, TestTable>& tables,
                 const std::set<std::string>& off = {}, bool across = false) {
    StagePlan plan;
    prefix_ = "x" + std::to_string(++plans_) + "_";
    InTransaction(*connection_.context, [&] {
      auto optimized = Optimize(*connection_.context, sql);
      ctes_ = InlineCtes(optimized, tasks, copies_);
      PlacementOptions options;
      options.tasks = tasks;
      options.cost = cost_;
      options.task_memory_bytes = task_memory_;
      options.single_memory_bytes = single_memory_;
      options.off = off;
      options.across = across;
      options.one_node_margin = one_node_margin_;
      options.scan = [&](dd::LogicalGet& get, int count) { return TestScan(tables, get, count); };
      options.cost_to_beat = cost_to_beat_;
      options.written_byte_seconds = written_;
      options.applied_by_row_id = applied_;
      options.input_sql = [&](const InputRef& input, const std::vector<Stage>&) {
        ++inputs_written_;
        return TestInputSql(prefix_, input);
      };
      if (filters_ != Filters::kOff) {
        PlacementOptions::RuntimeFilters runtime;
        runtime.choose = [&](double probe, double passing, double build, bool reread, double move_cost, double build_keys,
                             bool on_workers) -> std::optional<RuntimeFilterPlan> {
          move_costs_.push_back(move_cost);
          build_keys_.push_back(build_keys);
          if (filters_ != Filters::kChosen) return RuntimeFilterPlan{1024, 0.001};  // every filter it can make, small and full
          auto chosen = hardcharger::ChooseRuntimeFilter(probe, passing, build, tasks, 1 << 20, reread, move_cost, build_keys,
                                                         on_workers ? tasks : 1);
          if (!chosen) return std::nullopt;
          return RuntimeFilterPlan{chosen->bytes, chosen->pass};
        };
        runtime.build_sql = [](const std::string& rows, const std::string& hash, const std::vector<std::string>& keys,
                               const RuntimeFilterPlan& plan) { return hardcharger::RuntimeFilterBuildSql(rows, hash, keys, plan.bytes); };
        runtime.probe_sql = [&](int stage, const std::vector<Stage>& written, const std::string& hash) {
          // The tasks' filters, merged where the probe reads them.
          if (written.at(static_cast<size_t>(stage)).sink_filter_bytes > 0) {
            return hardcharger::RuntimeFilterProbeSql(hardcharger::RuntimeFilterMergeSql(TestSinkFilterSql(prefix_, stage, tasks)), hash);
          }
          InputRef input;
          input.stage = stage;
          input.producer_tasks = written.at(static_cast<size_t>(stage)).on_workers ? tasks : 1;
          return hardcharger::RuntimeFilterProbeSql(hardcharger::RuntimeFilterMergeSql(TestInputSql(prefix_, input)), hash);
        };
        runtime.always = filters_ == Filters::kAlways || filters_ == Filters::kSinks;
        runtime.scan_builds = filters_ != Filters::kSinks;
        options.runtime_filters = std::move(runtime);
      }
      if (!sketches_.empty()) {
        options.ndv = TestNdv();
        // Filtered sides read beforehand (ReadFiltered), each answered for this pass's scan.
        std::map<const dd::LogicalOperator*, std::string> scans;
        for (const auto& side : FilteredSides(*optimized.root)) scans[side.scan] = side.get->GetTable()->name.GetIdentifierName();
        options.ndv->filtered = [this, scans](const dd::LogicalOperator& scan, const ColumnOrigin* key) -> std::optional<FilteredStats> {
          auto table = scans.find(&scan);
          if (table == scans.end()) return std::nullopt;
          for (const auto& [name, read] : filtered_) {
            if (name.rfind(table->second + ".", 0) != 0 || (key && name != table->second + "." + key->column)) continue;
            return FilteredStats{read.second, read.first.Distinct().estimate, "read at plan time"};
          }
          return std::nullopt;
        };
        // The share of the other key's values among a filtered side's keys, as the cluster measures it.
        options.ndv->matched = [this, scans](const dd::LogicalOperator& scan, const ColumnOrigin& key,
                                             const ColumnOrigin& other) -> std::optional<double> {
          auto table = scans.find(&scan);
          if (table == scans.end() || !other.get->GetTable()) return std::nullopt;
          auto read = filtered_.find(table->second + "." + key.column);
          auto whole = sketches_.find(other.get->GetTable()->name.GetIdentifierName() + "." + other.column);
          if (read == filtered_.end() || whole == sketches_.end()) return std::nullopt;
          hardcharger::SketchSet set;
          set.files = {&whole->second.first};
          set.total_files = 1;
          return hardcharger::ShareIn(read->second.first, set);
        };
        options.ndv->combined = [this](const dd::LogicalGet& get, const std::vector<std::string>& columns) -> std::optional<double> {
          if (!get.GetTable()) return std::nullopt;
          std::string name = get.GetTable()->name.GetIdentifierName();
          for (const auto& column : columns) name += "." + column;
          auto found = combined_.find(name);
          if (found == combined_.end()) return std::nullopt;
          return found->second;
        };
      }
      if (no_date_ranges_ && options.ndv) {
        options.ndv->date_range = [](const ColumnOrigin&) -> std::optional<std::pair<int32_t, int32_t>> { return std::nullopt; };
      }
      plan = Place(*connection_.context, optimized, options);
    });
    return plan;
  }

  // Sketches of whole native tables' columns, as the cluster would give them (cluster_ndv.hpp),
  // taken before planning: "table.column" -> sketch.
  void Sketch(const std::string& table, const std::string& column, bool whole_number = true) {
    const std::string hashed = whole_number ? "hash(CAST(" + column + " AS BIGINT))" : "hash(" + column + ")";
    auto result = connection_.Query("SELECT hardcharger_ndv_sketch(" + hashed + "), count(*) FROM " + table);
    ASSERT_FALSE(result->HasError()) << result->GetError();
    auto chunk = result->Fetch();
    const std::string blob = dd::StringValue::Get(chunk->GetValue(0, 0));
    auto sketch = hardcharger::ColumnSketch::Parse(blob);
    ASSERT_TRUE(sketch);
    sketches_[table + "." + column] = {std::move(*sketch), static_cast<double>(chunk->GetValue(1, 0).GetValue<int64_t>())};
  }

  // Reads the filtered join sides of `sql` as the cluster does at plan time (FilteredKeySql):
  // "table.column" -> the key's sketch and the side's rows; "table.column.column..." -> the
  // distinct combinations of a group column set read with it.
  void ReadFiltered(const std::string& sql) {
    std::vector<std::pair<std::string, std::string>> reads;
    std::vector<std::pair<std::string, std::string>> group_reads;
    InTransaction(*connection_.context, [&] {
      auto optimized = Optimize(*connection_.context, sql);
      for (const auto& side : FilteredSides(*optimized.root)) {
        const std::string table = side.get->GetTable()->name.GetIdentifierName();
        const std::string key_sql = FilteredKeySql(*connection_.context, side, "");
        reads.emplace_back(table + "." + side.key.column, key_sql);
        for (size_t g = 0; g < side.group_names.size(); ++g) {
          std::string name = table;
          for (const auto& column : side.group_names[g]) name += "." + column;
          group_reads.emplace_back(name, "SELECT hardcharger_ndv_sketch(g" + std::to_string(g) + ") FROM (" + key_sql + ")");
        }
      }
    });
    ASSERT_FALSE(reads.empty()) << sql;
    for (const auto& [name, group_sql] : group_reads) {
      auto result = connection_.Query(group_sql);
      ASSERT_FALSE(result->HasError()) << result->GetError() << "\n" << group_sql;
      auto sketch = hardcharger::ColumnSketch::Parse(dd::StringValue::Get(result->Fetch()->GetValue(0, 0)));
      ASSERT_TRUE(sketch);
      combined_[name] = sketch->Distinct().estimate;
    }
    for (const auto& [name, key_sql] : reads) {
      auto result = connection_.Query("SELECT hardcharger_ndv_sketch(hash(CAST(k AS BIGINT))), count(*) FROM (" + key_sql + ")");
      ASSERT_FALSE(result->HasError()) << result->GetError() << "\n" << key_sql;
      auto chunk = result->Fetch();
      auto sketch = hardcharger::ColumnSketch::Parse(dd::StringValue::Get(chunk->GetValue(0, 0)));
      ASSERT_TRUE(sketch);
      filtered_[name] = {std::move(*sketch), static_cast<double>(chunk->GetValue(1, 0).GetValue<int64_t>())};
    }
  }

  NdvSource TestNdv() {
    auto find = [this](const ColumnOrigin& origin) -> const std::pair<hardcharger::ColumnSketch, double>* {
      if (!origin.get->GetTable()) return nullptr;
      auto found = sketches_.find(origin.get->GetTable()->name.GetIdentifierName() + "." + origin.column);
      return found == sketches_.end() ? nullptr : &found->second;
    };
    NdvSource source;
    source.ndv = [this, find](const ColumnOrigin& origin) -> std::optional<ColumnStats> {
      const auto* found = find(origin);
      if (!found && distinct_.count(origin.get->GetTable() ? origin.get->GetTable()->name.GetIdentifierName() + "." + origin.column : "")) {
        return ColumnStats{distinct_[origin.get->GetTable()->name.GetIdentifierName() + "." + origin.column], 40000, 0, "forced"};
      }
      if (!found) return std::nullopt;
      const auto estimate = found->first.Distinct();
      if (auto forced = distinct_.find(origin.get->GetTable()->name.GetIdentifierName() + "." + origin.column); forced != distinct_.end()) {
        return ColumnStats{forced->second, found->second, 0, "forced"};
      }
      return ColumnStats{estimate.estimate, found->second, estimate.error, estimate.method};
    };
    source.overlap = [find](const ColumnOrigin& a, const ColumnOrigin& b) -> std::optional<double> {
      const auto *x = find(a), *y = find(b);
      if (!x || !y) return std::nullopt;
      return hardcharger::ColumnSketch::Intersection(x->first, y->first).estimate;
    };
    return source;
  }

  StagePlan RepriceSemiJoin(PlacementOptions options);

  // "" when the plan's stages give the statement's own rows.
  std::string Wrong(const std::string& sql, const StagePlan& plan, bool ordered = false) {
    auto expected = Query(connection_, sql);
    if (expected.error.empty() && expected.rows.empty()) return "the statement gives no rows: the comparison would prove nothing";
    auto difference = Difference(std::move(expected), RunStages(connection_, plan, prefix_), ordered);
    return difference.empty() ? "" : difference + "\n" + plan.Explain();
  }

  // The rows stage `id` of `plan` gives (moves), all its tasks and partitions together, as the
  // stand-in cluster runs the stages up to it.
  int64_t MovedRows(const StagePlan& plan, int id) {
    StagePlan upto;
    upto.tasks = plan.tasks;
    for (int i = 0; i <= id; ++i) upto.stages.push_back(plan.stages[i]);
    const auto& stage = plan.stages[id];
    std::string all;
    const int partitions = stage.output == Output::kHash ? plan.tasks : 1;
    for (int partition = 0; partition < partitions; ++partition) {
      InputRef input{id, stage.output, stage.on_workers ? plan.tasks : 1, partition};
      all += (partition ? " UNION ALL " : "") + TestInputSql(prefix_, input);
    }
    Stage count;
    count.id = id + 1;
    count.output = Output::kResult;
    count.task_sql.push_back("SELECT count(*) FROM (" + all + ")");
    upto.stages.push_back(count);
    auto rows = RunStages(connection_, upto, prefix_);
    if (!rows.error.empty() || rows.rows.size() != 1) {
      ADD_FAILURE() << rows.error;
      return -1;
    }
    return std::stoll(rows.rows[0]);
  }

  // The model's rates as if each table here (40,000 rows of fact) were `times` larger, on tasks
  // of two threads.
  static CostModel Scaled(double times) {
    CostModel model = CostModel{}.Scaled(times);
    model.threads = 2;
    return model;
  }
  static CostModel Unfixed() { return Scaled(1000); }
  CostModel cost_ = Unfixed();
  // What a node may hold: the least of the tasks' nodes, and the asking node's (0: not known).
  double task_memory_ = 0;
  double single_memory_ = 0;
  dd::DuckDB database_{nullptr};
  dd::Connection connection_{database_};
  std::string prefix_;
  int plans_ = 0;
  // Runtime filters: none, as their cost decides (ChooseRuntimeFilter), or wherever one can be made
  // (kSinks: only those an exchange's sink builds of the keys it sends).
  enum class Filters { kOff, kChosen, kAlways, kSinks };
  Filters filters_ = Filters::kOff;
  std::vector<double> move_costs_;  // what each filter choice was told moving a row costs
  std::vector<double> build_keys_;  // and the distinct keys of its build side
  std::map<std::string, std::pair<hardcharger::ColumnSketch, double>> sketches_;
  std::map<std::string, double> distinct_;  // "table.column" -> a distinct count to report instead
  std::map<std::string, std::pair<hardcharger::ColumnSketch, double>> filtered_;  // ReadFiltered
  std::map<std::string, double> combined_;  // ReadFiltered: "table.column.column..." -> combinations
  // Materialized CTEs: planned with a copy of the CTE's plan for each reader (InlineCtes), or as
  // they are; and the CTEs the last Plan could copy, or did.
  bool copies_ = false;
  std::vector<CopiedCte> ctes_;
  // PlacementOptions::cost_to_beat, and how many stage inputs the placement wrote.
  double cost_to_beat_ = std::numeric_limits<double>::infinity();
  double one_node_margin_ = 0;  // PlacementOptions::one_node_margin
  bool no_date_ranges_ = false;  // scans without min/max statistics (a DuckLake catalog attached at a snapshot)
  int inputs_written_ = 0;
  // PlacementOptions::written_byte_seconds: the statement as a write's source (0: a query).
  double written_ = 0;
  // PlacementOptions::applied_by_row_id: the rows a DELETE's or UPDATE's change by row id reads again.
  double applied_ = 0;
};

// The rows a stage plan's stages give, in order, as the stand-in cluster runs them: the probe
// counts rows of a stage only through its result.
int Probing(const StagePlan& plan) {
  int probing = 0;
  for (const auto& stage : plan.stages) probing += stage.filters.empty() ? 0 : 1;
  return probing;
}

// The stages whose exchange sink builds a runtime filter.
int SinkFilters(const StagePlan& plan) {
  int sinks = 0;
  for (const auto& stage : plan.stages) sinks += stage.sink_filter_bytes > 0 ? 1 : 0;
  return sinks;
}

// Every table readable by every node; fact and customer shared out by hash of their keys.
const std::map<std::string, TestTable> kHashed = {
    {"fact", {true, "k"}}, {"customer", {true, "c"}}, {"dim", {true}}, {"local_only", {false}}};
// fact and customer shared out by the same ranges of c.
const std::map<std::string, TestTable> kRanged = {
    {"fact", {true, "", "c", 2000, 1}}, {"customer", {true, "", "c", 2000, 1}}, {"dim", {true}}, {"local_only", {false}}};
const std::set<std::string> kSplit = {"single-scan"};

TEST_F(Placement, OneTaskIsTheStatementItself) {
  const std::string sql = "SELECT g, sum(v) FROM fact GROUP BY g";
  auto plan = Plan(sql, 1, kHashed);
  EXPECT_EQ(Outputs(plan), "1:result");
  EXPECT_EQ(Wrong(sql, plan), "");
}

TEST_F(Placement, AScanSharedOutIsGathered) {
  const std::string sql = "SELECT k, v, s FROM fact WHERE g = 4 AND v > 50";
  auto plan = Plan(sql, 4, kHashed, kSplit);
  EXPECT_EQ(Outputs(plan), "gather,1:result");
  EXPECT_EQ(Wrong(sql, plan), "");
}

// A write has each task write its own rows only when they are the statement's final rows.
TEST_F(Placement, TheTasksRowsAreTheResultOnlyWhenTheResultStageJustGathersThem) {
  const std::vector<std::string> final_rows = {
      "SELECT k, v, s FROM fact WHERE g = 4 AND v > 50",
      "SELECT f.k, f.v, name FROM fact f JOIN dim USING (d) WHERE f.g = 2 AND region = 1",
  };
  for (const auto& sql : final_rows) {
    auto plan = Plan(sql, 4, kHashed, kSplit);
    ASSERT_EQ(plan.rows_stage, 0) << sql << "\n" << plan.Explain();
    EXPECT_TRUE(plan.stages[0].on_workers);
    EXPECT_EQ(Wrong(sql, plan), "");
  }
  const std::vector<std::string> finished_here = {
      "SELECT g, count(*), sum(v) FROM fact GROUP BY g",
      "SELECT k, v FROM fact WHERE g = 4 ORDER BY v, k",
      "SELECT k, v FROM fact WHERE g = 4 LIMIT 10",
      "SELECT DISTINCT g FROM fact",
  };
  for (const auto& sql : finished_here) {
    auto plan = Plan(sql, 4, kHashed, kSplit);
    EXPECT_EQ(plan.rows_stage, -1) << sql << "\n" << plan.Explain();
  }
  // One task: no stage on the tasks at all.
  EXPECT_EQ(Plan(final_rows[0], 1, kHashed).rows_stage, -1);
}

// A write's source is placed with its rows written where they end, not gathered: a join that
// gives many more rows than it reads runs on the tasks, each writing its share, where the same
// statement as a query (its result gathered to the asking node) gathers its sides and joins there.
TEST_F(Placement, AWritesSourceJoinsOnTheTasksWhereAQueryWouldGatherItsSides) {
  const std::string sql = "SELECT a.k, b.k AS k2, a.v FROM fact a JOIN fact b ON a.d = b.d WHERE a.g = 1 AND b.g = 2";
  auto query = Plan(sql, 4, kHashed, kSplit);
  EXPECT_EQ(query.rows_stage, -1) << query.Explain();
  EXPECT_EQ(query.written, "");
  written_ = 3e-9 * 1000;  // the rate as the model here is scaled (Unfixed)
  auto write = Plan(sql, 4, kHashed, kSplit);
  ASSERT_GE(write.rows_stage, 0) << write.Explain();
  EXPECT_TRUE(write.stages[static_cast<size_t>(write.rows_stage)].on_workers);
  EXPECT_NE(write.Explain().find("write: about "), std::string::npos) << write.Explain();
  EXPECT_EQ(Wrong(sql, write), "");
  // Too small to be worth the tasks, whatever their writing saves: written on the asking node.
  cost_ = Scaled(1);
  written_ = 3e-9;
  auto small = Plan("SELECT k, v FROM fact WHERE g = 4", 4, kHashed);
  EXPECT_EQ(small.stages.size(), 1u) << small.Explain();
}

TEST_F(Placement, ADeletesRowsAreFoundOnTheTasksOnlyWhenThatPaysForReadingTheTableAgainHere) {
  const std::string sql = "SELECT k AS __hc_rowid FROM fact WHERE g = 4 AND v % 7 = 3";
  auto query = Plan(sql, 4, kHashed);
  ASSERT_GT(query.stages.size(), 1u) << query.Explain();
  // Changed here by row id, which reads every row's id again: finding the rows on the tasks
  // saves less than that, and the statement runs here as it is.
  applied_ = 1e9;
  auto applied = Plan(sql, 4, kHashed);
  EXPECT_EQ(applied.stages.size(), 1u) << applied.Explain();
  EXPECT_NE(applied.Explain().find("write: about "), std::string::npos) << applied.Explain();
  EXPECT_NE(applied.Explain().find("changed here by row id"), std::string::npos) << applied.Explain();
  // A table that is read again cheaply leaves the tasks the cheaper plan.
  applied_ = 1;
  auto cheap = Plan(sql, 4, kHashed);
  EXPECT_GT(cheap.stages.size(), 1u) << cheap.Explain();
  EXPECT_EQ(Wrong(sql, cheap), "");
}

TEST_F(Placement, AnAggregateIsSplitIntoStatesPerTaskAndAFinish) {
  const std::string sql = "SELECT g, count(*), sum(v), avg(f), min(s), max(t) FROM fact WHERE k % 3 <> 0 GROUP BY g";
  auto plan = Plan(sql, 4, kHashed, kSplit);
  EXPECT_EQ(Outputs(plan), "gather,1:result");
  EXPECT_NE(plan.stages[0].task_sql[0].find("EXPORT_STATE"), std::string::npos) << plan.stages[0].task_sql[0];
  EXPECT_EQ(Wrong(sql, plan), "");
}

// Rows travel between nodes as Arrow, which has a time without an offset and no field without
// a name: a column of such a type stays in the stage that makes it, or the statement on one node.
TEST_F(Placement, ValuesThatWouldNotArriveWholeAreNotSentBetweenNodes) {
  Must(connection_, "CREATE TABLE odd AS SELECT i AS k, (i % 5)::INTEGER AS g, "
                    "CASE i % 3 WHEN 0 THEN TIMETZ '10:30:00+03' WHEN 1 THEN TIMETZ '10:30:00-04' END AS t, "
                    "row(i % 5, i % 2) AS r, [row(i % 4, 'x')] AS rs, (i % 7)::BIT AS b FROM range(3000) r(i)");
  const std::map<std::string, TestTable> tables = {{"odd", {true, "k"}}};
  auto refused = [&](const std::string& sql, const std::set<std::string>& off) -> std::string {
    try {
      Plan(sql, 3, tables, off);
    } catch (const NotPlaced& e) {
      return e.what();
    }
    return "placed";
  };
  for (const auto& off : {kSplit, std::set<std::string>{"single-scan", "partial"}, std::set<std::string>{"single-scan", "hash"}}) {
    for (const std::string sql : {"SELECT max(t), min(t) FROM odd", "SELECT t, count(*) FROM odd GROUP BY t", "SELECT k, t FROM odd WHERE k < 10",
                                  "SELECT g, list(t ORDER BY k) FROM odd GROUP BY g"}) {
      EXPECT_NE(refused(sql, off).find("TIMETZ offset"), std::string::npos) << sql << ": " << refused(sql, off);
    }
    for (const std::string sql : {"SELECT r, count(*) FROM odd GROUP BY r", "SELECT k, r FROM odd WHERE k < 10", "SELECT k, rs FROM odd WHERE k < 10",
                                  "SELECT g, max(r) FROM odd GROUP BY g"}) {
      EXPECT_NE(refused(sql, off).find("unnamed STRUCT field"), std::string::npos) << sql << ": " << refused(sql, off);
    }
    for (const std::string sql : {"SELECT b, count(*) FROM odd GROUP BY b", "SELECT k, b FROM odd WHERE k < 10", "SELECT g, max(b) FROM odd GROUP BY g",
                                  "SELECT k, [b] FROM odd WHERE k < 10"}) {
      EXPECT_NE(refused(sql, off).find("BIT value"), std::string::npos) << sql << ": " << refused(sql, off);
    }
  }
  // Finished where it is read, it crosses as what it became.
  for (const std::string sql : {"SELECT k, t::VARCHAR AS t, r::VARCHAR AS r FROM odd WHERE k < 10", "SELECT t::VARCHAR AS t, count(*) FROM odd GROUP BY ALL",
                                "SELECT b::VARCHAR AS b, count(*) FROM odd GROUP BY ALL", "SELECT g, bit_count(b) FROM odd WHERE k < 10",
                                "SELECT g, count(*) FROM odd WHERE t IS NOT NULL AND r[1] = 1 GROUP BY g"}) {
    StagePlan plan;
    ASSERT_NO_THROW(plan = Plan(sql, 3, tables, kSplit)) << sql;
    EXPECT_GE(plan.stages.size(), 2u) << sql;
    EXPECT_EQ(Wrong(sql, plan), "") << sql;
  }
  // Where the asking node can read the table itself, it runs the statement alone and says why.
  auto alone = Plan("SELECT max(t) FROM odd", 3, tables);
  EXPECT_EQ(alone.stages.size(), 1u);
  EXPECT_NE(alone.held_back.find("TIMETZ offset"), std::string::npos) << alone.held_back;
  EXPECT_EQ(Plan("SELECT max(k) FROM odd", 3, tables, kSplit).held_back, "");
}

// A hash of a value says which task has its rows only where equal values hash alike.
TEST_F(Placement, RowsAreHashedOnlyByTypesThatHashByValue) {
  const std::string by = "SELECT m, string_agg(s, ',' ORDER BY k) FROM (SELECT k, s, KEY AS m FROM fact WHERE k < 900) GROUP BY m";
  auto with = [&](const std::string& key) { return dd::StringUtil::Replace(by, "KEY", key); };
  EXPECT_EQ(Outputs(Plan(with("g"), 3, kHashed, kSplit)), "hash,gather,1:result");
  EXPECT_EQ(Outputs(Plan(with("{'a': g, 'b': [g]}"), 3, kHashed, kSplit)), "hash,gather,1:result");
  for (const std::string key : {"map([g], [1])", "{'a': map([g], [1])}", "g::VARIANT"}) {
    auto plan = Plan(with(key), 3, kHashed, kSplit);
    EXPECT_EQ(Outputs(plan), "gather,1:result") << key;
    EXPECT_EQ(Wrong(with(key), plan), "") << key;
  }
}

TEST_F(Placement, ADistinctAggregateIsNotSplitButExchangedByItsGroups) {
  const std::string sql = "SELECT g, string_agg(s, ',' ORDER BY k), sum(v) FROM fact WHERE k < 900 GROUP BY g";
  auto plan = Plan(sql, 3, kHashed, kSplit);
  EXPECT_EQ(Outputs(plan), "hash,gather,1:result");
  EXPECT_EQ(Wrong(sql, plan), "");
  // Without the exchange the rows go to the asking node as they are.
  plan = Plan(sql, 3, kHashed, {"single-scan", "hash"});
  EXPECT_EQ(Outputs(plan), "gather,1:result");
  EXPECT_EQ(plan.stages[0].task_sql[0].find("string_agg("), std::string::npos);
  EXPECT_EQ(Wrong(sql, plan), "");
}

TEST_F(Placement, AlignedDistinctInputsKeepChainedExceptOnTheTasks) {
  // Duplicates and nulls in either column, including an all-null row on both
  // sides. Compare rows as well as counts so errors can't cancel each other.
  const std::string columns = "SELECT DISTINCT repeat(s, 10), nullif(t, DATE '2024-01-01') AS n FROM fact WHERE ";
  const std::string a = columns + "k < 30000";
  const std::string b = columns + "k >= 30000 AND g < 3";
  const std::string c = columns + "k >= 30000 AND g > 6 AND s IS NOT NULL";
  const auto difference = "(" + a + ") EXCEPT (" + b + ") EXCEPT (" + c + ")";
  const auto count = "SELECT count(*) FROM (" + difference + ")";
  for (int tasks : {2, 3, 5}) {
    auto plan = Plan(count, tasks, kHashed, kSplit);
    EXPECT_EQ(Outputs(plan), "hash,hash,hash,gather,1:result");
    EXPECT_EQ(Wrong(count, plan), "");
    auto rows = Plan(difference, tasks, kHashed, kSplit);
    EXPECT_EQ(Outputs(rows), "hash,hash,hash,gather,1:result");
    EXPECT_EQ(Wrong(difference, rows), "");
  }
  for (const std::string rule : {"hash", "colocated", "local", "except"}) {
    auto plan = Plan(count, 3, kHashed, {"single-scan", rule});
    EXPECT_EQ(Outputs(plan).find("hash"), std::string::npos);
    EXPECT_EQ(Wrong(count, plan), "");
  }
}

TEST_F(Placement, ExceptRespectsCollationsAndBagSemantics) {
  const std::string a = "SELECT DISTINCT repeat(s, 10), t FROM fact WHERE k < 20000";
  const std::string b = "SELECT DISTINCT upper(repeat(s, 10)), t FROM fact WHERE k >= 20000 AND s <> 's1'";
  const auto query = "SELECT count(*) FROM ((" + a + ") EXCEPT (" + b + "))";
  auto binary = Plan(query, 3, kHashed, kSplit);
  EXPECT_EQ(Outputs(binary), "hash,hash,gather,1:result");
  EXPECT_EQ(Wrong(query, binary), "");
  const auto all = "SELECT count(*) FROM ((" + a + ") EXCEPT ALL (" + b + "))";
  auto plan = Plan(all, 3, kHashed, kSplit);
  EXPECT_EQ(Outputs(plan).find("hash"), std::string::npos);
  EXPECT_EQ(Wrong(all, plan), "");
  const std::string collated = "SELECT DISTINCT upper(repeat(s, 10)) COLLATE nocase, t FROM fact WHERE s <> 's1'";
  for (const std::string op : {"EXCEPT", "EXCEPT ALL", "INTERSECT", "INTERSECT ALL", "UNION", "UNION ALL"}) {
    EXPECT_THROW(Plan("(" + a + ") " + op + " (" + collated + ")", 3, kHashed, kSplit), NotPlaced);
    EXPECT_THROW(Plan("(" + collated + ") " + op + " (" + a + ")", 3, kHashed, kSplit), NotPlaced);
  }
  Must(connection_, "SET default_collation='nocase'");
  EXPECT_THROW(Plan(query, 3, kHashed, kSplit), NotPlaced);
  const std::string numbers = "SELECT g FROM fact EXCEPT SELECT g FROM fact WHERE g < 4";
  EXPECT_EQ(Wrong(numbers, Plan(numbers, 3, kHashed, kSplit)), "");
}

TEST_F(Placement, ExceptComparesRowsAfterReorderingAndCoercion) {
  // The right DISTINCT may have hashed the same values in a different
  // order, or with another type before the cast to the set operation's type.
  const std::string left = "SELECT DISTINCT repeat(s, 10) AS v, t, g FROM fact WHERE k < 20000";
  const std::string tail = " FROM fact WHERE k >= 20000 AND g < 4";
  for (const auto& right : {"SELECT v,t,g FROM (SELECT DISTINCT t,repeat(s, 10) AS v,g" + tail + ")",
                            "SELECT DISTINCT repeat(s, 10), t, g::BIGINT" + tail,
                            "SELECT DISTINCT repeat(s, 10), t::TIMESTAMP, g::DECIMAL(12,2)" + tail}) {
    const auto sql = "(" + left + ") EXCEPT (" + right + ")";
    auto plan = Plan(sql, 3, kHashed, kSplit);
    EXPECT_EQ(Wrong(sql, plan), "") << right;
  }
}

TEST_F(Placement, ASideEveryNodeCanReadIsReadWholeByEachTask) {
  const std::string sql = "SELECT f.k, f.v, name FROM fact f JOIN dim USING (d) WHERE f.g = 2 AND region = 1";
  auto plan = Plan(sql, 4, kHashed, kSplit);
  EXPECT_EQ(Outputs(plan), "gather,1:result");
  EXPECT_NE(plan.stages[0].task_sql[0].find("JOIN"), std::string::npos) << plan.stages[0].task_sql[0];
  EXPECT_EQ(Wrong(sql, plan), "");
}

TEST_F(Placement, ASideOnlyTheAskingNodeHasIsBroadcast) {
  const std::string sql = "SELECT l.bonus, count(*), sum(f.v) FROM fact f JOIN local_only l ON f.d = l.d GROUP BY l.bonus";
  auto plan = Plan(sql, 4, kHashed, kSplit);
  EXPECT_EQ(Outputs(plan), "1:broadcast,gather,1:result");
  EXPECT_EQ(Wrong(sql, plan), "");
}

TEST_F(Placement, BroadcastKeepsDistinctCountsInExportOrder) {
  const std::string sql =
      "SELECT l.bonus, count(*), sum(f.v) FROM fact f JOIN local_only l ON f.d = l.d GROUP BY l.bonus";
  Sketch("fact", "d");
  Sketch("local_only", "d");
  auto plan = Plan(sql, 4, kHashed, kSplit);
  ASSERT_EQ(Outputs(plan), "1:broadcast,gather,1:result");
  const auto& stage = plan.stages.front();
  ASSERT_EQ(stage.distinct.size(), 2u) << stage.task_sql.front();
  EXPECT_EQ(stage.distinct[0], 25) << stage.task_sql.front();
  EXPECT_EQ(stage.distinct[1], 0) << stage.task_sql.front();
  EXPECT_EQ(Wrong(sql, plan), "");
  auto off = kSplit;
  off.insert("ndv");
  auto without = Plan(sql, 4, kHashed, off);
  ASSERT_EQ(Outputs(without), "1:broadcast,gather,1:result");
  EXPECT_TRUE(without.stages.front().distinct.empty());
}

TEST_F(Placement, SidesCutByTheSameRangesOfTheJoinKeyJoinWhereTheyAre) {
  const std::string sql = "SELECT segment, count(*), sum(v) FROM fact JOIN customer USING (c) GROUP BY segment";
  auto plan = Plan(sql, 4, kRanged, {"single-scan", "broadcast"});
  EXPECT_EQ(Outputs(plan), "gather,1:result");
  EXPECT_EQ(Wrong(sql, plan), "");
  // Grouped by the range key, each task's groups are complete: nothing left to combine.
  const std::string by_key = "SELECT c, cname, count(*), median(v) FROM fact JOIN customer USING (c) GROUP BY c, cname";
  plan = Plan(by_key, 4, kRanged, {"single-scan", "broadcast", "partial"});
  EXPECT_EQ(Outputs(plan), "gather,1:result");
  EXPECT_NE(plan.stages[0].task_sql[0].find("median"), std::string::npos) << plan.stages[0].task_sql[0];
  EXPECT_EQ(Wrong(by_key, plan), "");
}

TEST_F(Placement, SidesWithNoCommonRuleAreExchangedByTheJoinKeys) {
  const std::string sql = "SELECT segment, count(*), sum(v) FROM fact JOIN customer USING (c) GROUP BY segment";
  auto plan = Plan(sql, 4, kHashed, {"single-scan", "broadcast", "replicated"});
  EXPECT_EQ(Outputs(plan), "hash,hash,gather,1:result");
  EXPECT_EQ(Wrong(sql, plan), "");
}

// A caller that insists on the cluster gets the cheapest plan with work on the tasks, not
// every scan shared out whatever it costs.
TEST_F(Placement, InsistingOnTheClusterTakesTheCheapestPlanWithAStageOnTheTasks) {
  // By cost alone this filter runs where it is asked: a stage on the nodes costs more than
  // reading 40,000 rows here (the model's own fixed cost of a stage).
  const std::string filter = "SELECT k, v, s FROM fact WHERE g = 4 AND v > 50";
  cost_ = CostModel{};
  EXPECT_EQ(Outputs(Plan(filter, 4, kHashed)), "1:result");
  cost_ = Unfixed();
  auto plan = Plan(filter, 4, kHashed, {}, true);
  EXPECT_EQ(Outputs(plan), "gather,1:result");
  EXPECT_EQ(Wrong(filter, plan), "");
  // The same below a sort, which takes its input on one node: the plan on the tasks is kept
  // beside the cheapest one on the way up.
  const std::string sorted = filter + " ORDER BY k";
  plan = Plan(sorted, 4, kHashed, {}, true);
  EXPECT_EQ(Outputs(plan), "gather,1:result");
  EXPECT_EQ(Wrong(sorted, plan), "");
  // Two derived tables joined on the asking node (a FULL join of unrelated shares): the big
  // side's aggregate goes to the tasks, the small table is read where it is asked, not
  // shared out and gathered row by row.
  const std::string join = "SELECT a.c, a.n, b.cname FROM (SELECT c, count(*) AS n FROM fact GROUP BY c) a "
                           "FULL OUTER JOIN (SELECT * FROM customer WHERE segment = 1) b ON a.c = b.c";
  plan = Plan(join, 4, kHashed, {"hash", "broadcast"}, true);
  EXPECT_EQ(Outputs(plan), "gather,1:result") << plan.Explain();
  EXPECT_NE(plan.stages[0].task_sql[0].find("EXPORT_STATE"), std::string::npos) << plan.stages[0].task_sql[0];
  EXPECT_EQ(Wrong(join, plan), "");
  // What the stage gives is estimated for its reader: no more than the rows it aggregates.
  EXPECT_GT(plan.stages[0].rows, 0);
  EXPECT_LE(plan.stages[0].rows, 40000);
  EXPECT_NE(plan.Explain().find(" rows\n"), std::string::npos) << plan.Explain();
  // Nothing to share out: the plan is the statement, and insisting changes nothing.
  const std::string local = "SELECT d, bonus FROM local_only WHERE bonus > 100";
  EXPECT_EQ(Outputs(Plan(local, 4, kHashed, {}, true)), "1:result");
}

// A selective join whose big side moves: a filter of the small side's keys is built first,
// and the big side's stage drops the rows that cannot join before they leave its tasks.
TEST_F(Placement, AMovingSideIsTestedAgainstAFilterOfTheOtherSidesKeys) {
  // dim is small and filtered (one region of five); fact moves to the asking node or by hash.
  const std::string sql = "SELECT d.name, count(*), sum(f.v) FROM fact f JOIN dim d ON f.d = d.d WHERE d.region = 2 GROUP BY d.name";
  for (const auto& off : std::vector<std::set<std::string>>{{"single-scan", "broadcast", "replicated", "partial"},
                                                            {"single-scan", "hash", "broadcast", "replicated", "partial"}}) {
    filters_ = Filters::kOff;
    auto plain = Plan(sql, 4, kHashed, off);
    EXPECT_EQ(Probing(plain), 0) << plain.Explain();
    EXPECT_EQ(Wrong(sql, plain), "");
    filters_ = Filters::kAlways;
    auto plan = Plan(sql, 4, kHashed, off);
    ASSERT_EQ(Probing(plan), 1) << plan.Explain();
    EXPECT_EQ(Wrong(sql, plan), "");
    int filter = -1, probe = -1;
    for (const auto& stage : plan.stages) {
      if (stage.filter) filter = stage.id;
      if (!stage.filters.empty()) probe = stage.id;
    }
    ASSERT_GE(filter, 0) << plan.Explain();
    EXPECT_LT(filter, probe) << "the filter is built before the stage that tests it";
    EXPECT_EQ(plan.stages[probe].filters, std::vector<int>{filter});
    EXPECT_NE(plan.stages[filter].task_sql[0].find("hardcharger_runtime_filter_build"), std::string::npos);
    EXPECT_NE(plan.stages[probe].task_sql[0].find("hardcharger_runtime_filter_contains"), std::string::npos);
    EXPECT_NE(plan.Explain().find("tests filters"), std::string::npos) << plan.Explain();
    // The rows the probed stage moves: about one in five of fact's (region 2 of five), where
    // the same stage without the filter moves them all.
    const int64_t moved = MovedRows(plan, probe);
    EXPECT_GT(moved, 40000 / 5 - 1000);
    EXPECT_LT(moved, 40000 / 5 + 1000);
    for (const auto& stage : plain.stages) {
      if (stage.on_workers && stage.output != Output::kResult && stage.what.find("GET") != std::string::npos) {
        EXPECT_EQ(MovedRows(plain, stage.id), 40000) << plain.Explain();
      }
    }
    filters_ = Filters::kOff;
  }
}

// Both sides of a join move through a hash exchange on its keys: the sink of one side's exchange
// builds a filter of the keys it sends, with no second read of that side, and the other side's
// stage, started once the first has sent everything, drops the rows that cannot join before
// they leave its tasks.
TEST_F(Placement, AHashedSideIsTestedAgainstAFilterTheOtherSidesSinkBuilds) {
  // Neither table is shared out by c: both move by it. One customer segment of four is wanted.
  const std::map<std::string, TestTable> tables = {{"fact", {true, "k"}}, {"customer", {true, "cname"}}};
  const std::set<std::string> off = {"single-scan", "broadcast", "replicated", "partial"};
  const std::string sql = "SELECT c.segment, count(*), sum(f.v) FROM fact f JOIN customer c ON f.c = c.c WHERE c.segment = 1 GROUP BY c.segment";
  filters_ = Filters::kOff;
  auto plain = Plan(sql, 4, tables, off);
  EXPECT_EQ(SinkFilters(plain), 0) << plain.Explain();
  filters_ = Filters::kSinks;
  move_costs_.clear();
  auto plan = Plan(sql, 4, tables, off);
  filters_ = Filters::kOff;
  ASSERT_EQ(SinkFilters(plan), 1) << plan.Explain();
  // Each choice is priced by the hash exchange the side takes (each task sends and receives a
  // quarter of the rows, at the exchange's rate), not a gather's (below).
  ASSERT_FALSE(move_costs_.empty());
  const std::vector<double> hashed = move_costs_;
  for (const double cost : hashed) EXPECT_GT(cost, 0);
  ASSERT_EQ(Probing(plan), 1) << plan.Explain();
  EXPECT_EQ(Wrong(sql, plan), "");
  int sink = -1, probe = -1;
  for (const auto& stage : plan.stages) {
    if (stage.sink_filter_bytes > 0) sink = stage.id;
    if (!stage.filters.empty()) probe = stage.id;
    EXPECT_FALSE(stage.filter) << "no stage of its own builds the filter\n" << plan.Explain();
  }
  // The customer side builds it (as it is hashed: its SQL reads no filter), the fact side tests it.
  EXPECT_EQ(plan.stages[sink].output, Output::kHash);
  EXPECT_EQ(plan.stages[probe].output, Output::kHash);
  EXPECT_LT(sink, probe) << "the filter's stage runs first";
  EXPECT_EQ(plan.stages[probe].filters, std::vector<int>{sink});
  EXPECT_EQ(plan.stages[sink].task_sql[0].find("hardcharger_runtime_filter"), std::string::npos) << plan.stages[sink].task_sql[0];
  EXPECT_NE(plan.stages[probe].task_sql[0].find("hardcharger_runtime_filter_contains"), std::string::npos);
  EXPECT_NE(plan.Explain().find("building a runtime filter"), std::string::npos) << plan.Explain();
  // fact's c is (k * 7) % 2000, so a quarter of its rows have a key of segment 1: those move, of 40,000.
  const int64_t moved = MovedRows(plan, probe);
  EXPECT_GT(moved, 10000 - 500);
  EXPECT_LT(moved, 10000 + 500);
  for (const auto& stage : plain.stages) {
    if (stage.output == Output::kHash && stage.what.find("GET") != std::string::npos && stage.rows > 20000) {
      EXPECT_EQ(MovedRows(plain, stage.id), 40000) << plain.Explain();
    }
  }
  // A LEFT join keeps fact's unmatched rows: only customer's side could be tested, and nothing
  // of fact's is ever dropped.
  const std::string left = "SELECT f.k, c.cname FROM fact f LEFT JOIN customer c ON f.c = c.c AND c.segment = 1 WHERE f.k < 4000";
  filters_ = Filters::kSinks;
  auto kept = Plan(left, 4, tables, off);
  filters_ = Filters::kOff;
  for (const auto& stage : kept.stages) {
    if (!stage.filters.empty()) EXPECT_EQ(stage.task_sql[0].find("fact"), std::string::npos) << kept.Explain();
  }
  EXPECT_EQ(Wrong(left, kept), "");
  // Hashing switched off, the sides are gathered and a filter is priced by the gather.
  filters_ = Filters::kAlways;
  move_costs_.clear();
  auto off_hash = off;
  off_hash.insert("hash");
  auto gathered = Plan(sql, 4, tables, off_hash);
  filters_ = Filters::kOff;
  ASSERT_FALSE(move_costs_.empty()) << gathered.Explain();
  // Into one node over a link half as fast, each row's work there whole: at least four times a
  // hashed row's cost over four tasks.
  const double most_hashed = *std::max_element(hashed.begin(), hashed.end());
  for (const double cost : move_costs_) EXPECT_GT(cost, 4 * most_hashed);
}

// The build side read as it is from an exchange an earlier join made on the same key, through
// that join and a projection: every key it holds is one that exchange's sink sent, so the sink
// builds the filter the moving side tests (TPC-H Q21's lineitem against the late lines of the
// suppliers joined to orders, all by the order key).
TEST_F(Placement, AFilterOfTheKeysAnEarlierExchangeSentIsBuiltByItsSink) {
  Must(connection_, "CREATE TABLE seg AS SELECT i AS s, i % 4 AS segment FROM range(2000) r(i)");
  const std::map<std::string, TestTable> tables = {{"fact", {true, "k"}}, {"customer", {true, "cname"}}, {"seg", {true, "segment"}}};
  const std::set<std::string> off = {"single-scan", "broadcast", "replicated", "partial"};
  const std::string sql =
      "SELECT count(*), sum(f.v) FROM fact f WHERE f.c IN (SELECT c.c FROM customer c JOIN seg ON c.c = seg.s WHERE seg.segment = 1)";
  filters_ = Filters::kSinks;
  auto plan = Plan(sql, 4, tables, off);
  filters_ = Filters::kOff;
  EXPECT_EQ(Wrong(sql, plan), "");
  // fact's stage tests a filter built by the sink of a side of the earlier join (customer's or
  // seg's), not of a stage that sends the join's rows: the join is done where fact's rows are read.
  int probe = -1;
  for (const auto& stage : plan.stages) {
    if (stage.task_sql[0].find("fact") != std::string::npos) probe = stage.id;
  }
  ASSERT_GE(probe, 0) << plan.Explain();
  ASSERT_EQ(plan.stages[probe].filters.size(), 1u) << plan.Explain();
  const auto& sink = plan.stages[plan.stages[probe].filters[0]];
  EXPECT_GT(sink.sink_filter_bytes, 0) << plan.Explain();
  EXPECT_FALSE(sink.filter) << plan.Explain();
  EXPECT_EQ(sink.what.find("JOIN"), std::string::npos) << plan.Explain();
  // A quarter of fact's keys are in segment 1: those move, of 40,000.
  const int64_t moved = MovedRows(plan, probe);
  EXPECT_GT(moved, 10000 - 500);
  EXPECT_LT(moved, 10000 + 500);
}

// The cost decides: a filter is planned where it drops most moving rows, not where every row
// matches (a key to the table it is the key of).
TEST_F(Placement, AFilterIsPlannedOnlyWhereItPays) {
  connection_.Query("CREATE TABLE big AS SELECT i AS k, i % 2000 AS c, i % 7 AS x FROM range(400000) r(i)");
  const std::map<std::string, TestTable> tables = {{"big", {true, "k"}}, {"customer", {true, "c"}}};
  const std::set<std::string> off = {"single-scan", "broadcast", "replicated", "partial"};
  filters_ = Filters::kChosen;
  const std::string selective = "SELECT count(*), sum(x) FROM big JOIN customer USING (c) WHERE customer.cname = 'cust17'";
  auto plan = Plan(selective, 4, tables, off);
  EXPECT_EQ(Probing(plan), 1) << plan.Explain();
  EXPECT_EQ(Wrong(selective, plan), "");
  const std::string every = "SELECT count(*), sum(x) FROM big JOIN customer USING (c)";
  plan = Plan(every, 4, tables, off);
  EXPECT_EQ(Probing(plan), 0) << plan.Explain();
  EXPECT_EQ(Wrong(every, plan), "");
  filters_ = Filters::kOff;
}

// Join types: only a side whose unmatched rows the join drops is filtered; outer, anti and
// mark joins keep theirs; a NULL key never matches, an IS NOT DISTINCT FROM key gives no filter.
TEST_F(Placement, OnlyASideWhoseUnmatchedRowsTheJoinDropsIsFiltered) {
  Must(connection_, "CREATE TABLE nk AS SELECT CASE WHEN i % 10 = 0 THEN NULL ELSE i END AS c, i AS n FROM range(3000) r(i)");
  const std::map<std::string, TestTable> tables = {{"fact", {true, "k"}}, {"customer", {true, "c"}}, {"nk", {true, "n"}}};
  const std::set<std::string> off = {"single-scan", "broadcast", "replicated", "partial"};
  filters_ = Filters::kAlways;
  struct Case {
    const char* sql;
    int probing;  // stages tested against a filter
  };
  const std::vector<Case> cases = {
      {"SELECT f.k, c.cname FROM fact f LEFT JOIN customer c ON f.c = c.c AND c.segment = 1 WHERE f.k < 4000", 1},  // customer only
      {"SELECT c.c, f.k FROM customer c FULL OUTER JOIN (SELECT * FROM fact WHERE k < 300) f ON f.c = c.c", 0},
      {"SELECT c, cname FROM customer WHERE NOT EXISTS (SELECT 1 FROM fact WHERE fact.c = customer.c AND fact.g = 8 AND fact.k < 3000)", 0},
      {"SELECT c, cname, c IN (SELECT c FROM fact WHERE v > 99.5) AS hot FROM customer", 0},
      {"SELECT n.n, c.cname FROM nk n JOIN customer c ON n.c = c.c WHERE c.segment = 3", 1},
      {"SELECT n.n, c.cname FROM nk n JOIN customer c ON n.c IS NOT DISTINCT FROM c.c WHERE c.segment = 3", 0},
      {"SELECT count(*) FROM nk n JOIN nk m ON n.c = m.c AND n.n < m.n WHERE m.n < 100", 1},
  };
  for (const auto& test : cases) {
    auto plan = Plan(test.sql, 3, tables, off);
    EXPECT_LE(Probing(plan), test.probing == 0 ? 0 : 2) << test.sql << "\n" << plan.Explain();
    if (test.probing > 0) EXPECT_GE(Probing(plan), 1) << test.sql << "\n" << plan.Explain();
    EXPECT_EQ(Wrong(test.sql, plan), "") << test.sql;
  }
  filters_ = Filters::kOff;
}

struct Sweep {
  const char* sql;
  bool ordered = false;
};

// Every statement, under every set of rules, on several task counts, against one node.
TEST_F(Placement, EveryRuleSetGivesTheOneNodeAnswer) {
  const std::vector<Sweep> statements = {
      {"SELECT count(*) FROM fact"},  // a scan that gives no column
      {"SELECT count(*), sum(v), avg(f) FROM fact"},
      {"SELECT s, g, count(*), sum(v) FILTER (WHERE d < 25), arg_min(k, v) FROM fact GROUP BY s, g"},
      {"SELECT c.segment, d.region, count(*), sum(f.v) FROM fact f JOIN customer c ON f.c = c.c JOIN dim d ON f.d = d.d "
       "WHERE d.region <> 1 GROUP BY c.segment, d.region"},
      {"SELECT c.c, c.cname, f.k, f.v FROM customer c LEFT JOIN fact f ON f.c = c.c AND f.k < 500 WHERE c.c < 300"},
      {"SELECT f.k, c.cname FROM fact f LEFT JOIN customer c ON f.c = c.c AND c.segment = 2 WHERE f.k < 400"},
      {"SELECT f.k, c.c, c.cname FROM (SELECT * FROM fact WHERE k < 1500) f FULL OUTER JOIN (SELECT * FROM customer WHERE c > 1000) c ON f.c = c.c"},
      {"SELECT c, cname FROM customer WHERE c IN (SELECT c FROM fact WHERE v > 99)"},
      {"SELECT c, cname FROM customer WHERE NOT EXISTS (SELECT 1 FROM fact WHERE fact.c = customer.c AND fact.g = 8 AND fact.k < 3000)"},
      {"SELECT c, cname, c IN (SELECT c FROM fact WHERE v > 99.5) AS hot FROM customer"},
      {"SELECT d.d, d.name, (SELECT max(f.v) FROM fact f WHERE f.d = d.d AND f.g = d.region) FROM dim d"},
      {"SELECT c.c, (SELECT count(*) FROM fact f WHERE f.c = c.c) AS n FROM customer c WHERE c.segment = 1"},
      {"SELECT k, g, v, row_number() OVER (PARTITION BY c ORDER BY v DESC, k) AS rn, sum(v) OVER (PARTITION BY c) FROM fact WHERE k < 5000"},
      {"SELECT g, k, rank() OVER (PARTITION BY g ORDER BY v DESC) AS r FROM fact QUALIFY r <= 2"},
      {"SELECT k, v, s FROM fact ORDER BY v DESC, k LIMIT 20 OFFSET 7", true},
      // Under ranges of c the first rows are all in one task: it must keep limit + offset of them.
      {"SELECT c, k FROM fact ORDER BY c, k LIMIT 20 OFFSET 30", true},
      // No order: any five rows will do, so count them.
      {"SELECT count(*) FROM (SELECT c, k FROM fact WHERE c < 3 LIMIT 5 OFFSET 12)"},
      {"SELECT name, sum(v) AS total FROM fact JOIN dim USING (d) GROUP BY name ORDER BY total DESC, name LIMIT 5", true},
      {"SELECT DISTINCT s, g FROM fact"},
      {"SELECT DISTINCT c FROM fact WHERE v < 3"},
      {"SELECT k, 'f' AS src FROM fact WHERE k < 40 UNION ALL SELECT c, 'c' FROM customer WHERE c < 40"},
      {"SELECT c FROM fact WHERE k < 3000 UNION SELECT c FROM customer WHERE segment = 0"},
      {"SELECT c FROM customer EXCEPT SELECT c FROM fact WHERE k < 900"},
      {"WITH per AS MATERIALIZED (SELECT c, sum(v) AS total FROM fact GROUP BY c) "
       "SELECT a.c, a.total, b.total FROM per a JOIN per b ON a.c = b.c + 1 WHERE a.total > 60"},
      {"WITH per AS (SELECT c, sum(v) AS total, count(*) AS n FROM fact GROUP BY c) "
       "SELECT segment, avg(total), max(n) FROM per JOIN customer USING (c) GROUP BY segment"},
      {"SELECT region, g, GROUPING(region, g), sum(v) FROM fact JOIN dim USING (d) GROUP BY ROLLUP (region, g)"},
      {"SELECT a.k, b.k FROM fact a JOIN fact b ON a.k = b.k + 1 AND a.d = b.d + 1 WHERE a.g = 0"},
      {"SELECT f.g, l.bonus, count(*) FROM fact f JOIN local_only l ON f.d = l.d GROUP BY f.g, l.bonus"},
      {"SELECT c.segment, count(*) FROM customer c, dim d WHERE c.c % 50 = d.d AND d.region = 2 GROUP BY c.segment"},
      {"SELECT k, v FROM fact WHERE v > (SELECT avg(v) FROM fact) AND k < 300"},
      {"SELECT segment, string_agg(cname, ',' ORDER BY c) FROM customer WHERE c < 30 GROUP BY segment"},
      {"SELECT t, count(*) FROM fact WHERE s IS NULL GROUP BY t HAVING count(*) > 5"},
      {"SELECT k FROM fact LIMIT 0 OFFSET 0"},
  };
  const std::vector<std::set<std::string>> rule_sets = {
      {},
      {"single-scan"},
      {"single-scan", "broadcast"},
      {"single-scan", "hash"},
      {"single-scan", "partial"},
      {"single-scan", "local"},
      {"single-scan", "colocated", "broadcast"},
      {"single-scan", "broadcast", "partial"},
      {"single-scan", "replicated"},
      {"single-scan", "replicated", "broadcast"},
      {"single-scan", "replicated", "broadcast", "partial"},
      {"single-scan", "replicated", "hash"},
  };
  // Runtime filters wherever one can be made, under the rule sets that move join sides most.
  const std::set<std::set<std::string>> filtered = {{"single-scan", "broadcast"},
                                                    {"single-scan", "replicated", "broadcast"},
                                                    {"single-scan", "replicated", "broadcast", "partial"},
                                                    {"single-scan", "replicated", "hash"}};
  int distributed = 0, plans = 0, probing = 0, sinking = 0;
  for (const auto& tables : {kHashed, kRanged}) {
    for (int tasks : {2, 3, 5}) {
      for (const auto& off : rule_sets) {
       for (const auto filters : {Filters::kOff, Filters::kAlways, Filters::kSinks}) {
        if (filters != Filters::kOff && !filtered.count(off)) continue;
        filters_ = filters;
        for (const auto& statement : statements) {
          const std::string sql = statement.sql;
          const bool empty_on_purpose = sql.find("LIMIT 0") != std::string::npos;
          StagePlan plan;
          try {
            plan = Plan(sql, tasks, tables, off);
          } catch (const std::exception& e) {
            ADD_FAILURE() << "no plan: " << e.what() << "\n  " << sql;
            continue;
          }
          ++plans;
          probing += Probing(plan) > 0 ? 1 : 0;
          sinking += SinkFilters(plan) > 0 ? 1 : 0;
          for (const auto& stage : plan.stages) {
            if (stage.on_workers) {
              ++distributed;
              break;
            }
          }
          auto wrong = empty_on_purpose ? Difference(Query(connection_, sql), RunStages(connection_, plan, prefix_), false)
                                        : Wrong(sql, plan, statement.ordered);
          EXPECT_EQ(wrong, "") << sql << "\n  tasks " << tasks << (tables.at("fact").hash.empty() ? ", ranges" : ", hashed") << ", plan "
                               << plans << (filters_ == Filters::kAlways ? ", runtime filters" : filters_ == Filters::kSinks ? ", sink filters" : "");
        }
       }
       filters_ = Filters::kOff;
      }
    }
  }
  // With scans shared out, nearly every statement has a stage on the tasks.
  EXPECT_GT(distributed, plans * 3 / 4) << distributed << " of " << plans;
  // And the runtime filters were tried on many.
  EXPECT_GT(probing, 50) << probing << " of " << plans;
  // Those an exchange's sink builds too.
  EXPECT_GT(sinking, 20) << sinking << " of " << plans;
}

}  // namespace

namespace {

// Distinct counts (PlacementOptions::ndv) change the decisions the optimizer's estimates made.
// `few` is unfiltered and small, and only 2 of its 50 keys are fact's: DuckDB's estimate assumes
// one side's keys are among the other's (containment) and takes the join to keep every fact row,
// so a runtime filter "cannot pay"; the sketches' overlap says 2 keys of 50, 1 row in 25.
TEST_F(Placement, DistinctCountsDecideARuntimeFilterOnAnUnfilteredSmallTable) {
  Must(connection_, "CREATE TABLE few AS SELECT CASE WHEN i < 2 THEN i * 25 ELSE 1000 + i END AS d, 'few' || i AS label FROM range(50) r(i)");
  const std::map<std::string, TestTable> tables = {{"fact", {true, "k"}}, {"few", {true}}};
  // The fact side is gathered: at these sizes a filter never pays against a hash exchange's
  // cheaper rows, and what is tested is the estimate that decides it.
  const std::set<std::string> off = {"single-scan", "broadcast", "replicated", "partial", "hash"};
  const std::string sql = "SELECT few.label, count(*), sum(f.v) FROM fact f JOIN few ON f.d = few.d GROUP BY few.label";
  filters_ = Filters::kChosen;
  auto plain = Plan(sql, 4, tables, off);
  EXPECT_EQ(Probing(plain), 0) << plain.Explain();
  EXPECT_EQ(Wrong(sql, plain), "");
  Sketch("fact", "d");
  Sketch("few", "d");
  auto plan = Plan(sql, 4, tables, off);
  EXPECT_EQ(Probing(plan), 1) << plan.Explain();
  EXPECT_EQ(Wrong(sql, plan), "");
  EXPECT_NE(plan.Explain().find("estimate: join fact.d = few.d: distinct 50 (exact) and 50 (exact), shared 2"), std::string::npos)
      << plan.Explain();
  // Off by rule: as without.
  EXPECT_EQ(Probing(Plan(sql, 4, tables, {"single-scan", "broadcast", "replicated", "partial", "hash", "ndv"})), 0);
  filters_ = Filters::kOff;
}

// A runtime filter holds the build side's distinct keys, not its rows: 20,000 rows of `many`
// repeat 50 keys, and the filter is chosen (and sized) for the 50 the sketches count.
TEST_F(Placement, ARuntimeFilterIsChosenForTheBuildSidesDistinctKeys) {
  Must(connection_, "CREATE TABLE many AS SELECT CASE WHEN i % 50 < 2 THEN (i % 50) * 25 ELSE 1000 + i % 50 END AS d, 'many' || i AS label "
                    "FROM range(20000) r(i)");
  const std::map<std::string, TestTable> tables = {{"fact", {true, "k"}}, {"many", {true}}};
  const std::set<std::string> off = {"single-scan", "broadcast", "replicated", "partial", "hash"};
  const std::string sql = "SELECT count(*), sum(f.v) FROM fact f JOIN many ON f.d = many.d";
  Sketch("fact", "d");
  Sketch("many", "d");
  filters_ = Filters::kChosen;
  build_keys_.clear();
  auto plan = Plan(sql, 4, tables, off);
  filters_ = Filters::kOff;
  EXPECT_EQ(Wrong(sql, plan), "");
  ASSERT_FALSE(build_keys_.empty()) << plan.Explain();
  EXPECT_NE(std::find(build_keys_.begin(), build_keys_.end(), 50.0), build_keys_.end()) << plan.Explain();
}

// An expression's calls cost where its rows are: an aggregate of four digests a row is worth
// spreading over the nodes in each branch of a UNION ALL (three nodes: 0.18 s; with one branch on
// the asking node, as its rows alone priced it, 0.40 s).
TEST_F(Placement, ExpensiveExpressionsAreEvaluatedWhereTheRowsAre) {
  auto spread = [&](const std::string& aggregate) {
    const std::string sql = "SELECT " + aggregate + " FROM fact WHERE g <= 4 UNION ALL SELECT " + aggregate + " FROM fact WHERE g > 4";
    auto plan = Plan(sql, 3, kHashed, {});
    EXPECT_EQ(Wrong(sql, plan), "");
    const std::string explained = plan.Explain();
    size_t count = 0;
    for (size_t at = explained.find("on every node"); at != std::string::npos; at = explained.find("on every node", at + 1)) ++count;
    return std::to_string(count) + "\n" + explained;
  };
  cost_ = Scaled(75);  // fact as if 3M rows, the integration test's
  // Without the digests the branches are cheapest here (two counts of 1.5M rows: 6 ms on one node).
  EXPECT_EQ(spread("max(k)").substr(0, 1), "0") << spread("max(k)");
  EXPECT_EQ(spread("max(md5(md5(md5(md5(k::VARCHAR)))))").substr(0, 1), "2") << spread("max(md5(md5(md5(md5(k::VARCHAR)))))");
  cost_ = Unfixed();
}

// Probe rows that find no match cost a lookup once a task's hash table no longer stays in a
// core's cache: in the fixture's scaled model 20 customers stand for 20,000, and fact's probes of
// them are priced as lookups (a third of the cost of probing every customer, which all match;
// under a twentieth at their own size, as the test above shows).
TEST_F(Placement, UnmatchedProbesOfALargeHashTableArePricedAsLookups) {
  Sketch("fact", "c");
  Sketch("customer", "c");
  const double nudge = 1e-9;
  auto lookups = [&](const std::string& sql, bool filtered) {
    if (filtered) ReadFiltered(sql);
    auto plain = Plan(sql, 3, kHashed);
    cost_.probe_row += nudge;
    auto dearer = Plan(sql, 3, kHashed);
    cost_ = Unfixed();
    EXPECT_EQ(plain.Explain(), dearer.Explain()) << "the nudge changed the shape";
    return (dearer.cost - plain.cost) / nudge;
  };
  const double filtered = lookups("SELECT k, v FROM fact JOIN customer USING (c) WHERE cname LIKE '%17'", true);
  const double every = lookups("SELECT k, v FROM fact JOIN customer USING (c)", false);
  ASSERT_GT(every, 0);
  EXPECT_GT(filtered / every, 0.25) << filtered << " of " << every;  // at their own sizes: under 0.05
  sketches_.clear();
  filtered_.clear();
}

// Every stage starts at once and pays its fixed cost meanwhile: a chain of stages costs one
// stage's fixed cost and a short hop for each further one, not a full one each. TPC-H Q16 (SF10):
// its chains of 4 and 5 stages finished 89 and 86 ms after their stages started.
TEST_F(Placement, AChainOfStagesPaysOneStagesFixedCostAndAHopForEachFurther) {
  const std::string sql = "SELECT g, count(*) FROM (SELECT d, g, count(*) AS n FROM fact GROUP BY d, g) GROUP BY g";
  const std::set<std::string> off = {"partial", "broadcast", "replicated"};
  auto plain = Plan(sql, 3, kHashed, off, true);
  int stages = 0;
  for (const auto& stage : plain.stages) stages += stage.on_workers ? 1 : 0;
  ASSERT_GE(stages, 2) << plain.Explain();
  const CostModel before = cost_;
  cost_.stage_seconds += 0.001;
  auto dearer_stage = Plan(sql, 3, kHashed, off, true);
  cost_ = before;
  cost_.hop_seconds += 0.001;
  auto dearer_hop = Plan(sql, 3, kHashed, off, true);
  cost_ = before;
  EXPECT_EQ(plain.Explain(), dearer_stage.Explain());
  EXPECT_EQ(plain.Explain(), dearer_hop.Explain());
  EXPECT_NEAR((dearer_stage.cost - plain.cost) / 0.001, 1, 1e-6) << plain.Explain();
  EXPECT_NEAR((dearer_hop.cost - plain.cost) / 0.001, stages - 1, 1e-6) << plain.Explain();
}

// Wide text a call makes costs by its bytes: hash(repeat(id::VARCHAR, 60)) makes about 400 bytes
// a row (217 ns a row on one thread, against 12 ns for the bare cast), and a UNION ALL of two
// such aggregates over 3.6M rows ran one branch on the asking node (0.41 s; spread, 0.15 s).
TEST_F(Placement, WideTextIsPricedByTheBytesItMakes) {
  auto spread = [&](const std::string& aggregate) {
    const std::string sql = "SELECT " + aggregate + " FROM fact WHERE g <= 4 UNION ALL SELECT " + aggregate + " FROM fact WHERE g > 4";
    auto plan = Plan(sql, 3, kHashed, {});
    EXPECT_EQ(Wrong(sql, plan), "");
    const std::string explained = plan.Explain();
    size_t count = 0;
    for (size_t at = explained.find("on every node"); at != std::string::npos; at = explained.find("on every node", at + 1)) ++count;
    return std::to_string(count) + "\n" + explained;
  };
  cost_ = Scaled(75);  // fact as if 3M rows, the integration test's
  // A short text value per row is still not worth spreading; 400 bytes of it are, in both branches.
  EXPECT_EQ(spread("max(hash(k::VARCHAR))").substr(0, 1), "0") << spread("max(hash(k::VARCHAR))");
  EXPECT_EQ(spread("sum(hash(repeat(k::VARCHAR, 60)))").substr(0, 1), "2") << spread("sum(hash(repeat(k::VARCHAR, 60)))");
  cost_ = Unfixed();
}

// Rows hashed by a join key with few values are not spread evenly, and the work done on them
// takes as long as the busiest task's share: TPC-H Q16 at SF10 joins parts to its 8 sizes, and
// the node that held 4 of them took 87 ms in the stage after, the other two 41 ms.
TEST(BusiestShare, IsTheExpectedLargestShareOfFewValues) {
  EXPECT_NEAR(BusiestShare(8, 3), 0.509, 0.002);   // exactly: E[max of 8 values over 3] / 8
  EXPECT_NEAR(BusiestShare(8, 4), 0.442, 0.002);
  EXPECT_NEAR(BusiestShare(50, 3), 0.403, 0.002);
  EXPECT_DOUBLE_EQ(BusiestShare(1, 4), 1.0);         // one value: every row in one task
  EXPECT_DOUBLE_EQ(BusiestShare(2, 1), 1.0);
  // Many values: close to an even share, never under it.
  EXPECT_GE(BusiestShare(1e6, 4), 0.25);
  EXPECT_LT(BusiestShare(1e6, 4), 0.252);
  EXPECT_GT(BusiestShare(100, 4), BusiestShare(1000, 4));
}

// The groups' count decides between a partial aggregate on the nodes (states gathered and
// combined) and exchanging rows by the groups: DuckDB takes every row of a join's output as its
// own group; a source that says the group key has 3 values makes the partial aggregate pay.
TEST_F(Placement, DistinctCountsDecideAPartialAggregate) {
  Must(connection_, "CREATE TABLE few AS SELECT CASE WHEN i < 2 THEN i * 25 ELSE 1000 + i END AS d, 'few' || i AS label FROM range(50) r(i)");
  Must(connection_, "CREATE TABLE fact3 AS SELECT k % 3 AS k3, d FROM fact");
  const std::map<std::string, TestTable> tables = {{"fact3", {true, "k3"}}, {"few", {true}}};
  const std::set<std::string> off = {"single-scan", "replicated"};
  const std::string sql = "SELECT f.k3, count(*) FROM fact3 f JOIN few ON f.d = few.d GROUP BY f.k3";
  auto partial = [](const StagePlan& plan) { return plan.Explain().find("partial AGGREGATE") != std::string::npos; };
  Sketch("fact3", "d");
  Sketch("few", "d");
  distinct_["fact3.k3"] = 40000;  // as if every row were its own group
  auto many = Plan(sql, 4, tables, off);
  EXPECT_FALSE(partial(many)) << many.Explain();
  EXPECT_EQ(Wrong(sql, many), "");
  Sketch("fact3", "k3");
  distinct_.clear();
  auto three = Plan(sql, 4, tables, off);
  EXPECT_TRUE(partial(three)) << three.Explain();
  EXPECT_NE(three.Explain().find("group by fact3.k3 (3, exact): about 3 groups"), std::string::npos) << three.Explain();
  EXPECT_EQ(Wrong(sql, three), "");
  sketches_.clear();
}

const std::string kGroupedSemiJoin =
    "SELECT f.k, sum(f.vv) FROM (SELECT k,c,v*v AS vv FROM fact WHERE g=1) f "
    "SEMI JOIN (SELECT c FROM customer WHERE segment=1) d ON f.c=d.c GROUP BY f.k";

StagePlan Placement::RepriceSemiJoin(PlacementOptions options) {
  // Keep the projection above the measured fact scan and below the semi join.
  Must(connection_, "SET disabled_optimizers='projection_placement,compressed_materialization'");
  Sketch("fact", "k");
  Sketch("fact", "c");
  Sketch("customer", "c");
  ReadFiltered(kGroupedSemiJoin);
  const auto& measured = filtered_.at("fact.c");
  StagePlan plan;
  InTransaction(*connection_.context, [&] {
    auto optimized = Optimize(*connection_.context, kGroupedSemiJoin);
    // Make the optimizer predict very few groups, including through the result projections.
    auto* group = optimized.root.get();
    while (group->type == dd::LogicalOperatorType::LOGICAL_PROJECTION) {
      group->estimated_cardinality = 1;
      group = group->children[0].get();
    }
    ASSERT_EQ(group->type, dd::LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
    group->estimated_cardinality = 1;

    options.tasks = 3;
    options.cost.threads = 1;
    options.cost.scan_row = 0.00002;
    options.off.insert({"replicated", "partial"});
    options.ndv = TestNdv();
    for (const auto& side : FilteredSides(*optimized.root)) {
      if (side.get->GetTable()->name.GetIdentifierName() == "customer") {
        options.unmeasured_filters.insert(side.get);
      } else {
        options.ndv->filtered = [scan = side.scan, &measured](const dd::LogicalOperator& op,
                                                              const ColumnOrigin*) -> std::optional<FilteredStats> {
          if (&op != scan) return std::nullopt;
          return FilteredStats{measured.second, measured.first.Distinct().estimate, "measured"};
        };
      }
    }
    options.scan = [](dd::LogicalGet& get, int tasks) {
      auto info = TestScan({{"fact", {true, "k"}}, {"customer", {true, "c"}}}, get, tasks);
      if (info.split) info.split->share.counts.assign(tasks, 1);
      return info;
    };
    options.input_sql = [&](const InputRef& input, const std::vector<Stage>&) { return TestInputSql(prefix_, input); };
    plan = Place(*connection_.context, optimized, options);
  });
  return plan;
}

TEST_F(Placement, RepricingASemiJoinKeepsProjectedFilterCounts) {
  PlacementOptions options;
  options.cost.gather_bytes_per_s = 1000;  // Only a small result is worth gathering.
  options.off.insert("broadcast");
  const auto plan = RepriceSemiJoin(options);
  const auto& measured = filtered_.at("fact.c");
  ASSERT_NE(plan.Explain().find("semi join with unmeasured filters"), std::string::npos) << plan.Explain();
  EXPECT_TRUE(std::any_of(plan.stages.begin(), plan.stages.end(), [&](const Stage& stage) {
    return stage.output == Output::kHash && stage.what == "PROJECTION" && stage.rows == measured.second;
  })) << plan.Explain();
  EXPECT_EQ(Wrong(kGroupedSemiJoin, plan), "");
}

TEST_F(Placement, RepricingASemiJoinAvoidsTheStageThatCouldNotBeWritten) {
  // Broadcasting the customers initially beats a local plan that computes a common subquery once.
  PlacementOptions options;
  options.cost.gather_bytes_per_s = 6400;
  options.cost.exchange_bytes_per_s = 55000;
  options.cost_to_beat = 3.2;
  const auto first = RepriceSemiJoin(options);
  ASSERT_FALSE(first.stages.empty());
  ASSERT_EQ(first.stages.front().output, Output::kBroadcast) << first.Explain();
  ASSERT_EQ(first.stages.front().rows, 500);

  // Refuse the broadcast just once. A recheck that forgets the exclusion can pick it again.
  bool refused = false;
  options.at_version = [&](dd::LogicalGet& get) -> std::string {
    if (!refused && get.GetTable()->name.GetIdentifierName() == "customer") {
      refused = true;
      throw NotPlaced("cannot write the customer scan");
    }
    return "";
  };
  const auto plan = RepriceSemiJoin(options);
  ASSERT_TRUE(refused);
  ASSERT_NE(plan.Explain().find("semi join with unmeasured filters"), std::string::npos) << plan.Explain();
  EXPECT_LT(plan.cost, options.cost_to_beat / 1.5);
  EXPECT_TRUE(std::none_of(plan.stages.begin(), plan.stages.end(), [](const Stage& stage) {
    return stage.output == Output::kBroadcast;
  })) << plan.Explain();
  EXPECT_EQ(Wrong(kGroupedSemiJoin, plan), "");
}

// A filtered dimension read at plan time (FilteredSides, FilteredKeySql). DuckDB takes a filter
// it cannot judge to keep a fifth of the rows; with the whole tables' sketches (every key shared)
// the join then keeps a fifth of fact's rows and a runtime filter pays. Read, `a + b < 2` keeps
// 1998 of `cust2`'s 2000 rows and keys: the filter would let nearly everything through, and is
// not made; `a = 1 AND b = 1` keeps 2 (1 fact row in 1000): it is.
TEST_F(Placement, AFilteredSideReadAtPlanTimeDecidesARuntimeFilter) {
  Must(connection_,
       "CREATE TABLE cust2 AS SELECT i AS c, CASE WHEN i < 1000 THEN 1 ELSE 0 END AS a, CASE WHEN i >= 998 THEN 1 ELSE 0 END AS b, "
       "'c' || i AS cname FROM range(2000) r(i)");
  const std::map<std::string, TestTable> tables = {{"fact", {true, "k"}}, {"cust2", {true}}};
  // The fact side is gathered: at these sizes a filter never pays against a hash exchange's
  // cheaper rows, and what is tested is the estimate that decides it.
  const std::set<std::string> off = {"single-scan", "broadcast", "replicated", "partial", "hash"};
  auto statement = [](const std::string& where) {
    return "SELECT cust2.cname, count(*), sum(f.v) FROM fact f JOIN cust2 ON f.c = cust2.c WHERE " + where + " GROUP BY cust2.cname";
  };
  filters_ = Filters::kChosen;
  Sketch("fact", "c");
  Sketch("cust2", "c");
  const std::string most = statement("cust2.a + cust2.b < 2");
  auto guessed = Plan(most, 4, tables, off);
  EXPECT_EQ(Probing(guessed), 1) << guessed.Explain();
  EXPECT_EQ(Wrong(most, guessed), "");
  ReadFiltered(most);
  ASSERT_TRUE(filtered_.count("cust2.c"));
  EXPECT_EQ(filtered_["cust2.c"].second, 1998);
  auto read = Plan(most, 4, tables, off);
  EXPECT_EQ(Probing(read), 0) << read.Explain();
  EXPECT_EQ(Wrong(most, read), "");
  EXPECT_NE(read.Explain().find("estimate: filtered cust2: 1998 rows (read at plan time; the optimizer said 400)"), std::string::npos)
      << read.Explain();
  EXPECT_NE(read.Explain().find("1998 of cust2.c after its filters (read at plan time)"), std::string::npos) << read.Explain();
  filtered_.clear();
  const std::string two = statement("cust2.a = 1 AND cust2.b = 1");
  ReadFiltered(two);
  EXPECT_EQ(filtered_["cust2.c"].second, 2);
  auto few = Plan(two, 4, tables, off);
  EXPECT_EQ(Probing(few), 1) << few.Explain();
  EXPECT_EQ(Wrong(two, few), "");
  EXPECT_NE(few.Explain().find("estimate: filtered cust2: 2 rows"), std::string::npos) << few.Explain();
  // Off by rule: as DuckDB guessed.
  EXPECT_EQ(Probing(Plan(most, 4, tables, {"single-scan", "broadcast", "replicated", "partial", "hash", "ndv"})), 1);
  filters_ = Filters::kOff;
  sketches_.clear();
  filtered_.clear();
}

}  // namespace
// A filtered dimension whose surviving keys lie inside the fact's key range: TPC-DS's date_dim
// filtered to a year (366 of 73,049 dates) keeps a fifth of store_sales (whose sales span five
// years), not 366 / 73,049 of it. Taking the filter's share of the dimension's own keys made
// Q67's join 14.8M rows for about 578M at SF1000, and the plan gathered it to the asking node.
// The share of the fact's keys among the filtered keys, measured with the sketches, says so.
TEST_F(Placement, AFilteredDimensionKeepsTheShareOfTheFactsKeysItHolds) {
  Must(connection_, "CREATE TABLE sales AS SELECT i AS id, 1000 + (i * 7919) % 1000 AS d, (i % 101)::DECIMAL(12, 2) AS v FROM range(200000) r(i)");
  Must(connection_, "CREATE TABLE dates AS SELECT i AS d, i // 365 AS yr, (i % 12)::INTEGER AS moy FROM range(10000) r(i)");
  const std::map<std::string, TestTable> tables = {{"sales", {true, "id"}}, {"dates", {true, "d"}}};
  const std::string sql = "SELECT dt.moy, count(*), sum(s.v) FROM sales s JOIN dates dt ON s.d = dt.d WHERE dt.yr = 3 GROUP BY dt.moy";
  const auto actual = connection_.Query("SELECT count(*) FROM sales s JOIN dates dt ON s.d = dt.d WHERE dt.yr = 3")
                          ->Fetch()
                          ->GetValue(0, 0)
                          .GetValue<int64_t>();
  ASSERT_GT(actual, 50000);  // 365 of the fact's 1,000 dates: 73,000 rows
  Sketch("sales", "d");
  Sketch("dates", "d");
  ReadFiltered(sql);
  auto plan = Plan(sql, 4, tables);
  const std::string explain = plan.Explain();
  std::smatch found;
  ASSERT_TRUE(std::regex_search(explain, found, std::regex("join sales\\.d = dates\\.d: [^\\n]* about ([0-9]+) rows"))) << explain;
  const double estimated = std::stod(found[1].str());
  EXPECT_GT(estimated, actual / 2.0) << actual << " rows\n" << explain;
  EXPECT_LT(estimated, actual * 2.0) << actual << " rows\n" << explain;
  EXPECT_NE(explain.find("of sales.d's keys"), std::string::npos) << explain;
  EXPECT_EQ(Wrong(sql, plan), "");
  // A filter the fact's keys say nothing about (keys outside its range) keeps none of it.
  const std::string outside = "SELECT dt.moy, count(*), sum(s.v) FROM sales s JOIN dates dt ON s.d = dt.d WHERE dt.yr = 3 OR dt.yr = 20 GROUP BY dt.moy";
  filtered_.clear();
  ReadFiltered(outside);
  plan = Plan(outside, 4, tables);
  const std::string explained = plan.Explain();
  ASSERT_TRUE(std::regex_search(explained, found, std::regex("join sales\\.d = dates\\.d: [^\\n]* about ([0-9]+) rows"))) << plan.Explain();
  EXPECT_GT(std::stod(found[1].str()), actual / 2.0) << plan.Explain();
  EXPECT_LT(std::stod(found[1].str()), actual * 2.0) << plan.Explain();
  EXPECT_EQ(Wrong(outside, plan), "");
  sketches_.clear();
  filtered_.clear();
}

// Two sides grouped by the keys they are joined on: a row of one meets at most one row of the
// other, whatever each key alone would say (TPC-DS Q78: channels' sales grouped by year, item and
// customer, joined on all three; by the customer alone, 35 times the rows of either side). Here each
// key alone says 200 times the rows of the smaller side.
TEST_F(Placement, ASideGroupedByTheJoinKeysMeetsEachOtherRowAtMostOnce) {
  Must(connection_, "CREATE TABLE store_s AS SELECT i % 200 AS item, (i // 200) % 200 AS cust, (i % 97)::DECIMAL(12, 2) AS v FROM range(400000) r(i)");
  Must(connection_, "CREATE TABLE web_s AS SELECT i % 200 AS item, (i // 200) % 200 AS cust, (i % 89)::DECIMAL(12, 2) AS v FROM range(20000) r(i)");
  const std::map<std::string, TestTable> tables = {{"store_s", {true, "item"}}, {"web_s", {true, "item"}}};
  const std::string joined = "FROM (SELECT item, cust, sum(v) AS sv FROM store_s GROUP BY item, cust) a "
                             "JOIN (SELECT item, cust, sum(v) AS wv FROM web_s GROUP BY item, cust) b ON a.item = b.item AND a.cust = b.cust";
  const std::string sql = "SELECT a.item, a.cust, a.sv, b.wv " + joined + " ORDER BY a.sv DESC, a.item, a.cust LIMIT 100";
  const auto actual = connection_.Query("SELECT count(*) " + joined)->Fetch()->GetValue(0, 0).GetValue<int64_t>();
  ASSERT_GT(actual, 1000);
  Sketch("store_s", "item");
  Sketch("store_s", "cust");
  Sketch("web_s", "item");
  Sketch("web_s", "cust");
  auto plan = Plan(sql, 4, tables);
  const std::string explain = plan.Explain();
  std::smatch found;
  ASSERT_TRUE(std::regex_search(explain, found, std::regex("join store_s\\.\\w+ = web_s\\.\\w+: [^\\n]* about ([0-9]+) rows"))) << explain;
  const double estimated = std::stod(found[1].str());
  const auto rows = [&](const std::string& table) {
    return connection_.Query("SELECT count(*) FROM (SELECT DISTINCT item, cust FROM " + table + ")")->Fetch()->GetValue(0, 0).GetValue<int64_t>();
  };
  EXPECT_LE(estimated, static_cast<double>(std::min(rows("store_s"), rows("web_s")))) << actual << " rows\n" << explain;
  EXPECT_NE(explain.find("grouped by the keys"), std::string::npos) << explain;
  EXPECT_EQ(Wrong(sql, plan), "");
  sketches_.clear();
}

// Golden plans of the cost model (plan/cost.hpp), at the rates of tables a thousand times the
// size of these: each is a choice an earlier model got wrong, and each plan still gives the
// one-node answer.
namespace {

std::string What(const StagePlan& plan) {
  std::string out;
  for (const auto& stage : plan.stages) out += (out.empty() ? "" : "; ") + stage.what + " -> " + Outputs(StagePlan{{stage}});
  return out;
}

int Count(const std::string& outputs, const std::string& what) {
  int n = 0;
  for (size_t at = outputs.find(what); at != std::string::npos; at = outputs.find(what, at + 1)) ++n;
  return n;
}

// A VALUES list of constants is computed by every task itself: nothing is sent for it.
TEST_F(Placement, ConstantValuesAreComputedInEveryTaskNotBroadcast) {
  const std::string sql = "SELECT v.n, count(*), sum(f.v) FROM fact f JOIN (VALUES (1, 'one'), (2, 'two'), (3, 'three')) v(k, n) "
                          "ON f.g = v.k GROUP BY v.n";
  auto plan = Plan(sql, 3, kHashed);
  EXPECT_EQ(Outputs(plan), "gather,1:result") << plan.Explain();
  EXPECT_NE(plan.stages[0].task_sql[0].find("VALUES"), std::string::npos) << plan.stages[0].task_sql[0];
  EXPECT_EQ(Wrong(sql, plan), "");
  // A value that is not a constant (random()) stays on the asking node and is broadcast.
  const std::string drawn = "SELECT count(*) FROM fact f JOIN (VALUES (1, random()), (2, random())) v(k, r) ON f.g = v.k";
  plan = Plan(drawn, 3, kHashed);
  EXPECT_EQ(Count(Outputs(plan), "1:broadcast"), 1) << plan.Explain();
}

// A small filtered dimension that every task can read is read whole by each, not shared out and
// broadcast from every node; neither is the join of it with another small table.
TEST_F(Placement, ASmallDimensionEveryTaskCanReadIsReadWholeNotBroadcast) {
  const std::map<std::string, TestTable> tables = {
      {"fact", {true, "k"}}, {"customer", {true, "c"}}, {"dim", {true, "d"}}, {"local_only", {false}}};
  const std::string sql = "SELECT d.name, count(*), sum(f.v) FROM fact f JOIN dim d ON f.d = d.d WHERE d.region = 2 GROUP BY d.name";
  auto plan = Plan(sql, 3, tables);
  EXPECT_EQ(Outputs(plan), "gather,1:result") << plan.Explain();
  EXPECT_EQ(Wrong(sql, plan), "");
  const std::string two = "SELECT d.name, c.segment, count(*), sum(f.v) FROM fact f JOIN (customer c JOIN dim d ON c.c % 50 = d.d) "
                          "ON f.c = c.c WHERE d.region = 2 GROUP BY d.name, c.segment";
  plan = Plan(two, 3, tables);
  EXPECT_EQ(Count(Outputs(plan), "broadcast"), 0) << plan.Explain();
  EXPECT_EQ(Wrong(two, plan), "");
}

// Two large sides, neither shared out by the join key: both are hashed by it, rather than one
// broadcast to every task.
TEST_F(Placement, ALargeSideIsHashedToTheOtherNotBroadcast) {
  Must(connection_, "CREATE TABLE fact2 AS SELECT i AS k2, i % 97 AS h, i * 3 AS w FROM range(40000) r(i)");
  const std::map<std::string, TestTable> tables = {{"fact", {true, "k"}}, {"fact2", {true, "h"}}};
  const std::string sql = "SELECT f.g, count(*), sum(f2.w) FROM fact f JOIN fact2 f2 ON f.k = f2.k2 GROUP BY f.g";
  auto plan = Plan(sql, 3, tables);
  EXPECT_EQ(Outputs(plan).substr(0, 10), "hash,hash,") << plan.Explain();
  EXPECT_EQ(Count(Outputs(plan), "broadcast"), 0) << plan.Explain();
  EXPECT_EQ(Wrong(sql, plan), "");
}

// A large table only the asking node has, joined with a shared-out table whose few matching rows
// a filter of its keys finds: the table is not broadcast to every task. Where the nodes send each
// other no rows (they read big's shares, and only the asking node gathers), the filter goes to the
// tasks and the few rows come back, rather than the whole of big. (Its test of a row priced as
// measured, CostModel::filter_row, a filter no longer pays where the rows can move by hash between
// the nodes, and a table of 30,000 rows here costs less broadcast.)
TEST_F(Placement, ALargeLocalTableFiltersTheOtherSideRatherThanBeingBroadcast) {
  Must(connection_, "CREATE TABLE local_big AS SELECT 1990 + i AS c, i % 7 AS x FROM range(60000) r(i)");
  Must(connection_, "CREATE TABLE big AS SELECT i AS k, i % 2000 AS c, (i % 101)::DECIMAL(12, 2) AS v FROM range(400000) r(i)");
  const std::map<std::string, TestTable> tables = {{"big", {true, "k"}}, {"local_big", {false}}};
  const std::string sql = "SELECT b.x, count(*), sum(f.v) FROM big f JOIN local_big b ON f.c = b.c GROUP BY b.x";
  filters_ = Filters::kChosen;
  Sketch("big", "c");
  Sketch("local_big", "c");
  auto plan = Plan(sql, 3, tables);
  EXPECT_EQ(Count(Outputs(plan), "broadcast"), 0) << plan.Explain();
  EXPECT_EQ(Wrong(sql, plan), "");
  auto gathered = Plan(sql, 3, tables, {"hash", "broadcast", "single-scan"});
  EXPECT_EQ(Probing(gathered), 1) << gathered.Explain();
  EXPECT_EQ(Wrong(sql, gathered), "");
  filters_ = Filters::kOff;
  sketches_.clear();
}

// A table whose filter the optimizer cannot judge (it then says a fifth of the rows stay) and that
// keeps every row: TPC-H Q21's orders WHERE o_orderstatus = 'F' over Parquet (estimated 240,000,
// half of 1.5M kept) was broadcast as if small, 1.26M rows to each node. What a broadcast costs
// grows with the rows sent to every node, so the guessed side is costed as if its filter kept
// more than the guess; here the other table (exact rows) is the one broadcast.
TEST_F(Placement, ATableBehindAGuessedFilterIsNotBroadcast) {
  Must(connection_, "CREATE TABLE big AS SELECT i AS k, i % 2000 AS c, (i % 101)::DECIMAL(12, 2) AS v FROM range(200000) r(i)");
  Must(connection_, "CREATE TABLE ord AS SELECT i AS o, i % 89 AS h, CASE WHEN i % 50 = 0 THEN 'O' ELSE 'F' END AS status, i % 13 AS x FROM range(400000) r(i)");
  const std::map<std::string, TestTable> tables = {{"big", {true, "k"}}, {"ord", {true, "h"}}};
  const std::string sql = "SELECT o.x, count(*), sum(f.v) FROM big f JOIN ord o ON f.c * 100 + f.k % 100 = o.o WHERE o.status || o.x <> 'Z' GROUP BY o.x";
  // Not read whole by every task (as a source whose rows another stage filters is not).
  auto plan = Plan(sql, 3, tables, {"replicated"});
  EXPECT_EQ(plan.Explain().find("FILTER, on every node -> broadcast"), std::string::npos) << plan.Explain();
  EXPECT_EQ(Wrong(sql, plan), "");
}

// Groups whose number is not known yet (no distinct counts: a column still being sketched, an
// expression), of a large input: DuckDB's guess is the input's rows, no information. The rows are
// aggregated where they are and their states go to the asking node in the one stage.
TEST_F(Placement, UncountedGroupsOfALargeInputAreAggregatedWhereTheRowsAre) {
  Must(connection_, "CREATE TABLE lines AS SELECT i AS k, i % 2000 AS c, 'p' || (i % 5) AS priority, (i % 101)::DECIMAL(12, 2) AS v FROM range(400000) r(i)");
  Must(connection_, "CREATE TABLE heads AS SELECT i AS c, i % 3 AS s FROM range(2000) r(i)");
  const std::map<std::string, TestTable> tables = {{"lines", {true, "k"}}, {"heads", {true, "c"}}};
  const std::string sql = "SELECT upper(l.priority) AS p, count(*), sum(l.v), max(l.k) FROM lines l JOIN heads h ON l.c = h.c WHERE h.s < 2 GROUP BY p";
  auto plan = Plan(sql, 3, tables);
  EXPECT_EQ(What(plan).rfind("partial AGGREGATE -> gather", 0), 0u) << plan.Explain();
  EXPECT_EQ(Wrong(sql, plan), "");
}

// A sketch for the first key can be the same for a six-group result and
// a group per row. Check both before changing how partial statistics are costed.
TEST_F(Placement, SmallGroupKeyDoesNotBoundAnUncountedSecondKey) {
  cost_ = Scaled(1);  // real rows, including the fallback number of groups
  Must(connection_,
       "CREATE TABLE flags AS SELECT i AS k, 'f' || (i % 3) AS f, 's' || (i % 2) AS s, "
       "i % 25000 AS c, (i % 101)::DECIMAL(12, 2) AS v FROM range(400000) r(i)");
  const std::map<std::string, TestTable> tables = {{"flags", {true, "k"}}};
  // Expressions hide the table's built-in distinct counts, as for a file scan.
  const std::string sql = "SELECT upper(f), upper(s), count(*), sum(v), avg(v) FROM flags GROUP BY 1, 2 ORDER BY 1, 2";
  for (const std::string column : {"f", "s"}) {
    sketches_.clear();
    Sketch("flags", column, false);
    const auto plan = Plan(sql, 3, tables);
    EXPECT_NE(plan.Explain().find("columns with no distinct count"), std::string::npos) << plan.Explain();
    EXPECT_EQ(Wrong(sql, plan, true), "");
  }
  Sketch("flags", "f", false);
  const auto both = Plan(sql, 3, tables);
  EXPECT_EQ(What(both).rfind("partial AGGREGATE -> gather", 0), 0u) << both.Explain();
  EXPECT_EQ(Wrong(sql, both, true), "");
  // A large known lower bound still rules out gathering every state.
  const std::string many = "SELECT c, upper(s), count(*), sum(v) FROM flags GROUP BY c, upper(s)";
  sketches_.clear();
  Sketch("flags", "c");
  const auto plan = Plan(many, 3, tables, kSplit);
  EXPECT_NE(plan.Explain().find("columns with no distinct count"), std::string::npos) << plan.Explain();
  EXPECT_NE(What(plan).rfind("partial AGGREGATE -> gather", 0), 0u) << plan.Explain();

  // With a downstream top-N, each worker can discard most of the groups.
  // Knowing only the small column must not introduce a second aggregation.
  sketches_.clear();
  Sketch("flags", "f", false);
  const std::string top = "SELECT upper(f), k, sum(v) AS t FROM flags GROUP BY 1, 2 ORDER BY t DESC, k LIMIT 10";
  const auto limited = Plan(top, 3, tables, kSplit);
  EXPECT_NE(limited.Explain().find("columns with no distinct count"), std::string::npos) << limited.Explain();
  EXPECT_EQ(limited.Explain().find("partial AGGREGATE"), std::string::npos) << limited.Explain();
  EXPECT_EQ(Wrong(top, limited, true), "");
}

// The same groups when a side read at plan time makes the join's input larger than DuckDB said
// (heads' filter keeps 1,334 of 2,000; DuckDB guessed 400): the input grows with it, the groups'
// guess does not (groups do not grow with their input), and the guess is still DuckDB's
// placeholder, not a count. TPC-H at SF1: lineitem's shipdate filter read at plan time (3.49M for
// 1.2M) made o_orderpriority's 5 groups an exchange by hash.
TEST_F(Placement, UncountedGroupsStayAPlaceholderWhenASideReadAtPlanTimeGrows) {
  Must(connection_, "CREATE TABLE lines AS SELECT i AS k, i % 2000 AS c, 'p' || (i % 5) AS priority, (i % 101)::DECIMAL(12, 2) AS v FROM range(400000) r(i)");
  Must(connection_, "CREATE TABLE heads AS SELECT i AS c, i % 3 AS s FROM range(2000) r(i)");
  const std::map<std::string, TestTable> tables = {{"lines", {true, "k"}}, {"heads", {true, "c"}}};
  const std::string sql = "SELECT upper(l.priority) AS p, count(*), sum(l.v), max(l.k) FROM lines l JOIN heads h ON l.c = h.c WHERE h.s < 2 GROUP BY p";
  Sketch("lines", "c");
  Sketch("heads", "c");
  ReadFiltered(sql);
  auto plan = Plan(sql, 3, tables);
  EXPECT_NE(plan.Explain().find("filtered heads: 1334 rows"), std::string::npos) << plan.Explain();
  EXPECT_EQ(What(plan).rfind("partial AGGREGATE -> gather", 0), 0u) << plan.Explain();
  EXPECT_EQ(Wrong(sql, plan), "");
  sketches_.clear();
  filtered_.clear();
}

// Groups on a counted column and a date part of another (TPC-H Q9: nation and the year of
// o_orderdate): the part takes no more values than the years in its column's range (from the
// scan's statistics), so the groups are counted (25 nations x 7 years), not left to DuckDB's guess
// of a group per row. Hedged with that guess, Q9's 4.28B rows were gathered to the asking node
// whole at SF1000 (52-55 s) rather than aggregated where they are (200 rows gathered).
TEST_F(Placement, ADatePartGroupIsBoundedByItsColumnsRange) {
  Must(connection_, "CREATE TABLE ords AS SELECT i AS k, i % 2000 AS c, DATE '1992-01-01' + (i % 2400)::INTEGER AS od, "
                    "(i % 101)::DECIMAL(12, 2) AS v FROM range(400000) r(i)");
  Must(connection_, "CREATE TABLE natl AS SELECT i AS c, i % 25 AS nation FROM range(2000) r(i)");
  const std::map<std::string, TestTable> tables = {{"ords", {true, "k"}}, {"natl", {true, "c"}}};
  for (const std::string part : {"year(o.od)", "extract(year FROM o.od)", "date_trunc('year', o.od)", "date_part('quarter', o.od)"}) {
    const std::string sql = "SELECT nation, y, sum(v) FROM (SELECT n.nation, " + part + " AS y, o.v FROM ords o JOIN natl n ON o.c = n.c) "
                            "GROUP BY nation, y";
    Sketch("ords", "c");
    Sketch("natl", "c");
    Sketch("natl", "nation");
    auto plan = Plan(sql, 3, tables);
    EXPECT_NE(plan.Explain().find("(at most "), std::string::npos) << part << "\n" << plan.Explain();
    EXPECT_EQ(plan.Explain().find("columns with no distinct count"), std::string::npos) << part << "\n" << plan.Explain();
    EXPECT_EQ(What(plan).rfind("partial AGGREGATE", 0), 0u) << part << "\n" << plan.Explain();
    // Each node's partial groups: no more than the nations' and parts' combinations (the hedge
    // with DuckDB's guess sent tens of thousands).
    EXPECT_LT(plan.stages.at(0).rows, 1000) << part << "\n" << plan.Explain();
    EXPECT_EQ(Wrong(sql, plan), "");
    sketches_.clear();
  }
  EXPECT_EQ(DatePartValues("year", false, 8035, 8035 + 2399), 7);    // 1992-01-01 .. 1998-07-27
  EXPECT_EQ(DatePartValues("quarter", false, 8035, 8035 + 2399), 4);
  EXPECT_EQ(DatePartValues("month", true, 8035, 8035 + 2399), 79);
  EXPECT_EQ(DatePartValues("month", false, 8035, 8035 + 40), 2);
}

// The same year where the scan keeps no min/max statistics (DuckLake keeps none for a catalog
// attached at a snapshot, as TPC-H Q9 at SF1000 was): its column is sketched with the join keys,
// and its distinct dates bound the years. A month has its own domain and needs no sketch.
TEST_F(Placement, ADatePartWithoutStatisticsIsBoundedByItsColumnsDistinctValues) {
  Must(connection_, "CREATE TABLE ords AS SELECT i AS k, i % 2000 AS c, DATE '1992-01-01' + (i % 2400)::INTEGER AS od, "
                    "(i % 101)::DECIMAL(12, 2) AS v FROM range(400000) r(i)");
  Must(connection_, "CREATE TABLE natl AS SELECT i AS c, i % 25 AS nation FROM range(2000) r(i)");
  const std::map<std::string, TestTable> tables = {{"ords", {true, "k"}}, {"natl", {true, "c"}}};
  const auto asked = [&](const std::string& sql) {
    std::set<std::string> out;
    InTransaction(*connection_.context, [&] {
      auto optimized = Optimize(*connection_.context, sql);
      for (const auto& origin : EstimateColumns(*optimized.root)) out.insert(origin.get->GetTable()->name.GetIdentifierName() + "." + origin.column);
    });
    return out;
  };
  const std::string by_year = "SELECT nation, y, sum(v) FROM (SELECT n.nation, year(o.od) AS y, o.v FROM ords o JOIN natl n ON o.c = n.c) GROUP BY nation, y";
  const std::string by_month = "SELECT nation, m, sum(v) FROM (SELECT n.nation, month(o.od) AS m, o.v FROM ords o JOIN natl n ON o.c = n.c) GROUP BY nation, m";
  EXPECT_EQ(asked(by_year).count("ords.od"), 1u);
  EXPECT_EQ(asked(by_month).count("ords.od"), 0u);
  no_date_ranges_ = true;
  Sketch("ords", "c");
  Sketch("natl", "c");
  Sketch("natl", "nation");
  Sketch("ords", "od", false);
  auto plan = Plan(by_year, 3, tables);
  EXPECT_NE(plan.Explain().find("(at most 2400, its columns' distinct values)"), std::string::npos) << plan.Explain();
  EXPECT_EQ(plan.Explain().find("columns with no distinct count"), std::string::npos) << plan.Explain();
  EXPECT_EQ(What(plan).rfind("partial AGGREGATE", 0), 0u) << plan.Explain();
  EXPECT_EQ(Wrong(by_year, plan), "");
  no_date_ranges_ = false;
  sketches_.clear();
}

// A group key computed from a column whose distinct count is known (an expression of it): no
// more values than the column has, so its groups are counted rather than taken to be one per row.
TEST_F(Placement, AComputedGroupKeyIsBoundedByItsColumnsDistinctValues) {
  Must(connection_, "CREATE TABLE ords AS SELECT i AS k, i % 2000 AS c, (i % 101)::DECIMAL(12, 2) AS v FROM range(400000) r(i)");
  Must(connection_, "CREATE TABLE natl AS SELECT i AS c, i % 25 AS nation, 'n' || (i % 25) AS label FROM range(2000) r(i)");
  const std::map<std::string, TestTable> tables = {{"ords", {true, "k"}}, {"natl", {true, "c"}}};
  const std::string sql = "SELECT nation, l, sum(v) FROM (SELECT n.nation, upper(n.label) || '!' AS l, o.v FROM ords o JOIN natl n ON o.c = n.c) "
                          "GROUP BY nation, l";
  Sketch("ords", "c");
  Sketch("natl", "c");
  Sketch("natl", "nation");
  Sketch("natl", "label", false);
  auto plan = Plan(sql, 3, tables);
  EXPECT_NE(plan.Explain().find("(at most 25, its columns' distinct values)"), std::string::npos) << plan.Explain();
  EXPECT_EQ(What(plan).rfind("partial AGGREGATE", 0), 0u) << plan.Explain();
  EXPECT_EQ(Wrong(sql, plan), "");
  sketches_.clear();
}

// A long IN list is a MARK join of the scan with its constants and a FILTER on the mark: part
// of the scan's filters, read with them at plan time. TPC-H Q16's part (p_size IN 8 sizes, with
// brand and type) was read without it: 1,855,696 rows at SF10 for 296,824.
TEST_F(Placement, AnInListIsReadWithItsScansFilters) {
  Must(connection_, "DROP TABLE customer");
  Must(connection_, "CALL dbgen(sf=0.01)");
  const std::string sql =
      "SELECT p_brand, p_type, p_size, count(DISTINCT ps_suppkey) AS supplier_cnt FROM partsupp, part WHERE p_partkey = ps_partkey "
      "AND p_brand <> 'Brand#45' AND p_type NOT LIKE 'MEDIUM POLISHED%' AND p_size IN (49, 14, 23, 45, 19, 3, 36, 9) "
      "GROUP BY p_brand, p_type, p_size";
  const auto parts = connection_.Query("SELECT count(*) FROM part WHERE p_brand <> 'Brand#45' AND p_type NOT LIKE 'MEDIUM POLISHED%' "
                                       "AND p_size IN (49, 14, 23, 45, 19, 3, 36, 9)")
                         ->Fetch()
                         ->GetValue(0, 0)
                         .GetValue<int64_t>();
  Sketch("partsupp", "ps_partkey");
  Sketch("part", "p_partkey");
  ReadFiltered(sql);
  auto plan = Plan(sql, 3, {{"partsupp", {true, "ps_partkey"}}, {"part", {true, "p_partkey"}}});
  const std::string explain = plan.Explain();
  EXPECT_NE(explain.find("filtered part: " + std::to_string(parts) + " rows (read at plan time"), std::string::npos)
      << parts << " parts\n" << explain;
  EXPECT_EQ(Wrong(sql, plan), "");
  sketches_.clear();
  filtered_.clear();
}

// The groups of correlated columns are far fewer than the product of their distinct values: TPC-H
// Q16 groups the parts it keeps by brand, type and size (25 x 150 x 50 = 187,500 combinations,
// 27,840 groups at SF10), so every group was taken for its own and the aggregate was hashed
// and gathered whole. The filtered side read at plan time reads the combinations too, and
// they bound the groups.
TEST_F(Placement, GroupsAreBoundedByTheCombinationsReadWithAFilteredSide) {
  Must(connection_, "DROP TABLE customer");
  Must(connection_, "CALL dbgen(sf=0.01)");
  const std::string sql =
      "SELECT p_brand, p_type, p_size, count(DISTINCT ps_suppkey) AS supplier_cnt FROM partsupp, part WHERE p_partkey = ps_partkey "
      "AND p_brand <> 'Brand#45' AND p_type NOT LIKE 'MEDIUM POLISHED%' AND p_size IN (49, 14, 23, 45, 19, 3, 36, 9) "
      "GROUP BY p_brand, p_type, p_size";
  const auto groups = connection_.Query("SELECT count(*) FROM (" + sql + ")")->Fetch()->GetValue(0, 0).GetValue<int64_t>();
  Sketch("partsupp", "ps_partkey");
  Sketch("part", "p_partkey");
  Sketch("part", "p_brand", false);
  Sketch("part", "p_type", false);
  Sketch("part", "p_size");
  Sketch("partsupp", "ps_suppkey");
  // Over native tables DuckDB compresses the brand on its way to the aggregates (statistics a lake
  // does not give it), which hides where the brand comes from.
  Must(connection_, "SET disabled_optimizers = 'compressed_materialization'");
  ReadFiltered(sql);
  auto plan = Plan(sql, 3, {{"partsupp", {true, "ps_partkey"}}, {"part", {true, "p_partkey"}}});
  const std::string explain = plan.Explain();
  const std::regex about("group by [^\n]*: about ([0-9]+) groups of ([0-9]+) rows");
  // The last aggregate's: the statement's groups (the first counts distinct suppliers in them).
  std::optional<double> last;
  for (auto it = std::sregex_iterator(explain.begin(), explain.end(), about); it != std::sregex_iterator(); ++it) last = std::stod((*it)[1]);
  ASSERT_TRUE(last) << explain;
  const double estimated = *last;
  // Within the sketch's error of the real groups (the combinations of the parts kept, each with
  // a partsupp row); the product, capped by the join's rows, said every row is a group.
  EXPECT_GT(estimated, groups * 0.9) << groups << " groups\n" << explain;
  EXPECT_LT(estimated, groups * 1.1) << groups << " groups\n" << explain;
  EXPECT_EQ(Wrong(sql, plan), "");
  Must(connection_, "RESET disabled_optimizers");
  sketches_.clear();
  filtered_.clear();
  combined_.clear();
}

// DuckDB on the nodes orders a stage's joins from its own estimates; an exchange input's rows
// are ours. A small side DuckDB takes for far more rows than it has (a filter it guesses at a
// fifth: 400 customers named *17 for 20) is made an input where that costs a stage more, though
// reading it whole in every task costs less, and the other side's work is far more: TPC-H
// Q21's suppliers of one nation, joined last on the nodes when computed there.
TEST_F(Placement, ASideDuckDBMisjudgesIsSentAsAnInputWithOurRowCount) {
  const std::string sql = "SELECT f.g, count(*), sum(f.v) FROM fact f JOIN customer c ON f.c = c.c WHERE c.cname LIKE '%17' GROUP BY f.g";
  const std::map<std::string, TestTable> tables = {{"fact", {true, "k"}}, {"customer", {true}}};
  cost_ = Scaled(4000);  // fact as if 160M rows: a stage's fixed cost is little next to its work
  Sketch("fact", "c");
  Sketch("customer", "c");
  ReadFiltered(sql);
  auto plan = Plan(sql, 3, tables);
  const std::string explain = plan.Explain();
  // The customers named *17: 20, to DuckDB a guessed share of 2,000.
  const std::regex read("estimate: filtered customer: ([0-9]+) rows \\(read at plan time; the optimizer said ([0-9]+)\\)");
  std::smatch found;
  ASSERT_TRUE(std::regex_search(explain, found, read)) << explain;
  const std::string ours = found[1];
  ASSERT_GE(std::stod(found[2]), 4 * std::stod(ours)) << explain;
  // Sent to the tasks as an input with that count, not computed by each.
  const std::regex sent("stage 0: [^\\n]*-> broadcast, about ([0-9]+) rows");
  ASSERT_TRUE(std::regex_search(explain, found, sent)) << explain;
  EXPECT_EQ(found[1], ours) << explain;
  EXPECT_EQ(Wrong(sql, plan), "");
  sketches_.clear();
  filtered_.clear();
}

// A side made an input for DuckDB's sake keeps its other placements, dearer: where nothing can
// take an input above it (the kept side of a semi join whose other side is shared out), the
// statement is still placed. TPC-H Q20 at SF10 was refused: "no placement for PROJECTION".
TEST_F(Placement, ASideSentForDuckDBsSakeStillPlacesWhereNoInputFits) {
  const std::string sql = "SELECT c.segment, count(*) FROM customer c WHERE c.cname LIKE '%17' AND EXISTS "
                          "(SELECT 1 FROM fact f WHERE f.c = c.c AND f.g = 2) GROUP BY c.segment";
  const std::map<std::string, TestTable> tables = {{"fact", {true, "k"}}, {"customer", {true}}};
  cost_ = Scaled(4000);
  Sketch("fact", "c");
  Sketch("customer", "c");
  ReadFiltered(sql);
  StagePlan plan;
  ASSERT_NO_THROW(plan = Plan(sql, 3, tables, {"replicated"})) << sql;
  EXPECT_NE(plan.Explain().find("filtered customer: 20 rows"), std::string::npos) << plan.Explain();
  EXPECT_EQ(Wrong(sql, plan), "");
  sketches_.clear();
  filtered_.clear();
}

// A scan tests its pushed-down filters on every row it reads: an OR of comparisons (TPC-H Q19's
// brands and containers, derived from its OR of three conjunctions) costs each row read a test
// per comparison, not nothing (SF10, one node of 2 threads: part's 2M rows with Q19's filters
// 29 ms, 14.7 ms written as IN lists, 10 ms for the columns alone). Planned twice with `row` a
// little dearer, the cost moves by the rows priced at it: parts' 4,000 rows read, tested on
// six comparisons (three brands; three lists of containers), and the few the plan's operators see.
TEST_F(Placement, AScansOrFiltersAreTestedOnEveryRowItReads) {
  Must(connection_, "CREATE TABLE parts AS SELECT i AS pk, 'Brand#' || (i % 25) AS brand, "
                    "(['SM CASE', 'SM BOX', 'SM PACK', 'SM PKG', 'MED BAG', 'MED BOX', 'MED PKG', 'MED PACK', 'LG CASE', 'LG BOX', "
                    "'LG PACK', 'LG PKG', 'JUMBO BAG', 'JUMBO BOX', 'WRAP CASE', 'WRAP BOX'])[i % 16 + 1] AS container, i % 50 + 1 AS size "
                    "FROM range(4000) r(i)");
  const std::map<std::string, TestTable> tables = {{"parts", {true, "pk"}}};
  const std::string sql =
      "SELECT count(*), max(pk) FROM parts WHERE "
      "(brand = 'Brand#12' AND container IN ('SM CASE', 'SM BOX', 'SM PACK', 'SM PKG') AND size BETWEEN 1 AND 5) OR "
      "(brand = 'Brand#23' AND container IN ('MED BAG', 'MED BOX', 'MED PKG', 'MED PACK') AND size BETWEEN 1 AND 10) OR "
      "(brand = 'Brand#4' AND container IN ('LG CASE', 'LG BOX', 'LG PACK', 'LG PKG') AND size BETWEEN 1 AND 15)";
  const CostModel before = cost_;
  cost_.threads = 1;
  const double nudge = 1e-9;
  auto plain = Plan(sql, 1, tables);
  cost_.row += nudge;
  auto dearer = Plan(sql, 1, tables);
  cost_ = before;
  ASSERT_EQ(plain.Explain(), dearer.Explain());
  const double priced = (dearer.cost - plain.cost) / nudge;
  EXPECT_GE(priced, 6 * 4000) << plain.Explain();
  EXPECT_LT(priced, 8 * 4000) << plain.Explain();
  EXPECT_EQ(Wrong(sql, plain), "");
}

// Text is counted at its width from the scan's statistics (about two thirds of its longest
// value), not a fixed 24 bytes: a table of long notes (300 characters) stays where it is, and the
// narrow side goes to it (TPC-H Q10's customer comments and addresses).
TEST_F(Placement, WideTextIsCountedAtItsWidth) {
  Must(connection_, "CREATE TABLE notes AS SELECT i AS n, i % 7 AS kind, repeat('note ' || i, 60) AS body FROM range(30000) r(i)");
  const std::map<std::string, TestTable> tables = {{"fact", {true, "k"}}, {"notes", {true, "kind"}}};
  const std::string sql = "SELECT n.kind, count(*), sum(f.v), max(length(n.body)) FROM fact f JOIN notes n ON f.c = n.n GROUP BY n.kind";
  auto plan = Plan(sql, 3, tables, {"replicated", "single-scan"});
  EXPECT_EQ(plan.Explain().find("about 30000 rows"), std::string::npos) << "the notes moved\n" << plan.Explain();
  EXPECT_EQ(Wrong(sql, plan), "");
}

// A join that gives at most a row for each row of one side follows that side's change only: a
// NOT IN over a few customers (counted at plan time: 20 of 2,000, the optimizer guessed a fifth)
// is not scaled down by the customers' ratio (TPC-H Q16: 324,050 partsupp rows taken for 907;
// there are 1,186,602). The MARK join keeps fact's 40,000; the FILTER on its mark above keeps
// at least DuckDB's guess of a fifth (8,000), where the customers' ratio made it 400. (Two digests
// a row make its rows worth reading on the nodes: k and v alone, now known to be 39,600 rows, are
// cheapest read where asked.)
TEST_F(Placement, ANotInOverFewRowsKeepsItsSidesRows) {
  const std::string sql = "SELECT k, md5(md5(s)) FROM fact WHERE c NOT IN (SELECT c FROM customer WHERE cname LIKE '%17')";
  Sketch("fact", "c");
  Sketch("customer", "c");
  ReadFiltered(sql);
  auto plan = Plan(sql, 3, kHashed);
  std::smatch found;
  const std::string explain = plan.Explain();
  ASSERT_TRUE(std::regex_search(explain, found, std::regex("-> gather, about (\\d+) rows"))) << explain;
  EXPECT_GE(std::stod(found[1]), 8000) << explain;
  EXPECT_EQ(Wrong(sql, plan), "");
  sketches_.clear();
  filtered_.clear();
}

// A FILTER on a MARK join's mark keeps the rows its keys say match (IN) or do not (NOT IN), not
// DuckDB's fifth: of fact's 40,000 rows, those of 20 of 2,000 customers (about 400) match, and
// about 39,600 pass a NOT IN over them. TPC-H Q16's NOT IN over 56 suppliers: 1,186,602 of
// 1,202,326 partsupp rows pass, where a fifth (240,465) underpriced its DISTINCT aggregate.
TEST_F(Placement, AFilterOnAMarkKeepsTheRowsItsKeysSay) {
  Sketch("fact", "c");
  Sketch("customer", "c");
  auto about = [&](const std::string& sql, const std::string& which) {
    ReadFiltered(sql);
    const std::string explain = Plan(sql, 3, kHashed).Explain();
    std::smatch found;
    EXPECT_TRUE(std::regex_search(explain, found, std::regex(which + " of the join above: about (\\d+) rows"))) << explain;
    return found.empty() ? 0.0 : std::stod(found[1]);
  };
  const double without = about("SELECT k, v FROM fact WHERE c NOT IN (SELECT c FROM customer WHERE cname LIKE '%17')", "rows without a match");
  EXPECT_NEAR(without, 39600, 400);
  sketches_.clear();
  filtered_.clear();
}

// A join's probe rows that find no match are priced as a filter's test (`row`), not a lookup
// (`probe_row`): fact's 40,000 rows probe customers filtered to 20 of 2,000 (counted at plan
// time), and about 400 match. Planned twice with probe_row a little dearer the second time (too
// little to change the shape), the cost moves by the rows priced as lookups; over every customer
// all 40,000 match, so the filtered join's share of that is about 1%, where every probe row a
// lookup made it 100%.
TEST_F(Placement, UnmatchedProbeRowsArePricedAsAFiltersTest) {
  // At the tables' own sizes: 20 customers' hash table stays in a core's cache (the fixture's
  // scaled model takes every table as a thousand times its rows).
  cost_ = Scaled(1);
  Sketch("fact", "c");
  Sketch("customer", "c");
  const double nudge = 1e-9;
  auto lookups = [&](const std::string& sql, bool filtered) {
    if (filtered) ReadFiltered(sql);
    const CostModel before = cost_;
    auto plain = Plan(sql, 3, kHashed);
    cost_.probe_row += nudge;
    auto dearer = Plan(sql, 3, kHashed);
    cost_ = before;
    EXPECT_EQ(plain.Explain(), dearer.Explain()) << "the nudge changed the shape";
    return (dearer.cost - plain.cost) / nudge;
  };
  const double filtered = lookups("SELECT k, v FROM fact JOIN customer USING (c) WHERE cname LIKE '%17'", true);
  const double every = lookups("SELECT k, v FROM fact JOIN customer USING (c)", false);
  ASSERT_GT(every, 0);
  EXPECT_LT(filtered / every, 0.05) << filtered << " of " << every;
  sketches_.clear();
  filtered_.clear();
  cost_ = Unfixed();
}

// ROLLUP over many rows and few groups (counted from distinct counts): each task aggregates its
// rows (DuckDB's own split of an aggregate over grouping sets, all groups below the sets), and
// only the states move.
TEST_F(Placement, GroupingSetsOverFewGroupsMoveStatesNotRows) {
  Must(connection_, "CREATE TABLE rolled AS SELECT i % 9 AS g, i % 5 AS d, (i % 1000)::DECIMAL(12, 2) AS v FROM range(2000000) r(i)");
  const std::map<std::string, TestTable> tables = {{"rolled", {true, "g"}}};
  const std::string sql = "SELECT g, d, GROUPING(g), sum(v), count(*) FROM rolled GROUP BY ROLLUP (g, d)";
  Sketch("rolled", "g");
  Sketch("rolled", "d");
  auto plan = Plan(sql, 3, tables);
  EXPECT_EQ(Count(Outputs(plan), "hash"), 0) << plan.Explain();
  EXPECT_NE(What(plan).find("partial AGGREGATE -> gather"), std::string::npos) << plan.Explain();
  EXPECT_EQ(Wrong(sql, plan), "");
  sketches_.clear();
}

// A statement too big to race is planned across the nodes, unless one node is estimated at well
// under the cluster plan's cost: TPC-DS Q67's shape (a ROLLUP over most of a large join's rows,
// ranked), whose rows the cluster plan gathers to the asking node. There they come through a
// one-thread source, and what they pass through before an operator holds them runs on that one
// thread, and each row goes into every grouping set's groups. At SF1000 on 8 nodes: 86 s on one
// node, 300 s with the rows gathered.
TEST_F(Placement, AStatementTooBigToRaceStaysOnOneNodeWhereThatIsClearlyCheaper) {
  Must(connection_, "CREATE TABLE sold AS SELECT i % 20000 AS item, i % 50 AS shop, i % 365 AS day, (i % 1000)::DECIMAL(12, 2) AS price "
                    "FROM range(400000) r(i)");
  Must(connection_, "CREATE TABLE goods AS SELECT i AS id, 'category ' || (i % 10) AS category, 'brand ' || (i % 700) AS brand, "
                    "'product name ' || i AS product FROM range(20000) r(i)");
  const std::map<std::string, TestTable> tables = {{"sold", {true, "item"}}, {"goods", {true}}};
  const std::string sql =
      "SELECT * FROM (SELECT category, brand, product, shop, day, sales, rank() OVER (PARTITION BY category ORDER BY sales DESC) AS rk "
      "FROM (SELECT category, brand, product, shop, day, sum(price) AS sales FROM sold JOIN goods ON item = id "
      "GROUP BY ROLLUP (category, brand, product, shop, day))) WHERE rk <= 10 "
      "ORDER BY category NULLS FIRST, brand NULLS FIRST, product NULLS FIRST, shop NULLS FIRST, day NULLS FIRST, sales, rk LIMIT 100";
  cost_.threads = 32;
  // Its groups are as many as its rows: their states would cost as much to gather as the rows.
  const std::set<std::string> no_partial = {"partial"};
  // Insisting on the cluster (hardcharger.distribution 'force'): a stage on the nodes.
  auto forced = Plan(sql, 8, tables, no_partial, true);
  EXPECT_NE(Outputs(forced), "1:result") << forced.Explain();
  // Too big to race: one node, estimated (as the plans execute: the gathered rows' work on the
  // gather's 8 threads, each row into each of the ROLLUP's 6 sets) at under half the cluster
  // plan's cost.
  one_node_margin_ = 2;
  auto plan = Plan(sql, 8, tables, no_partial, true);
  one_node_margin_ = 0;
  cost_ = Unfixed();
  EXPECT_EQ(Outputs(plan), "1:result") << plan.Explain();
  EXPECT_NE(plan.Explain().find("one node: estimated at"), std::string::npos) << plan.Explain();
}

// A window over partitions with a top-N above it: the rows go to the task of their partition,
// each task keeps its top rows, and only those are gathered.
TEST_F(Placement, AWindowUnderATopNIsHashedByItsPartitions) {
  const std::string sql = "SELECT c, k, v, row_number() OVER (PARTITION BY c ORDER BY v DESC, k) AS rn FROM fact "
                          "QUALIFY rn = 1 ORDER BY v DESC, c LIMIT 10";
  auto plan = Plan(sql, 3, kHashed);
  EXPECT_EQ(Outputs(plan), "hash,gather,1:result") << plan.Explain();
  EXPECT_NE(What(plan).find("partial TOP_N -> gather"), std::string::npos) << plan.Explain();
  EXPECT_EQ(Wrong(sql, plan, true), "");
}

// An aggregate of many groups in two phases: each task aggregates its rows into states, the
// states go to the task of their groups, each task finishes its groups.
TEST_F(Placement, ManyGroupsAreAggregatedInTwoPhases) {
  const std::string sql = "SELECT c, count(*), sum(v), avg(f), min(s) FROM fact GROUP BY c";
  Sketch("fact", "c");
  for (int tasks : {2, 3, 5}) {
    auto plan = Plan(sql, tasks, kHashed);
    EXPECT_EQ(What(plan).substr(0, std::min<size_t>(What(plan).size(), 30)), "partial AGGREGATE -> hash; PRO") << plan.Explain();
    EXPECT_EQ(Outputs(plan), "hash,gather,1:result") << plan.Explain();
    EXPECT_EQ(Wrong(sql, plan), "") << tasks;
  }
  sketches_.clear();
}

// Groups the optimizer only guesses (an expression's: it says a share of the rows): the plan
// is one whose cost stays bounded whether they are few or many. Every row hashed by the groups
// (narrow rows: about one pass more than the states, which may be as many) or the states hashed
// (wide rows over what may be few groups); never every state gathered to one node, nor every
// row aggregated on one node.
TEST_F(Placement, GuessedGroupsAreAggregatedOnTheTasks) {
  for (const std::string sql : {"SELECT k % 7 AS m, count(*), sum(v) AS total FROM fact GROUP BY m ORDER BY total DESC, m LIMIT 5",
                                "SELECT k % 19997 AS m, count(*), sum(v) AS total FROM fact GROUP BY m ORDER BY total DESC, m LIMIT 5"}) {
    auto plan = Plan(sql, 3, kHashed);
    EXPECT_EQ(Outputs(plan), "hash,gather,1:result") << sql << "\n" << plan.Explain();
    EXPECT_EQ(Wrong(sql, plan, true), "") << sql;
  }
}

// The stages on the tasks that group or join (hold groups or a hash table): what each is, and
// "JOIN" for one whose statement joins.
std::string HeldOnTheTasks(const StagePlan& plan) {
  std::string held;
  for (const auto& stage : plan.stages) {
    if (!stage.on_workers) continue;
    const bool joins = stage.task_sql.at(0).find(" JOIN ") != std::string::npos;
    if (joins || stage.what.find("AGGREGATE") != std::string::npos) held += (held.empty() ? "" : "; ") + stage.what + (joins ? " with a JOIN" : "");
  }
  return held;
}

// Memory: an aggregate's groups are held by the node that makes them. Where a task's node has too
// little memory for its share of them, and too little to write them to disk, they are made on
// the asking node, which has room: the rows are gathered, and nothing is grouped on the tasks.
TEST_F(Placement, GroupsThatDoNotFitTheTasksNodesAreMadeWhereTheyFit) {
  const std::string sql = "SELECT c, count(*), sum(v), avg(f), min(s) FROM fact GROUP BY c";
  Sketch("fact", "c");
  auto unweighed = Plan(sql, 3, kHashed);
  EXPECT_NE(HeldOnTheTasks(unweighed), "") << unweighed.Explain();
  EXPECT_EQ(unweighed.memory, "");
  // 2,000 groups of five values: tens of KiB a task, and more on one node.
  task_memory_ = 16 << 10;
  single_memory_ = 1 << 30;
  auto plan = Plan(sql, 3, kHashed);
  EXPECT_EQ(HeldOnTheTasks(plan), "") << plan.Explain();
  EXPECT_EQ(plan.memory, "") << plan.Explain();
  EXPECT_EQ(Wrong(sql, plan), "");
  // Under a caller that insists on the tasks too: they read and send, the asking node groups.
  auto across = Plan(sql, 3, kHashed, {}, true);
  EXPECT_EQ(HeldOnTheTasks(across), "") << across.Explain();
  EXPECT_TRUE(across.stages[0].on_workers) << across.Explain();
  EXPECT_EQ(Wrong(sql, across), "");
  // Memory that holds a task's share: grouped on the tasks as before.
  task_memory_ = 1 << 30;
  auto fits = Plan(sql, 3, kHashed);
  EXPECT_EQ(Outputs(fits), Outputs(unweighed)) << fits.Explain();
  EXPECT_EQ(fits.memory, "");
  sketches_.clear();
}

// Where no node can hold them, the plan is still made (the statement runs as it would on one
// node), and says so.
TEST_F(Placement, GroupsThatFitNowhereArePlacedAndSaidNotToFit) {
  const std::string sql = "SELECT c, count(*), sum(v), avg(f), min(s) FROM fact GROUP BY c";
  Sketch("fact", "c");
  task_memory_ = 16 << 10;
  single_memory_ = 16 << 10;
  auto plan = Plan(sql, 3, kHashed);
  EXPECT_NE(plan.memory.find("do not fit a node that has too little memory to write them to disk"), std::string::npos) << plan.Explain();
  EXPECT_NE(plan.Explain().find("memory: "), std::string::npos) << plan.Explain();
  EXPECT_EQ(Wrong(sql, plan), "");
  sketches_.clear();
}

// Nodes with memory enough to write to disk what is over it: that costs time, by the bytes
// over, so the groups are made where the least is over (a share on each task, not all of them
// on one node), and the plan says what it counted.
TEST_F(Placement, GroupsOverANodesMemoryAreCostedAsWrittenToDisk) {
  const std::string sql = "SELECT c, count(*), sum(v), avg(f), min(s) FROM fact GROUP BY c";
  Sketch("fact", "c");
  auto unweighed = Plan(sql, 3, kHashed);
  cost_.spill_floor_bytes = 0;
  task_memory_ = 16 << 10;
  single_memory_ = 16 << 10;
  auto plan = Plan(sql, 3, kHashed);
  EXPECT_EQ(Outputs(plan), "hash,gather,1:result") << plan.Explain();
  EXPECT_NE(plan.memory.find("costed as written to disk and read back"), std::string::npos) << plan.Explain();
  EXPECT_GT(plan.cost, unweighed.cost);
  EXPECT_LT(plan.cost, unweighed.cost + 1);
  EXPECT_EQ(Wrong(sql, plan), "");
  sketches_.clear();
}

// A join's hash table is held where its build side's rows are: every task has all of a table
// each reads whole, and a share of one hashed by the join's key. With too little memory on the
// tasks' nodes for the table, the join is made on the asking node.
TEST_F(Placement, AJoinsHashTableThatDoesNotFitTheTasksNodesIsBuiltWhereItFits) {
  const std::string sql = "SELECT f.g, count(*), sum(f.v) FROM fact f JOIN customer c ON f.c = c.c WHERE c.segment <> 9 GROUP BY f.g";
  const std::map<std::string, TestTable> tables = {{"fact", {true, "k"}}, {"customer", {true}}};
  auto unweighed = Plan(sql, 3, tables);
  EXPECT_NE(HeldOnTheTasks(unweighed).find("JOIN"), std::string::npos) << unweighed.Explain();
  task_memory_ = 4 << 10;
  single_memory_ = 1 << 30;
  auto plan = Plan(sql, 3, tables);
  EXPECT_EQ(HeldOnTheTasks(plan).find("JOIN"), std::string::npos) << plan.Explain();
  EXPECT_EQ(plan.memory, "") << plan.Explain();
  EXPECT_EQ(Wrong(sql, plan), "");
}

// The tables the stages that run on the asking node read themselves.
std::string ReadOnTheAskingNode(const StagePlan& plan) {
  std::string tables;
  for (const auto& stage : plan.stages) {
    if (stage.on_workers) continue;
    for (const std::string table : {"fact", "customer", "dim"}) {
      if (stage.task_sql.at(0).find("main." + table) != std::string::npos && tables.find(table) == std::string::npos) tables += table + " ";
    }
  }
  return tables;
}

// A subquery that compares each row with an aggregate of its key's rows: DuckDB works the outer
// rows out once, as a materialized CTE, and reads it twice (the rows, and their distinct keys
// for the subquery). What reads a CTE runs where its rows are, so the subquery's scan of the
// whole table is on the asking node. With a copy of the CTE's plan for each reader nothing is.
TEST_F(Placement, WithACopyOfACtesPlanForEachReaderTheirScansRunOnTheTasks) {
  const std::string sql = "SELECT sum(f.v), count(*) FROM fact f JOIN customer cu ON f.c = cu.c WHERE cu.segment = 1 "
                          "AND f.v < (SELECT 0.9 * avg(f2.v) FROM fact f2 WHERE f2.c = f.c)";
  auto once = Plan(sql, 4, kHashed);
  ASSERT_EQ(ctes_.size(), 1U) << once.Explain();
  EXPECT_EQ(ctes_[0].readers, 2U);
  EXPECT_EQ(ReadOnTheAskingNode(once), "fact ") << once.Explain();
  EXPECT_EQ(Wrong(sql, once), "");
  copies_ = true;
  auto copied = Plan(sql, 4, kHashed);
  ASSERT_EQ(ctes_.size(), 1U) << copied.Explain();
  EXPECT_EQ(ReadOnTheAskingNode(copied), "") << copied.Explain();
  EXPECT_LT(copied.cost, once.cost) << copied.Explain() << once.Explain();
  EXPECT_EQ(Wrong(sql, copied), "");
  // Over two tasks the CTE reads more than the subquery does (fact and customer against fact),
  // so rows alone would leave it worked out once; costed, the copies are cheaper there too.
  copies_ = false;
  auto once_on_two = Plan(sql, 2, kHashed);
  ASSERT_EQ(ctes_.size(), 1U) << once_on_two.Explain();
  EXPECT_EQ(ReadOnTheAskingNode(once_on_two), "fact ") << once_on_two.Explain();
  copies_ = true;
  auto copied_on_two = Plan(sql, 2, kHashed);
  ASSERT_EQ(ctes_.size(), 1U) << copied_on_two.Explain();
  EXPECT_EQ(ReadOnTheAskingNode(copied_on_two), "") << copied_on_two.Explain();
  EXPECT_LT(copied_on_two.cost, once_on_two.cost) << copied_on_two.Explain() << once_on_two.Explain();
  EXPECT_EQ(Wrong(sql, copied_on_two), "");
  // The same over tasks of one: nothing to gain, nothing changed.
  Plan(sql, 1, kHashed);
  EXPECT_TRUE(ctes_.empty());
}

// A plan to be kept only if it is cheaper than another (a CTE's copies against the CTE worked out
// once) is costed, and its stages are written only when it is cheaper: one that is not costs the
// planner no stage SQL, and the plan it had stands as it was.
TEST_F(Placement, APlanThatCostsNoLessThanTheCostToBeatIsCostedAndNotWritten) {
  const std::string sql = "SELECT sum(f.v), count(*) FROM fact f JOIN customer cu ON f.c = cu.c WHERE cu.segment = 1 "
                          "AND f.v < (SELECT 0.9 * avg(f2.v) FROM fact f2 WHERE f2.c = f.c)";
  copies_ = true;
  inputs_written_ = 0;
  const auto copied = Plan(sql, 4, kHashed);
  ASSERT_FALSE(copied.unwritten);
  ASSERT_GT(copied.stages.size(), 1U) << copied.Explain();
  ASSERT_GT(inputs_written_, 0);
  // Not under it (equal): its cost alone.
  cost_to_beat_ = copied.cost;
  inputs_written_ = 0;
  const auto beaten = Plan(sql, 4, kHashed);
  EXPECT_TRUE(beaten.unwritten);
  EXPECT_TRUE(beaten.stages.empty()) << beaten.Explain();
  EXPECT_DOUBLE_EQ(beaten.cost, copied.cost);
  EXPECT_EQ(inputs_written_, 0);
  // Under it: the very plan made without one.
  cost_to_beat_ = copied.cost * 1.01;
  const auto beating = Plan(sql, 4, kHashed);
  EXPECT_FALSE(beating.unwritten);
  EXPECT_DOUBLE_EQ(beating.cost, copied.cost);
  EXPECT_EQ(beating.Explain(), copied.Explain());
  EXPECT_EQ(Wrong(sql, beating), "");
}

// The copies are a candidate where the readers' own scans outweigh reading the CTE's again, and
// never where the engine itself would not copy.
TEST_F(Placement, ACteIsCopiedOnlyWhereItMayBeAndItsReadersHaveScansOfTheirOwn) {
  copies_ = true;
  const std::string body = "SELECT c, sum(v) AS total FROM fact GROUP BY c";
  const std::string readers = " SELECT a.c, a.total, f.k FROM x a JOIN fact f ON f.c = a.c JOIN x b ON b.c = f.c + 1 WHERE b.total > 100";
  // Read twice beside a scan as large as its own: copied, and the rows are the statement's.
  const std::string plain = "WITH x AS (" + body + ")" + readers;
  auto plan = Plan(plain, 4, kHashed);
  ASSERT_EQ(ctes_.size(), 1U) << plan.Explain();
  EXPECT_EQ(ctes_[0].name, "x");
  EXPECT_EQ(Wrong(plain, plan), "");
  // MATERIALIZED by the statement's own word.
  const std::string kept = "WITH x AS MATERIALIZED (" + body + ")" + readers;
  plan = Plan(kept, 4, kHashed);
  EXPECT_TRUE(ctes_.empty()) << plan.Explain();
  EXPECT_EQ(Wrong(kept, plan), "");
  // Rows that a second evaluation would not give again.
  const std::string random = "WITH x AS (SELECT c, sum(v) + random() AS total FROM fact GROUP BY c)" + readers;
  Plan(random, 4, kHashed);
  EXPECT_TRUE(ctes_.empty());
  // Readers with nothing of their own to scan: the CTE's rows are worked out once.
  const std::string alone = "WITH x AS (" + body + ") SELECT a.c, b.total FROM x a JOIN x b ON b.c = a.c + 1";
  plan = Plan(alone, 4, kHashed);
  EXPECT_TRUE(ctes_.empty()) << plan.Explain();
  EXPECT_EQ(Wrong(alone, plan), "");
  // Many readers of a CTE over the large table, beside one small scan: five more reads of fact
  // against three tasks' worth of dim.
  std::string many = "WITH x AS (" + body + ") SELECT count(*) FROM dim d";
  for (int i = 0; i < 6; ++i) many += " JOIN x x" + std::to_string(i) + " ON x" + std::to_string(i) + ".c = d.d + " + std::to_string(i);
  plan = Plan(many, 4, kHashed);
  EXPECT_TRUE(ctes_.empty()) << plan.Explain();
  EXPECT_EQ(Wrong(many, plan), "");
}

// Each reader's copy of a CTE carries DuckDB's estimates of the CTE's plan, as the reader that
// takes the plan itself does: a copy made through serialization has none, and every operator of
// it then read as 1000 rows (TPC-DS Q23 at SF1000: a copy's join of store_sales estimated at one
// row put its real rows on the asking node).
TEST_F(Placement, EveryCopyOfACteHasTheCtesEstimates) {
  const std::string sql = "WITH x AS (SELECT c, sum(v) AS total FROM fact GROUP BY c) SELECT a.c, a.total, f.k FROM x a "
                          "JOIN fact f ON f.c = a.c JOIN x b ON b.c = f.c + 1 WHERE b.total > 100";
  std::vector<std::vector<std::pair<int, int64_t>>> bodies;
  InTransaction(*connection_.context, [&] {
    auto optimized = Optimize(*connection_.context, sql);
    ASSERT_EQ(InlineCtes(optimized, 4, true).size(), 1U);
    std::function<void(const dd::LogicalOperator&, std::vector<std::pair<int, int64_t>>&)> estimates =
        [&](const dd::LogicalOperator& op, std::vector<std::pair<int, int64_t>>& out) {
          out.emplace_back(static_cast<int>(op.type),
                           op.has_estimated_cardinality ? static_cast<int64_t>(op.estimated_cardinality) : -1);
          for (const auto& child : op.children) estimates(*child, out);
        };
    std::function<void(const dd::LogicalOperator&)> find = [&](const dd::LogicalOperator& op) {
      if (op.type == dd::LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
        bodies.emplace_back();
        estimates(op, bodies.back());
        return;
      }
      for (const auto& child : op.children) find(*child);
    };
    find(*optimized.root);
  });
  ASSERT_EQ(bodies.size(), 2U);
  EXPECT_EQ(bodies[0], bodies[1]);
  for (const auto& body : bodies) {
    for (const auto& [type, rows] : body) EXPECT_GE(rows, 0) << "operator type " << type << " has no estimate";
  }
}

}  // namespace
