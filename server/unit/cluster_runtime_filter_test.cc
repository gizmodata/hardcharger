// Runtime filters (src/cluster_runtime_filter.hpp): the split-block filter itself, its SQL
// functions in a real DuckDB, its memory in the buffer pool, and the choice of when it pays.
#include <gtest/gtest.h>

#include <duckdb.hpp>

#include <atomic>
#include <random>
#include <string>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(__linux__)
#include <unistd.h>

#include <fstream>
#endif

#include "cluster_runtime_filter.hpp"

namespace dd = duckdb;
using namespace hardcharger;  // NOLINT

namespace {

// The first value of the statement's result (NULL on an error, which fails the test).
dd::Value First(dd::Connection& connection, const std::string& sql) {
  auto result = connection.Query(sql);
  if (result->HasError()) {
    ADD_FAILURE() << result->GetError() << "\n  in: " << sql;
    return dd::Value();
  }
  auto chunk = result->Fetch();
  if (!chunk || chunk->size() == 0) return dd::Value();
  return chunk->GetValue(0, 0);
}

int64_t Count(dd::Connection& connection, const std::string& sql) {
  auto value = First(connection, sql);
  return value.IsNull() ? -1 : value.GetValue<int64_t>();
}

// The memory this process has resident now (0 where the test does not measure it).
int64_t ResidentBytes() {
#if defined(__APPLE__)
  mach_task_basic_info_data_t info;
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) return 0;
  return static_cast<int64_t>(info.resident_size);
#elif defined(__linux__)
  std::ifstream statm("/proc/self/statm");
  int64_t total = 0, resident = 0;
  if (!(statm >> total >> resident)) return 0;
  return resident * sysconf(_SC_PAGESIZE);
#else
  return 0;
#endif
}

// A sanitizer's memory is not the process's own.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kMeasuresMemory = false;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
constexpr bool kMeasuresMemory = false;
#else
constexpr bool kMeasuresMemory = true;
#endif
#else
constexpr bool kMeasuresMemory = true;
#endif

class RuntimeFilter : public ::testing::Test {
 protected:
  void SetUp() override {
    RegisterRuntimeFilterFunctions(*database_.instance);
    connection_.Query("SET threads = 4");
  }
  dd::DuckDB database_{nullptr};
  dd::Connection connection_{database_};
};

TEST(RuntimeFilterWords, NoInsertedKeyIsEverMissedAndFewOthersPass) {
  const uint64_t blocks = 1024;  // 32 KiB: 16 bits a key for 16384 keys
  std::vector<uint32_t> words(blocks * 8, 0);
  std::mt19937_64 random(7);
  std::vector<uint64_t> keys(16384);
  for (auto& key : keys) {
    key = random();
    RuntimeFilterInsert(words.data(), blocks, key);
  }
  for (auto key : keys) ASSERT_TRUE(RuntimeFilterTest(words.data(), blocks, key));
  int passed = 0;
  const int absent = 200000;
  for (int i = 0; i < absent; ++i) passed += RuntimeFilterTest(words.data(), blocks, random()) ? 1 : 0;
  // About 0.06% expected at 16 bits a key; well under 0.3% whatever the seed.
  EXPECT_LT(passed, absent * 3 / 1000) << passed;
  const double rate = RuntimeFilterFalsePositiveRate(
      std::string_view(reinterpret_cast<const char*>(words.data()), words.size() * sizeof(uint32_t)));
  EXPECT_GT(rate, 0.0001);
  EXPECT_LT(rate, 0.003);
  // Unaligned words test alike.
  std::string shifted(1 + words.size() * 4, '\0');
  std::memcpy(shifted.data() + 1, words.data(), words.size() * 4);
  for (int i = 0; i < 100; ++i) EXPECT_TRUE(RuntimeFilterTest(shifted.data() + 1, blocks, keys[i]));
}

TEST(RuntimeFilterSize, SixteenBitsAKeyUpToTheCapThenNone) {
  EXPECT_EQ(RuntimeFilterBytes(0, 1 << 20), kRuntimeFilterMinBytes);
  EXPECT_EQ(RuntimeFilterBytes(1000, 1 << 20), 2048);              // 2000 bytes, next power of two
  EXPECT_EQ(RuntimeFilterBytes(1 << 20, 64 << 20), 2 << 20);        // 2 MiB for a million keys
  EXPECT_EQ(RuntimeFilterBytes(1 << 20, 1 << 20), 1 << 20);         // capped: 8 bits a key
  EXPECT_EQ(RuntimeFilterBytes(1 << 20, (1 << 20) + 5), 1 << 20);   // the cap rounded down
  EXPECT_EQ(RuntimeFilterBytes(16 << 20, 4 << 20), 0);              // 2 bits a key: not worth it
  EXPECT_EQ(RuntimeFilterBytes(10, 512), 0);                        // a cap under the minimum
}

