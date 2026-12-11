// NDV sketches (src/cluster_ndv.hpp): estimates within their stated error, union of per-file
// sketches equal to the whole's, Theta intersections, the SQL functions, the coordinator's store
// (LRU, memory reserved in DuckDB's buffer manager), and the cost-model helpers.
#include <gtest/gtest.h>

#include <duckdb.hpp>
#include <duckdb/common/types/hash.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/storage/buffer_manager.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

#include "cluster_ndv.hpp"
#include "plan/estimates.hpp"

namespace dd = duckdb;
using hardcharger::ColumnSketch;
using hardcharger::NdvEstimate;
using hardcharger::SketchSet;

namespace {

ColumnSketch Of(int64_t from, int64_t to, int repeat = 1) {
  ColumnSketch sketch;
  for (int r = 0; r < repeat; ++r) {
    for (int64_t i = from; i < to; ++i) sketch.Insert(dd::Hash<int64_t>(i));
  }
  return sketch;
}

// Within the estimate's own stated error (two standard errors), and the error is not vacuous.
void ExpectWithin(const NdvEstimate& got, double truth, const std::string& what) {
  EXPECT_LE(std::abs(got.estimate - truth), got.error + 1e-9) << what << ": " << got.estimate << " vs " << truth << " ± " << got.error << " ("
                                                              << got.method << ")";
  EXPECT_LE(got.error, 0.1 * std::max(truth, 1.0)) << what;
}

TEST(NdvSketch, EstimatesAreWithinTheirError) {
  for (int64_t n : {0, 1, 100, 4000, 5000, 100000, 2000000}) {
    const auto sketch = Of(0, n, n <= 5000 ? 3 : 1);
    ExpectWithin(sketch.Distinct(), static_cast<double>(n), "hll n=" + std::to_string(n));
    ExpectWithin(sketch.ThetaDistinct(), static_cast<double>(n), "theta n=" + std::to_string(n));
    EXPECT_EQ(sketch.Exact(), n <= static_cast<int64_t>(hardcharger::kNdvThetaK)) << n;
    if (sketch.Exact()) EXPECT_EQ(sketch.Distinct().estimate, n);
  }
}

TEST(NdvSketch, UnionOfFilesEqualsTheWhole) {
  // 16 "files" of a key column, overlapping ranges and repeats.
  ColumnSketch whole;
  std::vector<ColumnSketch> files;
  for (int f = 0; f < 16; ++f) {
    files.push_back(Of(f * 50000, f * 50000 + 70000));
    for (int64_t i = f * 50000; i < f * 50000 + 70000; ++i) whole.Insert(dd::Hash<int64_t>(i));
  }
  SketchSet set;
  for (const auto& file : files) set.files.push_back(&file);
  const auto merged = hardcharger::NdvOf(set);
  EXPECT_EQ(merged.estimate, whole.Distinct().estimate);  // union is lossless: the same registers and the same K values
  ExpectWithin(merged, 15 * 50000 + 70000, "union");
  // Merged after a trip through the wire format, in another order: the same.
  ColumnSketch other;
  for (int f = 15; f >= 0; --f) other.Merge(*ColumnSketch::Parse(files[f].Serialize()));
  EXPECT_EQ(other.Serialize(), whole.Serialize());
  // A subset of the files: its own estimate, no rescan.
  SketchSet half;
  for (int f = 0; f < 8; ++f) half.files.push_back(&files[f]);
  ExpectWithin(hardcharger::NdvOf(half), 7 * 50000 + 70000, "subset");
}

TEST(NdvSketch, IntersectionEstimatesSharedKeys) {
  const auto a = Of(0, 1000000), b = Of(900000, 1100000);
  ExpectWithin(ColumnSketch::Intersection(a, b), 100000, "overlap");
  ExpectWithin(ColumnSketch::Difference(a, b), 900000, "difference");
  // Disjoint key sets: none shared, which containment would have called 200,000.
  const auto c = Of(2000000, 2200000);
  EXPECT_LE(ColumnSketch::Intersection(a, c).estimate, ColumnSketch::Intersection(a, c).error);
  // A small exact set against a big one: the estimate is coarse (the big sketch keeps ~2% of
  // its keys) but its error says so and it is far from containment's 1,000,000-key answer.
  const auto small = Of(0, 200);
  const auto both = ColumnSketch::Intersection(small, a);
  EXPECT_LE(std::abs(both.estimate - 200), both.error) << both.estimate;
  EXPECT_LE(both.estimate, 200);
  // 7 keys against 300,000: none of the 7 is expected below theta, so no measurement: containment.
  EXPECT_EQ(ColumnSketch::Intersection(Of(0, 7), Of(0, 300000)).method, "containment (too few shared keys sampled)");
  // Both exact: exact.
  const auto x = Of(0, 300), y = Of(100, 1000);
  EXPECT_EQ(ColumnSketch::Intersection(x, y).estimate, 200);
  EXPECT_EQ(ColumnSketch::Intersection(x, y).method, "exact");
}

TEST(NdvSketch, ForeignOrDamagedBlobsAreRefused) {
  const auto blob = Of(0, 10000).Serialize();
  EXPECT_TRUE(ColumnSketch::Parse(blob));
  EXPECT_FALSE(ColumnSketch::Parse(blob.substr(0, blob.size() - 1)));
  auto canary = blob;
  canary[8] ^= 1;  // the hash of the fixed value, as another DuckDB would give it
  EXPECT_FALSE(ColumnSketch::Parse(canary));
  auto unsorted = blob;
  // The last two kept values, swapped whole.
  std::string last = unsorted.substr(unsorted.size() - 8), before = unsorted.substr(unsorted.size() - 16, 8);
  unsorted.replace(unsorted.size() - 16, 16, last + before);
  EXPECT_FALSE(ColumnSketch::Parse(unsorted));
  EXPECT_FALSE(ColumnSketch::Parse("not a sketch"));
}

TEST(NdvSketch, SampleScalesKeysNotRepeats) {
  // 64 files of a unique key, 8 sampled: scaled to the whole; a column of 50 values repeated in
  // every file: not scaled.
  std::vector<ColumnSketch> keys, repeats;
  for (int f = 0; f < 8; ++f) {
    keys.push_back(Of(f * 8 * 10000, f * 8 * 10000 + 10000));
    repeats.push_back(Of(0, 50, 200));
  }
  SketchSet k{{}, 64, 640000}, r{{}, 64, 640000};
  for (int f = 0; f < 8; ++f) {
    k.files.push_back(&keys[f]);
    r.files.push_back(&repeats[f]);
  }
  const auto ke = hardcharger::NdvOf(k), re = hardcharger::NdvOf(r);
  EXPECT_NEAR(ke.estimate, 640000, 0.05 * 640000) << ke.method;
  EXPECT_NE(ke.method.find("sample 8/64 files"), std::string::npos) << ke.method;
  EXPECT_NEAR(re.estimate, 50, 2) << re.method;
}

TEST(NdvSketch, SampleScalesByHowItsFilesAddValues) {
  // 64 files, 8 sampled. A key clustered by file, each value on 4 rows of its file (TPC-H's
  // l_orderkey): every file adds its own values. A column drawing 10,000 rows at random from
  // 100,000 values in every file (all 64 files hold about 99,900 of them): the files add fewer
  // and fewer.
  std::vector<ColumnSketch> clustered, spread;
  for (int f = 0; f < 8; ++f) {
    clustered.push_back(Of(f * 8 * 10000, f * 8 * 10000 + 10000, 4));
    ColumnSketch drawn;
    for (int64_t i = 0; i < 10000; ++i) drawn.Insert(dd::Hash<int64_t>(static_cast<int64_t>(dd::Hash<int64_t>(f * 1000000 + i) % 100000)));
    spread.push_back(std::move(drawn));
  }
  SketchSet c{{}, 64, 64 * 40000}, s{{}, 64, 64 * 10000};
  for (int f = 0; f < 8; ++f) {
    c.files.push_back(&clustered[f]);
    s.files.push_back(&spread[f]);
  }
  const auto ce = hardcharger::NdvOf(c), se = hardcharger::NdvOf(s);
  EXPECT_NEAR(ce.estimate, 640000, 0.1 * 640000) << ce.method;
  EXPECT_LE(se.estimate, 100000 * 1.25) << se.method;
  EXPECT_GE(se.estimate, 100000 * 0.5) << se.method;
}

TEST(NdvSketch, SampledSidesOfAClusteredKeyShareItsValues) {
  // Orders and their lines, both clustered by the order key, both sampled (8 of 64 files, each
  // lines file half over an orders file): every order key of either side is in the other.
  std::vector<ColumnSketch> orders, lines;
  for (int f = 0; f < 8; ++f) {
    orders.push_back(Of(f * 8 * 10000, f * 8 * 10000 + 10000));
    lines.push_back(Of(f * 8 * 10000 + 5000, f * 8 * 10000 + 15000, 4));
  }
  SketchSet o{{}, 64, 640000}, l{{}, 64, 64 * 40000};
  for (int f = 0; f < 8; ++f) {
    o.files.push_back(&orders[f]);
    l.files.push_back(&lines[f]);
  }
  const auto shared = hardcharger::OverlapOf(o, l);
  EXPECT_GE(shared.estimate, 0.8 * 640000) << shared.method;
}

TEST(NdvSketch, SqlFunctionsBuildMergeAndEstimate) {
  dd::DuckDB database(nullptr);
  dd::Connection connection(database);
  hardcharger::RegisterNdvFunctions(*database.instance);
  auto scalar = [&](const std::string& sql) {
    auto result = connection.Query(sql);
    EXPECT_FALSE(result->HasError()) << result->GetError();
    if (result->HasError()) return -1.0;
    auto chunk = result->Fetch();
    return chunk->GetValue(0, 0).GetValue<double>();
  };
  connection.Query("SET threads = 4");
  connection.Query("CREATE TABLE t AS SELECT i AS k, (i % 7)::INTEGER AS small, i // 10 AS f FROM range(300000) r(i)");
  // Per "file" sketches, merged: the whole's estimate; the SQL hash is the C++ one for BIGINT.
  const double whole = scalar("SELECT hardcharger_ndv_estimate(hardcharger_ndv_sketch(hash(CAST(k AS BIGINT)))) FROM t");
  const double merged = scalar(
      "SELECT hardcharger_ndv_estimate(hardcharger_ndv_union(s)) FROM (SELECT hardcharger_ndv_sketch(hash(CAST(k AS BIGINT))) AS s FROM t GROUP BY f % 37)");
  EXPECT_EQ(whole, merged);
  EXPECT_EQ(whole, Of(0, 300000).Distinct().estimate);
  EXPECT_EQ(scalar("SELECT hardcharger_ndv_estimate(hardcharger_ndv_sketch(hash(CAST(small AS BIGINT)))) FROM t"), 7);
  // INTEGER and BIGINT keys hash alike once cast: 0..6 against 0..6 is exact; k < 150,000 against
  // k >= 100,000 shares 50,000 (theta: within 5%).
  EXPECT_EQ(scalar("SELECT hardcharger_ndv_overlap((SELECT hardcharger_ndv_sketch(hash(CAST(small AS BIGINT))) FROM t), "
                   "(SELECT hardcharger_ndv_sketch(hash(CAST(k AS BIGINT))) FROM t WHERE k < 7))"),
            7);
  EXPECT_NEAR(scalar("SELECT hardcharger_ndv_overlap((SELECT hardcharger_ndv_sketch(hash(CAST(k AS BIGINT))) FROM t WHERE k < 150000), "
                     "(SELECT hardcharger_ndv_sketch(hash(CAST(k::INTEGER AS BIGINT))) FROM t WHERE k >= 100000))"),
              50000, 2500);
  // NULLs are not values; no rows give an empty sketch.
  EXPECT_EQ(scalar("SELECT hardcharger_ndv_estimate(hardcharger_ndv_sketch(hash(x))) FROM (VALUES (NULL::BIGINT), (1), (1)) v(x) WHERE x IS NOT NULL"), 1);
  EXPECT_EQ(scalar("SELECT hardcharger_ndv_estimate(hardcharger_ndv_sketch(hash(k))) FROM t WHERE k < 0"), 0);
  auto bad = connection.Query("SELECT hardcharger_ndv_estimate('x'::BLOB)");
  EXPECT_TRUE(bad->HasError());
}

TEST(NdvStore, EvictsLeastRecentlyUsedWithinItsCapacity) {
  hardcharger::NdvStore store{dd::weak_ptr<dd::DatabaseInstance>()};
  const auto one = Of(0, 100000);
  store.SetCapacity(1 << 30);
  store.Put("a", one);
  const int64_t size = store.Bytes();
  store.SetCapacity(3 * size + 16);
  store.Put("b", one);
  store.Put("c", one);
  ASSERT_TRUE(store.Get("a"));  // a is now the most recent
  store.Put("d", one);
  EXPECT_FALSE(store.Get("b"));
  EXPECT_TRUE(store.Get("a"));
  EXPECT_TRUE(store.Get("c"));
  EXPECT_TRUE(store.Get("d"));
  EXPECT_LE(store.Bytes(), store.Capacity());
  store.SetCapacity(0);
  EXPECT_EQ(store.Entries(), 0u);
}

// The background worker runs one job at a time, queues each id once and at most kMaxQueued,
// and stops (dropping its queue) when the instance shuts down.
TEST(NdvFiller, QueuesEachJobOnceBoundedAndStops) {
  dd::DuckDB database(nullptr);
  auto& filler = hardcharger::NdvFiller::For(*database.instance);
  std::mutex mutex;
  std::condition_variable changed;
  bool release = false;
  std::atomic<int> started{0}, ran{0};
  auto blocking = [&](dd::DatabaseInstance&, const std::atomic<bool>& stopping) {
    ++started;
    std::unique_lock lock(mutex);
    while (!release && !stopping) changed.wait_for(lock, std::chrono::milliseconds(5));
    ++ran;
  };
  ASSERT_TRUE(filler.Enqueue("first", blocking));
  for (int i = 0; i < 200 && started == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  ASSERT_EQ(started, 1);
  EXPECT_FALSE(filler.Enqueue("first", blocking));  // running: not again
  EXPECT_TRUE(filler.Busy("first"));
  size_t queued = 0;
  for (size_t i = 0; i < hardcharger::NdvFiller::kMaxQueued + 10; ++i) {
    if (filler.Enqueue("job" + std::to_string(i), [&](dd::DatabaseInstance&, const std::atomic<bool>&) { ++ran; })) ++queued;
  }
  EXPECT_EQ(queued, hardcharger::NdvFiller::kMaxQueued);
  EXPECT_FALSE(filler.Enqueue("job0", blocking));  // queued: not again
  EXPECT_EQ(filler.Pending(), hardcharger::NdvFiller::kMaxQueued + 1);
  EXPECT_EQ(started, 1);  // one at a time
  {
    std::lock_guard lock(mutex);
    release = true;
  }
  changed.notify_all();
  for (int i = 0; i < 400 && filler.Pending() > 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  EXPECT_EQ(filler.Pending(), 0u);
  EXPECT_EQ(ran, static_cast<int>(queued) + 1);
  // Stopping wakes a job that rests or waits, and drops what is queued.
  {
    std::lock_guard lock(mutex);
    release = false;
  }
  ASSERT_TRUE(filler.Enqueue("waits", blocking));
  for (int i = 0; i < 200 && started < 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  ASSERT_TRUE(filler.Enqueue("never", [&](dd::DatabaseInstance&, const std::atomic<bool>&) { ADD_FAILURE() << "ran after stop"; }));
  hardcharger::NdvFiller::StopFor(*database.instance);
  EXPECT_EQ(started, 2);
}

TEST(NdvStore, CountsAgainstTheInstanceMemoryLimit) {
  dd::DBConfig config;
  config.SetOptionByName("memory_limit", dd::Value("64MB"));
  dd::DuckDB database(nullptr, &config);
  auto& buffers = dd::BufferManager::GetBufferManager(*database.instance);
  auto& store = hardcharger::NdvStore::For(*database.instance);
  store.SetCapacity(1ll << 30);
  const auto before = buffers.GetUsedMemory();
  const auto one = Of(0, 100000);
  for (int i = 0; i < 100; ++i) store.Put("k" + std::to_string(i), one);
  const auto kept = store.Entries();
  // Reserved in the pool while held...
  EXPECT_GE(buffers.GetUsedMemory() - before, static_cast<dd::idx_t>(store.Bytes()));
  // ...and refused past the instance's limit (100 x ~36 KiB fits in 64 MB, so ask for more).
  for (int i = 0; i < 3000; ++i) store.Put("m" + std::to_string(i), one);
  EXPECT_LE(buffers.GetUsedMemory(), 64ull << 20);
  EXPECT_LT(store.Entries(), kept + 3000);
  store.Clear();
  EXPECT_EQ(buffers.GetUsedMemory(), before);
  EXPECT_EQ(&store, &hardcharger::NdvStore::For(*database.instance));
}

TEST(NdvCost, JoinGroupAndMatchEstimates) {
  using hardcharger::plan::JoinSide;
  namespace hp = hardcharger::plan;
  // lineitem (6M rows, 200k part keys) with part filtered to 200 of its 200k rows: 30 rows a key.
  const JoinSide lineitem{6e6, 6e6, 2e5};
  const JoinSide part{200, 2e5, 2e5};
  EXPECT_NEAR(hp::JoinRows(lineitem, part, 2e5), 6000, 60);
  EXPECT_NEAR(hp::MatchFraction(lineitem, part, 2e5), 0.001, 1e-5);
  // An unfiltered dimension of 100 keys whose keys are 100 of the fact's 100,000: overlap 100.
  const JoinSide fact{1e6, 1e6, 1e5};
  const JoinSide dim{100, 100, 100};
  EXPECT_NEAR(hp::JoinRows(fact, dim, 100), 1000, 1);
  EXPECT_NEAR(hp::MatchFraction(fact, dim, 100), 0.001, 1e-6);
  // Containment (the textbook formula): |R||S| / max(d).
  EXPECT_NEAR(hp::JoinRows(JoinSide{1e6, 1e6, 1e4}, JoinSide{1e4, 1e4, 1e4}, 1e4), 1e6, 1);
  // No shared keys: no rows.
  EXPECT_EQ(hp::JoinRows(fact, dim, 0), 0);
  // Group by 25 nations x 5 segments over 150,000 rows; over 10 rows at most 10.
  EXPECT_NEAR(hp::GroupRows(150000, {JoinSide{0, 150000, 25}, JoinSide{0, 150000, 5}}), 125, 1e-6);
  EXPECT_LE(hp::GroupRows(10, {JoinSide{0, 150000, 25}, JoinSide{0, 150000, 5}}), 10);
}

}  // namespace
