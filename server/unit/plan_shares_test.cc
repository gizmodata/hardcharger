// Sharing a file-backed scan out by whole files (src/plan/shares.hpp), over real Parquet
// files: each task's SQL names its own files, and the stages give the statement's answer.
#include <gtest/gtest.h>

#include <duckdb.hpp>
#include <duckdb/main/client_context.hpp>
#include <algorithm>
#include <filesystem>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "plan/extract.hpp"
#include "plan/placement.hpp"
#include "plan/shares.hpp"
#include "plan_test_support.hpp"

namespace dd = duckdb;
using namespace hardcharger::plan;           // NOLINT
using namespace hardcharger::plan::testing;  // NOLINT

namespace {

class FileSharing : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = (std::filesystem::path(::testing::TempDir()) / ("hc_plan_shares_" + std::to_string(std::random_device{}()))).string();
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_ + "/fact");
    std::filesystem::create_directories(dir_ + "/dim");
    // Seven files of different sizes, one with a quote in its name.
    const std::vector<int> rows = {9000, 100, 4000, 2500, 50, 7000, 1200};
    int start = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
      const std::string name = i == 3 ? "it''s-3" : "part-" + std::to_string(i);
      Must(connection_, "COPY (SELECT i AS k, i % 40 AS d, (i * 13) % 1001 AS v FROM range(" + std::to_string(start) + ", " +
                            std::to_string(start + rows[i]) + ") r(i)) TO '" + dir_ + "/fact/" + name + ".parquet'");
      start += rows[i];
    }
    for (int i = 0; i < 2; ++i) {
      Must(connection_, "COPY (SELECT i AS d, 'dim' || i AS name FROM range(" + std::to_string(i * 20) + ", " + std::to_string(i * 20 + 20) +
                            ") r(i)) TO '" + dir_ + "/dim/d" + std::to_string(i) + ".parquet'");
    }
  }
  void TearDown() override { std::filesystem::remove_all(dir_); }

  StagePlan Plan(const std::string& sql, int tasks) {
    StagePlan plan;
    InTransaction(*connection_.context, [&] {
      auto optimized = Optimize(*connection_.context, sql);
      PlacementOptions options;
      options.tasks = tasks;
      options.off = {"single-scan"};
      options.scan = [&](dd::LogicalGet& get, int count) {
        ScanInfo info;
        if (auto files = BoundFiles(get)) {
          info.shared = true;
          info.split = FileShares(*files, count);
        }
        return info;
      };
      options.input_sql = [&](const InputRef& input, const std::vector<Stage>&) { return TestInputSql("s_", input); };
      plan = Place(*connection_.context, optimized, options);
    });
    return plan;
  }

  std::string Fact() const { return "read_parquet('" + dir_ + "/fact/*.parquet')"; }
  std::string Dim() const { return "read_parquet('" + dir_ + "/dim/*.parquet')"; }

  dd::DuckDB database_{nullptr};
  dd::Connection connection_{database_};
  std::string dir_;
};

TEST_F(FileSharing, EveryFileIsReadByExactlyOneTask) {
  const std::string sql = "SELECT k, v FROM " + Fact() + " WHERE v < 990";
  for (int tasks : {2, 3, 4, 9}) {
    auto plan = Plan(sql, tasks);
    ASSERT_EQ(Outputs(plan), "gather,1:result") << tasks;
    // What each task reads, by running its SQL's scan: no file twice, none missed.
    std::multiset<std::string> seen;
    for (int task = 0; task < tasks; ++task) {
      Must(connection_, "CREATE OR REPLACE TEMP TABLE one_task AS " + plan.stages[0].task_sql[task]);
      auto count = Query(connection_, "SELECT count(*) FROM one_task");
      ASSERT_TRUE(count.error.empty()) << count.error;
      seen.insert(count.rows[0]);
    }
    EXPECT_EQ(Difference(Query(connection_, sql), RunStages(connection_, plan, "s_"), false), "") << tasks;
    // Shares are balanced by size: with two tasks neither has under a third of the rows.
    if (tasks == 2) {
      for (const auto& rows : seen) EXPECT_GT(std::stoll(rows), 23850 * 990 / 1001 / 3) << rows;
    }
  }
}

TEST_F(FileSharing, AFileListedMoreThanOnceIsReadAsOftenByOneTask) {
  // A task has its files by name: the copies of a file listed twice or three times all go to one task.
  const std::string a = dir_ + "/fact/part-0.parquet", b = dir_ + "/fact/part-1.parquet", c = dir_ + "/fact/part-2.parquet";
  for (const std::string list : {"'" + a + "', '" + b + "', '" + a + "'", "'" + a + "', '" + a + "', '" + a + "', '" + b + "', '" + c + "', '" + b + "'"}) {
    const std::string sql = "SELECT count(*) AS n, sum(v) AS s FROM read_parquet([" + list + "])";
    for (int tasks : {2, 3}) {
      auto plan = Plan(sql, tasks);
      EXPECT_EQ(Difference(Query(connection_, sql), RunStages(connection_, plan, "s_"), false), "") << tasks << " tasks, " << list;
    }
  }
  // One file, however often: nothing to share out.
  EXPECT_FALSE(FileShares({{a, 10}, {a, 10}, {a, 10}}, 3).has_value());
}

TEST_F(FileSharing, FileListsKeepCollationEquivalentNamesOnSeparateTasks) {
  const auto split = FileShares({{"A", 1}, {"a", 1}, {"Á", 1}, {"á", 1}, {"à", 1}, {"À", 1}}, 3);
  ASSERT_TRUE(split);
  ASSERT_EQ(split->share.counts, (std::vector<size_t>{2, 2, 2}));
  std::string matches;
  for (const auto& predicate : split->predicates) {
    matches += (matches.empty() ? "" : " + ") + std::string("CASE WHEN ") + predicate + " THEN 1 ELSE 0 END";
  }
  for (const char* collation : {"binary", "nocase", "noaccent", "nocase.noaccent"}) {
    Must(connection_, std::string("SET default_collation='") + collation + "'");
    const auto wrong = Query(connection_,
                             "SELECT * FROM (VALUES (NULL), ('A'), ('a'), ('Á'), ('á'), ('à'), ('À'), ('ä'), ('a')) "
                             "t(filename) WHERE " +
                                 matches + " <> 1");
    ASSERT_TRUE(wrong.error.empty()) << wrong.error;
    EXPECT_TRUE(wrong.rows.empty()) << collation;
  }
}