TEST(RuntimeFilterChoice, PaysOnlyWhenItDropsManyMovingRows) {
  // TPC-H Q9-like: 60M lineitem rows, 5% of parts.
  auto chosen = ChooseRuntimeFilter(60e6, 3e6, 1e5, 4, 64 << 20);
  ASSERT_TRUE(chosen);
  EXPECT_LT(chosen->pass, 0.06);
  EXPECT_GE(chosen->bytes, 1e5 * 2);
  // Every row matches (a key to its own table's key): nothing to drop.
  EXPECT_FALSE(ChooseRuntimeFilter(60e6, 60e6, 1.5e7, 4, 64 << 20));
  // Rows that cost less to move than to test (a filter's own stage on the critical path is the
  // placement's to price): testing every row costs more than the rows it drops save.
  EXPECT_FALSE(ChooseRuntimeFilter(20000, 100, 100, 4, 64 << 20, true, 0.2e-9));
  // A build side too big for the cap.
  EXPECT_FALSE(ChooseRuntimeFilter(1e9, 1e6, 1e9, 4, 64 << 20));
  // Priced by the exchange the rows would take (seconds a row): dropping rows a gather would
  // move pays, dropping the same rows from a hash exchange that moves each for a fraction of
  // that does not (the build side read again and the filters' trips cost more).
  EXPECT_TRUE(ChooseRuntimeFilter(200000, 20000, 20000, 4, 64 << 20, true, 20e-9));
  EXPECT_FALSE(ChooseRuntimeFilter(200000, 20000, 20000, 4, 64 << 20, true, 2e-9));
  // Ten times the rows on the same hash exchange: dropping them pays for the filters' trips.
  EXPECT_TRUE(ChooseRuntimeFilter(2e6, 200000, 20000, 4, 64 << 20, false, 2e-9));
}

TEST(RuntimeFilterChoice, IsSizedForTheBuildSidesDistinctKeys) {
  // A sink's filter of 10M build rows that repeat 200,000 keys (50 rows a key): sized for the
  // rows, 32 MiB a task travels twice and costs more than the 20M moving rows it drops; sized
  // for the keys, 512 KiB.
  EXPECT_FALSE(ChooseRuntimeFilter(2e7, 2e5, 1e7, 4, 64 << 20, false, 2e-9));
  auto keyed = ChooseRuntimeFilter(2e7, 2e5, 1e7, 4, 64 << 20, false, 2e-9, 2e5);
  ASSERT_TRUE(keyed);
  EXPECT_EQ(keyed->bytes, RuntimeFilterBytes(2e5, 64 << 20));
  EXPECT_LT(keyed->pass, 0.011);
  // More keys than rows is no estimate of the filter's keys: at most the rows.
  EXPECT_EQ(ChooseRuntimeFilter(2e7, 2e5, 1e5, 4, 64 << 20, false, 2e-9, 1e6)->bytes, RuntimeFilterBytes(1e5, 64 << 20));
}

TEST(RuntimeFilterChoice, AFilterTheAskingNodeBuildsAloneTravelsOnce) {
  // The build side on the asking node (a table only it has): its one filter goes to every task,
  // no task sends one back to be merged, and the asking node reads the build side alone.
  // Priced as four tasks' filters both ways, it costs more than the gathered rows it drops.
  EXPECT_FALSE(ChooseRuntimeFilter(2e6, 2e5, 1e6, 4, 64 << 20, true, 10e-9));
  EXPECT_TRUE(ChooseRuntimeFilter(2e6, 2e5, 1e6, 4, 64 << 20, true, 10e-9, 0, 1));
  // Its second read is the asking node's alone: a build side four times bigger does not pay.
  EXPECT_FALSE(ChooseRuntimeFilter(2e6, 2e5, 4e6, 4, 64 << 20, true, 10e-9, 2e5, 1));
}

TEST_F(RuntimeFilter, BuildMergeAndProbeInSqlKeepEveryMatchingRow) {
  // The build side: keys 0, 7, 14, ... below 70000 (10000 keys), a NULL; the probe: every
  // number below 200000 and a NULL. Each "task" builds its own share, merged once.
  connection_.Query("CREATE TABLE build AS SELECT CASE WHEN i = 3 THEN NULL ELSE i * 7 END AS k FROM range(10001) r(i)");
  connection_.Query("CREATE TABLE probe AS SELECT i AS k FROM range(200000) r(i) UNION ALL SELECT NULL");
  const std::string hash = "hash(CAST(k AS BIGINT))";
  std::string tasks;
  for (int task = 0; task < 3; ++task) {
    tasks += (task ? " UNION ALL " : "") +
             RuntimeFilterBuildSql("SELECT k FROM build WHERE k % 3 = " + std::to_string(task) + " OR (k IS NULL AND " +
                                       std::to_string(task) + " = 0)",
                                   hash, {"k"}, RuntimeFilterBytes(10000, 64 << 20));
  }
  connection_.Query("CREATE TABLE filter AS " + RuntimeFilterMergeSql(tasks));
  ASSERT_EQ(Count(connection_, "SELECT count(*) FROM filter WHERE f IS NOT NULL"), 1);
  const std::string probe = RuntimeFilterProbeSql("SELECT f FROM filter", hash);
  // Every probe row that joins passes; the NULL does not; few others do.
  EXPECT_EQ(Count(connection_, "SELECT count(*) FROM probe JOIN build USING (k) WHERE " + probe), 10000);
  EXPECT_EQ(Count(connection_, "SELECT count(*) FROM probe JOIN build USING (k) WHERE NOT " + probe), 0);
  EXPECT_EQ(Count(connection_, "SELECT count(*) FROM probe WHERE k IS NULL AND " + probe), 0);
  const int64_t passed = Count(connection_, "SELECT count(*) FROM probe WHERE " + probe);
  EXPECT_GE(passed, 10000);
  EXPECT_LT(passed, 10000 + 190000 / 100) << "false positives";
  // A task with no rows gives NULL, which adds nothing; all of them NULL: nothing passes.
  EXPECT_EQ(Count(connection_, "SELECT count(*) FROM (" + RuntimeFilterBuildSql("SELECT k FROM build WHERE false", hash, {"k"}, 1024) +
                                   ") WHERE f IS NULL"),
            1);
  EXPECT_EQ(Count(connection_, "SELECT count(*) FROM probe WHERE " +
                                   RuntimeFilterProbeSql(RuntimeFilterMergeSql(RuntimeFilterBuildSql("SELECT k FROM build WHERE false", hash, {"k"}, 1024)), hash)),
            0);
}

TEST_F(RuntimeFilter, MultiColumnKeysAndMixedWidthsHashAlikeWhenCastToTheJoinType) {
  connection_.Query("CREATE TABLE b AS SELECT (i % 50)::SMALLINT AS x, ('v' || (i % 13)) AS y FROM range(1000) r(i) WHERE i % 5 = 0");
  connection_.Query("CREATE TABLE p AS SELECT (i % 400)::BIGINT AS x, ('v' || (i % 17)) AS y FROM range(100000) r(i)");
  // The join compares x as BIGINT: both sides hash CAST(x AS BIGINT), y as it is.
  const std::string hash = "hash(CAST(x AS BIGINT), y)";
  connection_.Query("CREATE TABLE f AS " + RuntimeFilterMergeSql(RuntimeFilterBuildSql("SELECT x, y FROM b", hash, {"x", "y"}, 4096)));
  const std::string probe = RuntimeFilterProbeSql("SELECT f FROM f", hash);
  const int64_t joined = Count(connection_, "SELECT count(*) FROM p JOIN b ON p.x = b.x AND p.y = b.y");
  ASSERT_GT(joined, 0);
  EXPECT_EQ(Count(connection_, "SELECT count(*) FROM (SELECT * FROM p WHERE " + probe + ") p JOIN b ON p.x = b.x AND p.y = b.y"), joined);
  EXPECT_LT(Count(connection_, "SELECT count(*) FROM p WHERE " + probe), 100000 / 4);
}