TEST_F(FileSharing, CompactRangesCoverEveryFilenameOnceWithBinaryOrdering) {
  std::vector<ScanFile> files;
  for (int i = 0; i < 1200; ++i) {
    files.push_back({std::string(i % 2 ? "Z'" : "a'") + std::to_string(10000 + i), 10});
  }
  const auto split = FileShares(files, 3);
  ASSERT_TRUE(split);
  ASSERT_EQ(split->share.counts, (std::vector<size_t>{400, 400, 400}));
  Must(connection_, "SET default_collation='nocase'");
  std::string matches;
  for (const auto& predicate : split->predicates) {
    ASSERT_NE(predicate.find("COLLATE \"binary\""), std::string::npos);
    ASSERT_LT(predicate.size(), 140u);
    matches += (matches.empty() ? "" : " + ") + std::string("CASE WHEN ") + predicate + " THEN 1 ELSE 0 END";
  }
  // Both exact cut points, unlisted paths, repeated names and NULL.
  const auto rows = Query(connection_,
                          "SELECT * FROM (VALUES (NULL), (''), ('A'), ('Z''10801'), ('Z''10801'), "
                          "('a''10400'), ('zz')) t(filename) WHERE " +
                              matches + " <> 1");
  ASSERT_TRUE(rows.error.empty()) << rows.error;
  EXPECT_TRUE(rows.rows.empty());
  std::reverse(files.begin(), files.end());
  EXPECT_EQ(FileShares(files, 3)->predicates, split->predicates);
}

TEST(FileRanges, KeepGreedyAssignmentsIfPathRangesWouldBeSkewed) {
  std::vector<ScanFile> files;
  for (int i = 0; i < 1200; ++i) files.push_back({std::to_string(10000 + i), i == 599 || i == 600 ? 750 : 1});
  FileBalance balance;
  const auto split = FileShares(files, 3, &balance);
  ASSERT_TRUE(split);
  EXPECT_NE(split->predicates[1].find("filename COLLATE \"binary\" IN ("), std::string::npos);
  EXPECT_LT(balance.heaviest, 0.34);
}

TEST_F(FileSharing, AFileReadersPathsStayLiterals) {
  // Where a task's statement runs, the paths it reads are checked against the caller's rights, and
  // only a path written as a literal can be: a cast around one makes it a computed value.
  const std::string a = dir_ + "/fact/part-0.parquet", b = dir_ + "/fact/part-1.parquet";
  Must(connection_, "COPY (SELECT i AS k, i % 7 AS v FROM range(100) r(i)) TO '" + dir_ + "/one.csv' (FORMAT csv, DELIMITER '|')");
  Must(connection_, "COPY (SELECT i AS k, i % 7 AS v FROM range(100, 200) r(i)) TO '" + dir_ + "/two.csv' (FORMAT csv, DELIMITER '|')");
  const std::vector<std::pair<std::string, std::string>> sources = {
      {Fact(), "read_parquet('" + dir_ + "/fact/*.parquet')"},
      {"read_parquet(['" + a + "', '" + b + "'])", "read_parquet(list_value('" + a + "', '" + b + "'))"},
      {"read_parquet('" + dir_ + "/fact/*.parquet', union_by_name = true)", "read_parquet('" + dir_ + "/fact/*.parquet'"},
      {"read_csv(['" + dir_ + "/one.csv', '" + dir_ + "/two.csv'], delim = '|', header = true)", "read_csv(list_value('" + dir_ + "/one.csv', '" + dir_ + "/two.csv'),"},
  };
  for (const auto& [source, literal] : sources) {
    const std::string sql = "SELECT count(*) AS n, sum(v) AS s FROM " + source;
    auto plan = Plan(sql, 2);
    ASSERT_FALSE(plan.stages.empty()) << source;
    for (const auto& task : plan.stages[0].task_sql) {
      const std::string text = dd::StringUtil::Replace(task, "\"system\".main.", "");
      EXPECT_NE(text.find(literal), std::string::npos) << source << "\n" << task;
    }
    EXPECT_EQ(Difference(Query(connection_, sql), RunStages(connection_, plan, "s_"), false), "") << source;
  }
}

TEST_F(FileSharing, ATaskNamesOnlyItsOwnFiles) {
  auto plan = Plan("SELECT count(*) FROM " + Fact(), 3);
  ASSERT_EQ(plan.stages[0].task_sql.size(), 3u);
  int named = 0;
  for (int i = 0; i < 7; ++i) {
    const std::string file = i == 3 ? "it''s-3.parquet" : "part-" + std::to_string(i) + ".parquet";
    int tasks_naming = 0;
    for (int task = 1; task < 3; ++task) tasks_naming += plan.stages[0].task_sql[task].find(file) != std::string::npos;
    EXPECT_LE(tasks_naming, 1) << file;
    named += tasks_naming;
    // The first task names the others' files, to take everything else.
    EXPECT_EQ(plan.stages[0].task_sql[0].find(file) != std::string::npos, tasks_naming == 1) << file;
  }
  EXPECT_GE(named, 3);
  auto counted = RunStages(connection_, plan, "s_");
  EXPECT_EQ(counted.error, "");
  EXPECT_EQ(Query(connection_, "SELECT count(*) FROM " + Fact()).rows, counted.rows);
}