TEST_F(RuntimeFilter, AFilterTheBufferPoolCannotHoldPassesEveryRowInsteadOfFailing) {
  connection_.Query("SET memory_limit = '8MB'");
  connection_.Query("CREATE TABLE b AS SELECT i AS k FROM range(1000) r(i)");
  // 64 MiB of words per thread cannot be had under an 8 MB limit.
  EXPECT_EQ(Count(connection_, "SELECT octet_length(f) FROM (" + RuntimeFilterBuildSql("SELECT k FROM b", "hash(k)", {"k"}, 64 << 20) + ")"),
            static_cast<int64_t>(kRuntimeFilterHeader));  // no words: passes all
  connection_.Query("RESET memory_limit");
  connection_.Query("CREATE TABLE f AS " + RuntimeFilterMergeSql(RuntimeFilterBuildSql("SELECT k FROM b", "hash(k)", {"k"}, 64 << 20)) +
                    " UNION ALL SELECT NULL");
  EXPECT_EQ(Count(connection_, "SELECT count(*) FROM range(5000) r(k) WHERE " +
                                   RuntimeFilterProbeSql("SELECT hardcharger_runtime_filter_merge(f) FROM f", "hash(k)")),
            1000);
}

TEST_F(RuntimeFilter, TheWordsAreInTheBufferPool) {
  connection_.Query("SET threads = 1");
  connection_.Query("CREATE TABLE b AS SELECT i AS k FROM range(10) r(i)");
  // While a 32 MiB build is pinned, DuckDB's own accounting shows it; a 16 MB limit refuses it.
  connection_.Query("SET memory_limit = '16MB'");
  const std::string size = "SELECT octet_length(f) FROM (" + RuntimeFilterBuildSql("SELECT k FROM b", "hash(k)", {"k"}, 32 << 20) + ")";
  EXPECT_EQ(Count(connection_, size), static_cast<int64_t>(kRuntimeFilterHeader));
  connection_.Query("SET memory_limit = '1GB'");
  // A filter of 10 keys in 32 MiB is nearly empty: kept whole.
  EXPECT_EQ(Count(connection_, size), static_cast<int64_t>(kRuntimeFilterHeader + (32u << 20)));
}

TEST_F(RuntimeFilter, AnotherVersionsHashOrAFullFilterPassesEveryRow) {
  connection_.Query("CREATE TABLE f AS " + RuntimeFilterMergeSql(RuntimeFilterBuildSql("SELECT 1 AS k", "hash(k)", {"k"}, 1024)));
  // The same filter with another canary (bytes 8..15).
  std::string blob = dd::StringValue::Get(First(connection_, "SELECT f FROM f"));
  ASSERT_EQ(blob.size(), kRuntimeFilterHeader + 1024);
  for (size_t i = 8; i < 16; ++i) blob[i] = 0;
  std::string literal;
  char hex[8];
  for (unsigned char c : blob) {
    snprintf(hex, sizeof(hex), "\\x%02X", c);
    literal += hex;
  }
  ASSERT_FALSE(connection_.Query("CREATE TABLE g AS SELECT '" + literal + "'::BLOB AS f")->HasError());
  EXPECT_EQ(Count(connection_, "SELECT count(*) FROM range(1000) r(k) WHERE " + RuntimeFilterProbeSql("SELECT f FROM f", "hash(k)")),
            1);  // only k = 1 (and false positives, about none in 1000 at this fill)
  EXPECT_EQ(Count(connection_, "SELECT count(*) FROM range(1000) r(k) WHERE " + RuntimeFilterProbeSql("SELECT f FROM g", "hash(k)")),
            1000);
  // 100000 keys in 1 KiB: so full it would pass most rows anyway; it says so.
  connection_.Query("CREATE TABLE full_filter AS " +
                    RuntimeFilterMergeSql(RuntimeFilterBuildSql("SELECT i AS k FROM range(100000) r(i)", "hash(k)", {"k"}, 1024)));
  EXPECT_EQ(Count(connection_, "SELECT octet_length(f) FROM full_filter"), static_cast<int64_t>(kRuntimeFilterHeader));
  // Not a filter: an error, never a silent pass.
  auto bad = connection_.Query("SELECT hardcharger_runtime_filter_keep('nonsense'::BLOB)");
  EXPECT_TRUE(bad->HasError());
}

// A statement's probe has its filter once, in the buffer pool, whatever rows it tests on however many
// threads: the rows have the number it is kept under beside them, not the filter. With the filter itself
// beside them (a megabyte here), the thousand rows that pass, one or none in a chunk, would each take a
// copy of it along, held outside the pool until the statement's end: a gigabyte for this one.
TEST_F(RuntimeFilter, AProbeHoldsItsFilterOnceInTheBufferPool) {
  const int64_t bytes = 1 << 20;
  // 1,000 keys among a hundred million numbers.
  connection_.Query("CREATE TABLE f AS " +
                    RuntimeFilterMergeSql(RuntimeFilterBuildSql("SELECT i * 99991 AS k FROM range(1000) r(i)", "hash(k)", {"k"}, bytes)));
  ASSERT_EQ(Count(connection_, "SELECT octet_length(f) FROM f"), static_cast<int64_t>(kRuntimeFilterHeader) + bytes);
  const std::string held = "SELECT coalesce(sum(memory_usage_bytes), 0)::BIGINT FROM duckdb_memory() WHERE tag = 'HASH_TABLE'";
  ASSERT_EQ(Count(connection_, held), 0);
  // What another connection sees in the pool while the statement runs (the filter, once), and what the
  // process holds.
  const int64_t before = ResidentBytes();
  std::atomic<bool> done{false};
  std::atomic<int64_t> most{0}, resident{before};
  std::thread watcher([&] {
    dd::Connection other(database_);
    while (!done) {
      resident = std::max(resident.load(), ResidentBytes());
      auto result = other.Query(held);
      if (result->HasError()) continue;
      auto chunk = result->Fetch();
      if (chunk && chunk->size() == 1) most = std::max(most.load(), chunk->GetValue(0, 0).GetValue<int64_t>());
    }
  });
  const int64_t passed = Count(connection_, "SELECT count(*) FROM range(100000000) r(k) WHERE " + RuntimeFilterProbeSql("SELECT f FROM f", "hash(k)"));
  resident = std::max(resident.load(), ResidentBytes());
  done = true;
  watcher.join();
  EXPECT_GE(passed, 1000);
  EXPECT_LT(passed, 1000 + 100);
  EXPECT_GE(most.load(), bytes);
  EXPECT_LT(most.load(), 2 * bytes);
  if (kMeasuresMemory && before > 0) {
    EXPECT_LT(resident.load() - before, int64_t{128} << 20) << "the process grew by " << ((resident.load() - before) >> 20) << " MiB";
  }
  // The statement over, the filter is gone from the pool: it was the statement's. One that fails lets go too.
  EXPECT_EQ(Count(connection_, held), 0);
  auto failed = connection_.Query("SELECT hardcharger_runtime_filter_keep(f), error('stop here') FROM f");
  ASSERT_TRUE(failed->HasError());
  EXPECT_NE(failed->GetError().find("stop here"), std::string::npos) << failed->GetError();
  EXPECT_EQ(Count(connection_, held), 0);
}

TEST_F(RuntimeFilter, AFilterIsKeptForItsStatementAlone) {
  connection_.Query("CREATE TABLE f AS " + RuntimeFilterMergeSql(RuntimeFilterBuildSql("SELECT 1 AS k", "hash(k)", {"k"}, 1024)));
  // The number a filter is kept under means nothing to another statement, or made up.
  const int64_t number = Count(connection_, "SELECT hardcharger_runtime_filter_keep(f)::BIGINT FROM f");
  ASSERT_GT(number, 0);
  for (const std::string& other : {std::to_string(number), std::string("77")}) {
    auto stale = connection_.Query("SELECT hardcharger_runtime_filter_contains(" + other + "::UBIGINT, hash(1))");
    ASSERT_TRUE(stale->HasError());
    EXPECT_NE(stale->GetError().find("not a runtime filter kept for this statement"), std::string::npos) << stale->GetError();
  }
  // No filter at all (no task had a key): nothing passes, and nothing is kept.
  EXPECT_TRUE(First(connection_, "SELECT hardcharger_runtime_filter_keep(NULL::BLOB)").IsNull());
  EXPECT_EQ(Count(connection_, "SELECT count(*) FROM range(100) r(k) WHERE " + RuntimeFilterProbeSql("SELECT NULL::BLOB AS f", "hash(k)")), 0);
}