TEST_F(FileSharing, AggregatesAndJoinsOverSharedOutFilesGiveTheOneNodeAnswer) {
  const std::vector<std::string> statements = {
      "SELECT d, count(*), sum(v), min(k), max(k) FROM " + Fact() + " GROUP BY d",
      "SELECT name, count(*), avg(v) FROM " + Fact() + " f JOIN " + Dim() + " USING (d) WHERE k % 5 <> 0 GROUP BY name",
      "SELECT k, v FROM " + Fact() + " ORDER BY v DESC, k LIMIT 15",
      "SELECT filename LIKE '%part-0%' AS first, count(*) FROM " + Fact() + " GROUP BY ALL",
  };
  for (const auto& sql : statements) {
    for (int tasks : {2, 5}) {
      auto plan = Plan(sql, tasks);
      EXPECT_TRUE(plan.stages[0].on_workers) << sql;
      auto expected = Query(connection_, sql);
      ASSERT_FALSE(expected.rows.empty()) << sql << expected.error;
      EXPECT_EQ(Difference(std::move(expected), RunStages(connection_, plan, "s_"), false), "") << sql << "\n" << plan.Explain();
    }
  }
}

// One statement for every task, as a cluster sends it: each takes the share under its name.
TEST_F(FileSharing, OneStatementForAllTasksGivesEachItsShareByName) {
  const std::vector<std::string> names = {"node-a", "node-b", "it's-c"};
  const std::vector<std::string> statements = {
      "SELECT d, count(*), sum(v) FROM " + Fact() + " GROUP BY d",
      "SELECT name, count(*) FROM " + Fact() + " f JOIN " + Dim() + " USING (d) GROUP BY name",
      "SELECT k FROM " + Fact() + " WHERE v = 13",
      "SELECT count(*) FROM " + Fact(),
      // Sorted above its aggregate: the cheapest plan below the sort is not the one on the tasks.
      "SELECT d, count(*) AS n, sum(v) FROM " + Fact() + " WHERE v > 3 GROUP BY d ORDER BY n DESC, d",
  };
  for (const auto& sql : statements) {
    StagePlan plan;
    InTransaction(*connection_.context, [&] {
      auto optimized = Optimize(*connection_.context, sql);
      PlacementOptions options;
      options.tasks = 3;
      // As a cluster without an exchange between its nodes plans (cluster_placement.cc): no
      // stage reads another task's partition, and the caller insists on the nodes.
      options.off = {"hash", "broadcast"};
      options.across = true;
      options.task_names = names;
      options.task_name_sql = "getvariable('hc_task')";
      options.scan = [&](dd::LogicalGet& get, int count) {
        ScanInfo info;
        if (auto files = BoundFiles(get)) {
          info.shared = true;
          info.split = FileShares(*files, count);
        }
        return info;
      };
      options.input_sql = [&](const InputRef& input, const std::vector<Stage>&) { return TestInputSql("s_", input); };
      plan = Place(*connection_.context, optimized, options);
    });
    ASSERT_TRUE(plan.stages[0].on_workers) << sql << "\n" << plan.Explain();
    ASSERT_EQ(plan.stages[0].task_sql.size(), 1u) << sql;
    EXPECT_NE(plan.stages[0].task_sql[0].find("'it''s-c'"), std::string::npos) << plan.stages[0].task_sql[0];
    auto expected = Query(connection_, sql);
    ASSERT_FALSE(expected.rows.empty()) << sql;
    EXPECT_EQ(Difference(std::move(expected), RunStages(connection_, plan, "s_", &names), false), "") << sql;
    // A task of another name takes nothing: a node the plan did not count reads no rows twice.
    Must(connection_, "SET VARIABLE hc_task = 'node-z'");
    auto none = Query(connection_, "SELECT count(*) FROM (" + plan.stages[0].task_sql[0] + ")");
    if (sql.find("count(*)") == std::string::npos) EXPECT_EQ(none.rows, std::vector<std::string>{"0|"}) << none.error;
  }
}

// Files of `rows` keys each, one after the other from key 0.
std::vector<KeyBound> Clustered(const std::vector<int64_t>& rows) {
  std::vector<KeyBound> bounds;
  int64_t start = 0;
  for (int64_t count : rows) {
    bounds.push_back({start, start + count - 1, static_cast<double>(count), false, false});
    start += count;
  }
  return bounds;
}

TEST(KeyRanges, CutsFallWhereTheFilesWeightReachesEachTasksShare) {
  // Ten files of 100 keys: three tasks start at the files that begin past 1/3 and 2/3.
  const auto even = Clustered(std::vector<int64_t>(10, 100));
  auto cuts = RangeCuts(even, 3);
  ASSERT_TRUE(cuts.has_value());
  EXPECT_EQ(*cuts, (std::vector<int64_t>{400, 700}));
  // In any order of the listing.
  auto shuffled = even;
  std::reverse(shuffled.begin(), shuffled.end());
  EXPECT_EQ(RangeCuts(shuffled, 3), cuts);
  // Uneven files: a cut is always a file's first key.
  cuts = RangeCuts(Clustered({9000, 100, 4000, 2500, 50, 7000, 1200}), 4);
  ASSERT_TRUE(cuts.has_value());
  EXPECT_EQ(*cuts, (std::vector<int64_t>{9000, 13100, 22650}));
  // A file of NULL keys only has no range: it is the first task's, and no cut comes from it.
  auto with_nulls = even;
  with_nulls.push_back({0, 0, 50, true, true});
  EXPECT_EQ(RangeCuts(with_nulls, 3), (std::vector<int64_t>{400, 700}));
  // Split of a ScanSplit by them: every integer and NULL in exactly one range.
  const ScanSplit split = RangeShares("column0", "k", {400, 700}, 7);
  EXPECT_EQ(split.kind, Distribution::Kind::kRange);
  EXPECT_EQ(split.key, "k");
  EXPECT_EQ(split.family, 7);
  EXPECT_EQ(split.predicates, (std::vector<std::string>{"(column0 < 400 OR column0 IS NULL)", "column0 >= 400 AND column0 < 700",
                                                        "column0 >= 700"}));
}