TEST(RuntimeFilterMemory, ANodesAllowanceFollowsItsMemoryAndThreads) {
  EXPECT_EQ(hardcharger::BloomMemoryCap(0, 16), 4LL << 20);  // nothing reported: the smallest
  EXPECT_EQ(hardcharger::BloomMemoryCap(16LL << 30, 0), 4LL << 20);
  EXPECT_EQ(hardcharger::BloomMemoryCap(4LL << 30, 16), 26843545);  // a quarter of 4 GiB over 2 x 16 + 8 copies
  EXPECT_EQ(hardcharger::BloomMemoryCap(16LL << 30, 16), 64LL << 20);  // never over the largest filter
}

}  // namespace

namespace {

// The words a filter BLOB carries, or "" for one that passes every row.
std::string WordsOf(const std::string& blob) { return blob.substr(kRuntimeFilterHeader); }

}  // namespace

// A filter built outside SQL (an exchange sink's, from the hashes it partitions by, on several threads at once)
// is the filter SQL builds of the same keys, and merges as the SQL merge does.
TEST_F(RuntimeFilter, ASinksFilterIsTheOneSqlBuildsAndMergesTheSameWay) {
  connection_.Query("CREATE TABLE keys AS SELECT i * 3 AS k, i % 4 AS task FROM range(20000) r(i)");
  const int64_t bytes = RuntimeFilterBytes(20000, 64 << 20);
  const uint64_t blocks = static_cast<uint64_t>(bytes) / kRuntimeFilterBlock;
  std::vector<std::optional<std::string>> tasks;
  for (int task = 0; task < 4; ++task) {
    auto hashes = connection_.Query("SELECT hash(k) FROM keys WHERE task = " + std::to_string(task));
    ASSERT_FALSE(hashes->HasError()) << hashes->GetError();
    std::vector<uint32_t> words(blocks * 8, 0);
    while (auto chunk = hashes->Fetch()) {
      if (chunk->size() == 0) break;
      for (dd::idx_t row = 0; row < chunk->size(); ++row) {
        RuntimeFilterInsertShared(words.data(), blocks, chunk->GetValue(0, row).GetValue<uint64_t>());
      }
    }
    tasks.emplace_back(RuntimeFilterBlob(words.data(), blocks));
  }
  tasks.emplace_back(std::nullopt);  // a node that sent no keys adds nothing
  const auto merged = MergeRuntimeFilterBlobs(tasks);
  ASSERT_TRUE(merged);
  auto sql = connection_.Query(RuntimeFilterMergeSql(RuntimeFilterBuildSql("SELECT k FROM keys", "hash(k)", {"k"}, bytes)));
  ASSERT_FALSE(sql->HasError()) << sql->GetError();
  auto chunk = sql->Fetch();
  ASSERT_TRUE(chunk);
  const std::string built = dd::StringValue::Get(chunk->GetValue(0, 0));
  ASSERT_EQ(merged->size(), built.size());
  EXPECT_EQ(WordsOf(*merged), WordsOf(built)) << "the same bits as SQL's build and merge";
  EXPECT_EQ(merged->substr(0, kRuntimeFilterHeader), built.substr(0, kRuntimeFilterHeader));
  // SQL's probe reads it: every key passes.
  auto stored = connection_.Prepare("CREATE TABLE sunk AS SELECT ?::BLOB AS f");
  ASSERT_FALSE(stored->Execute(dd::Value::BLOB_RAW(*merged))->HasError());
  EXPECT_EQ(Count(connection_, "SELECT count(*) FROM keys WHERE " + RuntimeFilterProbeSql("SELECT f FROM sunk", "hash(k)")), 20000);
  // No task with a key: NULL, nothing passes. Filters of other sizes, or not filters at all, cannot be merged:
  // the merge passes every row rather than fail the statement.
  EXPECT_FALSE(MergeRuntimeFilterBlobs({std::nullopt, std::nullopt}));
  const std::string small = RuntimeFilterBlob(std::vector<uint32_t>(8, 0).data(), 1);
  EXPECT_EQ(WordsOf(*MergeRuntimeFilterBlobs({tasks[0], small})), "");
  EXPECT_EQ(WordsOf(*MergeRuntimeFilterBlobs({tasks[0], std::string("not a filter")})), "");
  EXPECT_EQ(WordsOf(*MergeRuntimeFilterBlobs({tasks[0], RuntimeFilterBlob(nullptr, 0)})), "") << "one task that gave up";
  // Words too full to be worth a test pass every row, as SQL's build gives them.
  std::vector<uint32_t> full(blocks * 8, 0xffffffffu);
  EXPECT_EQ(WordsOf(RuntimeFilterBlob(full.data(), blocks)), "");
}