TEST(KeyRanges, NoCutsWhereRangesWouldNotPay) {
  // Scattered: every file holds keys from the whole domain, so every task would open every file.
  std::vector<KeyBound> scattered;
  for (int i = 0; i < 12; ++i) scattered.push_back({i, 100000 + i, 1000, false, false});
  for (int tasks : {2, 3, 4, 8}) EXPECT_FALSE(RangeCuts(scattered, tasks).has_value()) << tasks;
  // Fewer files with keys than tasks; one task; no weight; bounds the wrong way round.
  EXPECT_FALSE(RangeCuts(Clustered({100, 100}), 3).has_value());
  EXPECT_FALSE(RangeCuts(Clustered({100, 100, 100}), 1).has_value());
  EXPECT_FALSE(RangeCuts({{0, 9, 0, false, false}, {10, 19, 0, false, false}}, 2).has_value());
  EXPECT_FALSE(RangeCuts({{9, 0, 10, false, false}, {10, 19, 10, false, false}}, 2).has_value());
  // One file with nearly everything: its task would read far more than its share.
  EXPECT_FALSE(RangeCuts(Clustered({10, 10, 10, 100000}), 4).has_value());
  // Every file starts at the same key: no cut tells them apart.
  EXPECT_FALSE(RangeCuts({{0, 10, 10, false, false}, {0, 20, 10, false, false}, {0, 30, 10, false, false}}, 2).has_value());
  // Files of NULL keys go to the first task: enough of them is more than its share.
  auto nulls = Clustered(std::vector<int64_t>(8, 100));
  for (int i = 0; i < 8; ++i) nulls.push_back({0, 0, 100, true, true});
  EXPECT_FALSE(RangeCuts(nulls, 4).has_value());
}

TEST(RowRanges, CutsFallWhereTheRowsOfAllTheFilesReachEachTasksShare) {
  // One file of thirty row groups of 100 rows, for three tasks.
  double heaviest = 0;
  auto cuts = RowCuts({std::vector<int64_t>(30, 100)}, 3, &heaviest);
  ASSERT_TRUE(cuts.has_value());
  EXPECT_EQ(*cuts, (std::vector<int64_t>{1000, 2000}));
  EXPECT_DOUBLE_EQ(heaviest, 1.0 / 3);
  // Row groups that do not start where a share ends: the cut moves to the nearest start.
  cuts = RowCuts({{700, 700, 700, 700, 200}}, 2);
  ASSERT_TRUE(cuts.has_value());
  EXPECT_EQ(*cuts, (std::vector<int64_t>{1400}));
  cuts = RowCuts({std::vector<int64_t>(5, 1000)}, 3, &heaviest);
  ASSERT_TRUE(cuts.has_value());
  EXPECT_EQ(*cuts, (std::vector<int64_t>{2000, 3000}));
  EXPECT_DOUBLE_EQ(heaviest, 0.4);  // whole row groups: two of the five for two of the tasks
  // Files of different lengths have the same cuts: where the rows before them, over both
  // files, are a share (1,500 of the long file and all 1,000 of the short one).
  cuts = RowCuts({std::vector<int64_t>(40, 100), std::vector<int64_t>(10, 100)}, 2);
  ASSERT_TRUE(cuts.has_value());
  EXPECT_EQ(*cuts, (std::vector<int64_t>{1500}));
  // A file with no rows beside one that can be cut changes nothing.
  EXPECT_EQ(RowCuts({{}, std::vector<int64_t>(30, 100), {0}}, 3), (std::vector<int64_t>{1000, 2000}));
  // The split by them: every row number in exactly one plain range.
  const ScanSplit split = RowShares("\"file_row_number\"", {1000, 2000});
  EXPECT_EQ(split.kind, Distribution::Kind::kArbitrary);
  EXPECT_EQ(split.predicates, (std::vector<std::string>{"\"file_row_number\" < 1000",
                                                        "\"file_row_number\" >= 1000 AND \"file_row_number\" < 2000",
                                                        "\"file_row_number\" >= 2000"}));
}

TEST(RowRanges, CountOnlyNonemptyGroupsIntersectingEachTasksRange) {
  // A cut at 200 is between groups in the first file and through a group
  // of the second. Only that group contributes to both tasks.
  std::vector<size_t> touched;
  double heaviest = 0;
  const auto cuts = RowCuts({{100, 100, 100, 100}, {50, 0, 100, 100, 100, 50}}, 2, &heaviest, &touched);
  ASSERT_TRUE(cuts.has_value());
  EXPECT_EQ(*cuts, (std::vector<int64_t>{200}));
  EXPECT_EQ(touched, (std::vector<size_t>{5, 5}));
  EXPECT_DOUBLE_EQ(heaviest, 450.0 / 800);
}

TEST(RowRanges, NoCutsWhereRowRangesWouldNotPay) {
  // One big row group: every task would read all of it.
  EXPECT_FALSE(RowCuts({{3000000}}, 3).has_value());
  // Two row groups for three tasks: the middle task would read both.
  EXPECT_FALSE(RowCuts({{1000, 1000}}, 3).has_value());
  // One task; no file; fewer rows than tasks; a count that is none.
  EXPECT_FALSE(RowCuts({std::vector<int64_t>(30, 100)}, 1).has_value());
  EXPECT_FALSE(RowCuts({}, 3).has_value());
  EXPECT_FALSE(RowCuts({{1, 1}}, 3).has_value());
  EXPECT_FALSE(RowCuts({{100, -1, 100}}, 2).has_value());
}

// Footers kept by their files' identities: what was put is given back, another identity (the
// same path with another size or time: a file rewritten in place) has nothing, and the store
// stays within its bytes by dropping what was used longest ago.
TEST(RowRanges, FootersAreKeptByFileIdentityWithinABound) {
  RowGroupCache cache(4096);
  EXPECT_FALSE(cache.Get("file\n/data/a.parquet\n1000\n17"));
  cache.Put("file\n/data/a.parquet\n1000\n17", {100, 100, 50});
  ASSERT_TRUE(cache.Get("file\n/data/a.parquet\n1000\n17"));
  EXPECT_EQ(*cache.Get("file\n/data/a.parquet\n1000\n17"), (std::vector<int64_t>{100, 100, 50}));
  EXPECT_FALSE(cache.Get("file\n/data/a.parquet\n1000\n18"));
  EXPECT_FALSE(cache.Get("file\n/data/a.parquet\n1001\n17"));
  // Put again under the same identity: replaced, not counted twice.
  const int64_t one = cache.Bytes();
  cache.Put("file\n/data/a.parquet\n1000\n17", {100, 100, 50});
  EXPECT_EQ(cache.Bytes(), one);
  EXPECT_EQ(cache.Entries(), 1u);
  // More than fits: the bound holds, the first one (read again in between) stays, the oldest go.
  for (int i = 0; i < 100; ++i) {
    cache.Put("lake\n/lake/f" + std::to_string(i) + ".parquet\n5", std::vector<int64_t>(8, 1000));
    ASSERT_TRUE(cache.Get("file\n/data/a.parquet\n1000\n17")) << i;
    ASSERT_LE(cache.Bytes(), 4096) << i;
  }
  EXPECT_LT(cache.Entries(), 30u);
  EXPECT_GT(cache.Entries(), 5u);
  EXPECT_FALSE(cache.Get("lake\n/lake/f0.parquet\n5"));
  EXPECT_TRUE(cache.Get("lake\n/lake/f99.parquet\n5"));
  // An entry bigger than the whole bound is not kept, and drops nothing.
  const auto entries = cache.Entries();
  cache.Put("lake\n/lake/huge.parquet\n5", std::vector<int64_t>(10000, 1));
  EXPECT_FALSE(cache.Get("lake\n/lake/huge.parquet\n5"));
  EXPECT_EQ(cache.Entries(), entries);
  cache.Clear();
  EXPECT_EQ(cache.Bytes(), 0);
  EXPECT_EQ(cache.Entries(), 0u);
}

TEST(RowRanges, WholeFilesSayHowEvenTheirSharesAre) {
  const std::string a = "a.parquet", b = "b.parquet", c = "c.parquet", d = "d.parquet";
  FileBalance balance;
  // Four files alike over two tasks: even. Over three: one task has two of them.
  ASSERT_TRUE(FileShares({{a, 10}, {b, 10}, {c, 10}, {d, 10}}, 2, &balance).has_value());
  EXPECT_DOUBLE_EQ(balance.heaviest, 0.5);
  EXPECT_EQ(balance.idle, 0);
  ASSERT_TRUE(FileShares({{a, 10}, {b, 10}, {c, 10}, {d, 10}}, 3, &balance).has_value());
  EXPECT_DOUBLE_EQ(balance.heaviest, 0.5);
  EXPECT_EQ(balance.idle, 0);
  // Two files over four tasks: two tasks have nothing.
  const auto split = FileShares({{a, 10}, {a, 10}, {b, 10}}, 4, &balance);
  ASSERT_TRUE(split.has_value());
  EXPECT_EQ(split->share.counts, (std::vector<size_t>{1, 1, 0, 0}));
  EXPECT_EQ(balance.idle, 2);
  // One file with nearly everything.
  ASSERT_TRUE(FileShares({{a, 970}, {b, 10}, {c, 10}, {d, 10}}, 3, &balance).has_value());
  EXPECT_DOUBLE_EQ(balance.heaviest, 0.97);
  EXPECT_EQ(balance.idle, 0);
}

TEST_F(FileSharing, FewBigFilesAreSharedOutByRowNumbers) {
  // Two files of many row groups and of different lengths: too few to give each of three or
  // four tasks a file. Every task reads its range of row numbers of both.
  std::filesystem::create_directories(dir_ + "/big");
  Must(connection_, "COPY (SELECT i AS k, i % 40 AS d, (i * 13) % 1001 AS v FROM range(120000) r(i)) TO '" + dir_ +
                        "/big/a.parquet' (ROW_GROUP_SIZE 4096)");
  Must(connection_, "COPY (SELECT i AS k, i % 40 AS d, (i * 13) % 1001 AS v FROM range(120000, 160000) r(i)) TO '" + dir_ +
                        "/big/b.parquet' (ROW_GROUP_SIZE 4096)");
  const std::string big = "read_parquet('" + dir_ + "/big/*.parquet')";
  // The files' row groups, as the planner asks for them.
  auto listed = Query(connection_, "SELECT string_agg(rows::VARCHAR, ',' ORDER BY row_group_id) FROM (SELECT DISTINCT file_name, row_group_id, "
                                   "row_group_num_rows AS rows FROM parquet_metadata('" + dir_ + "/big/*.parquet')) GROUP BY file_name ORDER BY file_name");
  ASSERT_TRUE(listed.error.empty()) << listed.error;
  ASSERT_EQ(listed.rows.size(), 2u);
  std::vector<std::vector<int64_t>> groups;
  for (const auto& row : listed.rows) {
    groups.emplace_back();
    for (const auto& count : dd::StringUtil::Split(row, ',')) groups.back().push_back(std::stoll(count));
  }
  ASSERT_GT(groups[0].size(), 8u);
  auto plan_by_rows = [&](const std::string& sql, int tasks) {
    StagePlan plan;
    InTransaction(*connection_.context, [&] {
      auto optimized = Optimize(*connection_.context, sql);
      PlacementOptions options;
      options.tasks = tasks;
      options.off = {"single-scan"};
      options.scan = [&](dd::LogicalGet& get, int count) {
        ScanInfo info;
        auto files = BoundFiles(get);
        if (!files) return info;
        info.shared = true;
        info.split = FileShares(*files, count);
        // (DuckDB's glob spells a Windows path with backslashes.)
        const std::string& first = (*files)[0].path;
        if (files->size() == 2 && (first.find("/big/") != std::string::npos || first.find("\\big\\") != std::string::npos)) {
          auto cuts = RowCuts(groups, count);
          if (!cuts) throw std::runtime_error("no row cuts");
          info.split = RowShares(ScanColumn(get, "file_row_number"), *cuts);
        }
        return info;
      };
      options.input_sql = [&](const InputRef& input, const std::vector<Stage>&) { return TestInputSql("s_", input); };
      plan = Place(*connection_.context, optimized, options);
    });
    return plan;
  };
  for (int tasks : {2, 3, 4}) {
    // Every row is read by exactly one task, and the tasks' shares are alike.
    const std::string rows = "SELECT k, v FROM " + big;
    auto plan = plan_by_rows(rows, tasks);
    ASSERT_EQ(Outputs(plan), "gather,1:result") << tasks;
    for (int task = 0; task < tasks; ++task) {
      EXPECT_NE(plan.stages[0].task_sql[task].find("file_row_number"), std::string::npos) << plan.stages[0].task_sql[task];
      auto count = Query(connection_, "SELECT count(*) FROM (" + plan.stages[0].task_sql[task] + ")");
      ASSERT_TRUE(count.error.empty()) << count.error;
      EXPECT_GT(std::stoll(count.rows[0]), 160000 / tasks / 2) << tasks << " tasks, task " << task;
      EXPECT_LT(std::stoll(count.rows[0]), 160000 / tasks * 2) << tasks << " tasks, task " << task;
    }
    EXPECT_EQ(Difference(Query(connection_, rows), RunStages(connection_, plan, "s_"), false), "") << tasks;
    // Under an aggregate, a filter of the statement's own, and a join with whole files.
    for (const std::string sql : {"SELECT d, count(*) AS n, sum(v) AS s, min(k) AS lo, max(k) AS hi FROM " + big + " GROUP BY d",
                                  "SELECT count(*) AS n, sum(k) AS s FROM " + big + " WHERE v < 100 AND k % 3 = 1",
                                  "SELECT m.name, count(*) AS n, sum(f.v) AS s FROM " + big + " f JOIN " + Dim() + " m ON m.d = f.d GROUP BY m.name"}) {
      EXPECT_EQ(Difference(Query(connection_, sql), RunStages(connection_, plan_by_rows(sql, tasks), "s_"), false), "") << tasks << " tasks: " << sql;
    }
  }
}

TEST(KeyRanges, AnotherSourcesCutsAreOnlyChecked) {
  const std::vector<int64_t> cuts = {400, 700};
  // Clustered alike, in files of another size: the same cuts fit.
  EXPECT_EQ(RangeCuts(Clustered(std::vector<int64_t>(40, 25)), 3, cuts), cuts);
  // Its keys all fall in the first range: one task would read it whole.
  EXPECT_FALSE(RangeCuts(Clustered(std::vector<int64_t>(8, 40)), 3, cuts).has_value());
  // Scattered over the key: every task opens every file.
  std::vector<KeyBound> scattered;
  for (int i = 0; i < 12; ++i) scattered.push_back({i, 990 + i, 100, false, false});
  EXPECT_FALSE(RangeCuts(scattered, 3, cuts).has_value());
  // Cuts for another number of tasks, out of order, or twice the same: refused.
  EXPECT_FALSE(RangeCuts(Clustered(std::vector<int64_t>(10, 100)), 4, cuts).has_value());
  EXPECT_FALSE(RangeCuts(Clustered(std::vector<int64_t>(10, 100)), 3, {700, 400}).has_value());
  EXPECT_FALSE(RangeCuts(Clustered(std::vector<int64_t>(10, 100)), 3, {400, 400}).has_value());
}

TEST_F(FileSharing, SourcesClusteredOnAKeyAreCutAlikeAndJoinedTaskByTask) {
  // A second source clustered on k like the fact files, in files of another size, with a
  // file of NULL keys; and a third whose files each hold keys from everywhere.
  std::filesystem::create_directories(dir_ + "/other");
  std::filesystem::create_directories(dir_ + "/scattered");
  for (int i = 0; i < 24; ++i) {
    Must(connection_, "COPY (SELECT i AS k, i % 7 AS w FROM range(" + std::to_string(i * 1000) + ", " + std::to_string((i + 1) * 1000) +
                          ") r(i)) TO '" + dir_ + "/other/o" + std::to_string(i) + ".parquet'");
  }
  Must(connection_, "COPY (SELECT NULL::BIGINT AS k, 3 AS w FROM range(10)) TO '" + dir_ + "/other/nulls.parquet'");
  for (int i = 0; i < 8; ++i) {
    Must(connection_, "COPY (SELECT (i * 7919) % 24000 AS k, 1 AS w FROM range(" + std::to_string(i * 500) + ", " + std::to_string((i + 1) * 500) +
                          ") r(i)) TO '" + dir_ + "/scattered/s" + std::to_string(i) + ".parquet'");
  }
  const std::string other = "read_parquet('" + dir_ + "/other/*.parquet')";
  // Each file's bounds of k, from its footer.
  auto bounds = [&](const std::string& directory) {
    std::vector<KeyBound> out;
    auto result = connection_.Query(
        "SELECT min(try_cast(stats_min_value AS BIGINT)), max(try_cast(stats_max_value AS BIGINT)), sum(row_group_num_rows)::DOUBLE, "
        "sum(stats_null_count)::BIGINT FROM parquet_metadata('" + dir_ + "/" + directory + "/*.parquet') WHERE path_in_schema = 'k' "
        "GROUP BY file_name");
    EXPECT_FALSE(result->HasError()) << result->GetError();
    for (dd::idx_t row = 0; row < result->RowCount(); ++row) {
      const auto low = result->Collection().GetValue(0, row), high = result->Collection().GetValue(1, row);
      KeyBound bound;
      bound.weight = result->Collection().GetValue(2, row).GetValue<double>();
      bound.nulls = result->Collection().GetValue(3, row).GetValue<int64_t>() > 0;
      bound.only_nulls = low.IsNull();
      if (!bound.only_nulls) {
        bound.low = low.GetValue<int64_t>();
        bound.high = high.GetValue<int64_t>();
      }
      out.push_back(bound);
    }
    return out;
  };
  const auto fact_bounds = bounds("fact"), other_bounds = bounds("other");
  ASSERT_EQ(fact_bounds.size(), 7u);
  ASSERT_EQ(other_bounds.size(), 25u);
  const std::vector<std::string> statements = {
      "SELECT count(*), sum(v + w) FROM " + Fact() + " JOIN " + other + " USING (k)",
      "SELECT d, count(*), max(w) FROM " + Fact() + " JOIN " + other + " USING (k) GROUP BY d",
      "SELECT count(*), count(w), sum(v) FROM " + Fact() + " LEFT JOIN " + other + " USING (k)",
      "SELECT count(*), count(v) FROM " + other + " o LEFT JOIN " + Fact() + " f USING (k)",
      // The rows of NULL keys are read once, by the first task.
      "SELECT count(*), count(k), sum(w) FROM " + other,
  };
  for (int tasks : {2, 3, 4}) {
    const auto cuts = RangeCuts(fact_bounds, tasks);
    ASSERT_TRUE(cuts.has_value()) << tasks;
    // The other source is clustered alike: the same cuts pass its check. The scattered one fails it.
    ASSERT_EQ(RangeCuts(other_bounds, tasks, *cuts), cuts) << tasks;
    EXPECT_FALSE(RangeCuts(bounds("scattered"), tasks, *cuts).has_value()) << tasks;
    EXPECT_FALSE(RangeCuts(bounds("scattered"), tasks).has_value()) << tasks;
    for (const auto& sql : statements) {
      StagePlan plan;
      InTransaction(*connection_.context, [&] {
        auto optimized = Optimize(*connection_.context, sql);
        PlacementOptions options;
        options.tasks = tasks;
        options.off = {"single-scan"};
        options.scan = [&](dd::LogicalGet& get, int) {
          ScanInfo info;
          if (BoundFiles(get)) {
            info.shared = true;
            info.split = RangeShares(ScanColumn(get, "k"), "k", *cuts, 1);
          }
          return info;
        };
        options.input_sql = [&](const InputRef& input, const std::vector<Stage>&) { return TestInputSql("r_", input); };
        plan = Place(*connection_.context, optimized, options);
      });
      // Joined where the rows are: the first stage runs on every task, reads no other stage,
      // and reads both sources when the statement has both. (Grouping the joined rows by
      // another column than the key may then send them on by that column's hash.)
      ASSERT_GE(plan.stages.size(), 2u) << sql;
      const Stage& first = plan.stages[0];
      EXPECT_TRUE(first.on_workers && first.inputs.empty()) << sql << "\n" << plan.Explain();
      EXPECT_NE(first.task_sql[0].find("/other/"), std::string::npos) << first.task_sql[0];
      if (sql.find("JOIN") != std::string::npos) EXPECT_NE(first.task_sql[0].find("/fact/"), std::string::npos) << first.task_sql[0];
      if (sql.find("GROUP BY") == std::string::npos) EXPECT_EQ(Outputs(plan), "gather,1:result") << sql << "\n" << plan.Explain();
      auto expected = Query(connection_, sql);
      ASSERT_FALSE(expected.rows.empty()) << sql;
      EXPECT_EQ(Difference(std::move(expected), RunStages(connection_, plan, "r_"), false), "") << tasks << " tasks: " << sql;
    }
  }
}

TEST_F(FileSharing, AJoinOnAKeyTakesKeyRangesWhereTheScansOfferThemBesideFileShares) {
  std::filesystem::create_directories(dir_ + "/other");
  for (int i = 0; i < 12; ++i) {
    Must(connection_, "COPY (SELECT i AS k, i % 7 AS w, 'n' || i AS name FROM range(" + std::to_string(i * 2000) + ", " + std::to_string((i + 1) * 2000) +
                          ") r(i)) TO '" + dir_ + "/other/o" + std::to_string(i) + ".parquet'");
  }
  const std::string other = "read_parquet('" + dir_ + "/other/*.parquet')";
  // The classes of columns the joins equate: whole numbers only, each scan's own name for it.
  auto classes_of = [&](const std::string& sql) {
    std::string out;
    InTransaction(*connection_.context, [&] {
      auto optimized = Optimize(*connection_.context, sql);
      for (const auto& members : JoinKeyClasses(*optimized.root)) {
        std::vector<std::string> columns;
        for (const auto& member : members) columns.push_back(member.column);
        std::sort(columns.begin(), columns.end());
        out += (out.empty() ? "" : ";");
        for (const auto& column : columns) out += column + " ";
      }
    });
    return out;
  };
  EXPECT_EQ(classes_of("SELECT count(*) FROM " + Fact() + " f JOIN " + other + " o ON f.k = o.k"), "k k ");
  EXPECT_EQ(classes_of("SELECT count(*) FROM " + Fact() + " f JOIN " + other + " o ON f.k = o.k JOIN " + Dim() + " d ON f.d = d.d"), "d d ;k k ");
  EXPECT_EQ(classes_of("SELECT count(*) FROM " + Fact() + " f JOIN " + other + " o ON f.k = o.k AND f.d = o.w"), "d w ;k k ");
  // Through a derived table and a cast between integer types; three scans of one key.
  EXPECT_EQ(classes_of("SELECT count(*) FROM (SELECT k::INTEGER AS key, v FROM " + Fact() + " WHERE v > 3) f JOIN " + other +
                       " o ON f.key = o.k JOIN " + Fact() + " g ON g.k = o.k"),
            "k k k ");
  // Not a key to cut ranges of: text, an expression, an inequality, no join.
  EXPECT_EQ(classes_of("SELECT count(*) FROM " + Dim() + " d JOIN " + other + " o ON d.name = o.name"), "");
  EXPECT_EQ(classes_of("SELECT count(*) FROM " + Fact() + " f JOIN " + other + " o ON f.k + 1 = o.k"), "");
  EXPECT_EQ(classes_of("SELECT count(*) FROM " + Fact() + " f JOIN " + other + " o ON f.k < o.k AND f.v = 1 AND o.w = 1"), "");
  EXPECT_EQ(classes_of("SELECT count(*) FROM " + Fact() + " WHERE k = 5"), "");

  const std::vector<std::string> statements = {
      "SELECT count(*), sum(v + w) FROM " + Fact() + " f JOIN " + other + " o ON f.k = o.k",
      "SELECT o.w, count(*), sum(f.v) FROM " + Fact() + " f JOIN " + other + " o ON f.k = o.k WHERE f.v < 900 GROUP BY o.w",
      "SELECT count(*), count(o.w) FROM " + Fact() + " f LEFT JOIN " + other + " o ON f.k = o.k",
      // The key through a cast to another integer type below the join, as DuckDB itself puts
      // there over a lake (it compares the narrowest type the statistics allow).
      "SELECT count(*), sum(f.v + o.w) FROM (SELECT k::INTEGER AS key, v FROM " + Fact() + ") f JOIN " + other + " o ON f.key = o.k",
      // Grouped by a column of the other side, whose number of groups is not known.
      "SELECT o.name, count(*), sum(f.v), max(f.k) FROM " + Fact() + " f JOIN " + other + " o ON f.k = o.k WHERE f.d < 30 GROUP BY o.name",
      // No join on a key: the files are shared out.
      "SELECT count(*), sum(v) FROM " + Fact() + " WHERE v < 990",
  };
  for (int tasks : {2, 3}) {
    for (const auto& sql : statements) {
      StagePlan plan;
      InTransaction(*connection_.context, [&] {
        auto optimized = Optimize(*connection_.context, sql);
        std::map<dd::LogicalGet*, std::string> keyed;
        for (const auto& members : JoinKeyClasses(*optimized.root)) {
          for (const auto& member : members) keyed[member.get] = member.column;
        }
        PlacementOptions options;
        options.tasks = tasks;
        // Every source is read by the tasks, in shares (the cost model would read the other
        // side on the asking node for the few rows of fact WHERE f.d < 30 that it guesses at).
        options.off = {"hash", "broadcast", "single-scan"};
        options.across = true;
        options.scan = [&](dd::LogicalGet& get, int count) {
          ScanInfo info;
          if (auto files = BoundFiles(get)) {
            info.shared = true;
            info.split = FileShares(*files, count);
            // Both sources hold keys 0 to 23,999 in order: cut evenly.
            std::vector<int64_t> cuts;
            for (int i = 1; i < count; ++i) cuts.push_back(24000 * i / count);
            if (keyed.count(&get)) info.more.push_back(RangeShares(ScanColumn(get, keyed[&get]), keyed[&get], cuts, 1));
          }
          return info;
        };
        options.input_sql = [&](const InputRef& input, const std::vector<Stage>&) { return TestInputSql("m_", input); };
        plan = Place(*connection_.context, optimized, options);
      });
      ASSERT_GE(plan.stages.size(), 2u) << sql;
      const Stage& first = plan.stages[0];
      ASSERT_TRUE(first.on_workers && first.inputs.empty()) << sql << "\n" << plan.Explain();
      const std::string& task = first.task_sql[1];
      if (sql.find("JOIN") != std::string::npos) {
        // Both sides in the one stage, each by its range of the key: no file is named.
        EXPECT_NE(task.find("/fact/"), std::string::npos) << task;
        EXPECT_NE(task.find("/other/"), std::string::npos) << task;
        EXPECT_NE(task.find(" >= " + std::to_string(24000 / tasks)), std::string::npos) << task;
        EXPECT_EQ(task.find("filename COLLATE \"binary\" IN"), std::string::npos) << task;
      } else {
        EXPECT_NE(task.find("filename COLLATE \"binary\" IN"), std::string::npos) << task;
      }
      auto expected = Query(connection_, sql);
      ASSERT_FALSE(expected.rows.empty()) << sql;
      EXPECT_EQ(Difference(std::move(expected), RunStages(connection_, plan, "m_"), false), "") << tasks << " tasks: " << sql;
    }
  }
}

// Over files DuckDB knows no distinct counts: its estimate of the groups of an aggregate over
// a join is the join's rows. The tasks still aggregate their rows before anything is
// gathered: few groups save the whole gather, and as many groups as rows cost one pass.
TEST_F(FileSharing, GroupsOfUnknownNumberAreAggregatedOnTheTasksBeforeTheyAreGathered) {
  const std::vector<std::string> statements = {
      "SELECT d.name, count(*) AS n, sum(f.v) AS total FROM " + Fact() + " f JOIN " + Dim() + " d ON f.d = d.d GROUP BY d.name",
      "SELECT d.name, f.v % 3 AS r, count(*) AS n, max(f.k) AS top FROM " + Fact() + " f JOIN " + Dim() +
          " d ON f.d = d.d WHERE f.v > 10 GROUP BY d.name, f.v % 3",
  };
  for (const auto& sql : statements) {
    StagePlan plan;
    InTransaction(*connection_.context, [&] {
      auto optimized = Optimize(*connection_.context, sql);
      PlacementOptions options;
      options.tasks = 3;
      options.off = {"hash", "broadcast"};
      options.across = true;
      options.scan = [&](dd::LogicalGet& get, int count) {
        ScanInfo info;
        if (auto files = BoundFiles(get)) {
          info.shared = true;
          info.split = FileShares(*files, count);
        }
        return info;
      };
      options.input_sql = [&](const InputRef& input, const std::vector<Stage>&) { return TestInputSql("g_", input); };
      plan = Place(*connection_.context, optimized, options);
    });
    ASSERT_EQ(Outputs(plan), "gather,1:result") << sql << "\n" << plan.Explain();
    EXPECT_NE(plan.stages[0].task_sql[0].find("EXPORT_STATE"), std::string::npos) << sql << "\n" << plan.Explain();
    auto expected = Query(connection_, sql);
    ASSERT_FALSE(expected.rows.empty()) << sql;
    EXPECT_EQ(Difference(std::move(expected), RunStages(connection_, plan, "g_"), false), "") << sql;
  }
}

TEST_F(FileSharing, OneFileOrATableIsNotShared) {
  Must(connection_, "CREATE TABLE plain AS SELECT 1 AS x");
  InTransaction(*connection_.context, [&] {
    auto one = Optimize(*connection_.context, "SELECT * FROM read_parquet('" + dir_ + "/dim/d0.parquet')");
    auto* get = FindOperator<dd::LogicalGet>(*one.root, dd::LogicalOperatorType::LOGICAL_GET);
    ASSERT_NE(get, nullptr);
    auto files = BoundFiles(*get);
    ASSERT_TRUE(files.has_value());
    EXPECT_EQ(files->size(), 1u);
    EXPECT_FALSE(FileShares(*files, 4).has_value());
    auto table = Optimize(*connection_.context, "SELECT * FROM plain");
    EXPECT_FALSE(BoundFiles(*FindOperator<dd::LogicalGet>(*table.root, dd::LogicalOperatorType::LOGICAL_GET)).has_value());
  });
}

}  // namespace
