// Runtime filters for the plan-based planner's joins (design §8.2): before the rows of one side of
// a join leave their task (a hash exchange, or a gather to the node that joins), every row whose
// join keys cannot be on the other side is dropped.
//
// The filter is a split-block Bloom filter (the Parquet / Impala layout: 256-bit blocks of eight
// 32-bit words, one bit set in each word per key), built in SQL by an aggregate over the other
// side's hash(keys) on each task, ORed into one on the asking node by a second aggregate, and
// tested by a scalar function against the filter a task keeps once for its statement:
//
//   build, per task:   SELECT hardcharger_runtime_filter_build(hash(k0, k1), <bytes>) AS f FROM (<rows>) WHERE k0 IS NOT NULL AND ...
//   merge, once:       SELECT hardcharger_runtime_filter_merge(f) AS f FROM (<the tasks' filters>)
//   probe, per task:   ... WHERE hardcharger_runtime_filter_contains(
//                              (SELECT hardcharger_runtime_filter_keep(f) FROM <the merged filter>), hash(k0, k1))
//
// Memory: a filter's words live in DuckDB's buffer pool (BufferManager::Allocate), so they count
// against the instance's memory limit like a hash table's. Where the pool cannot give them, the
// filter gives up and lets every row pass (never an error, never a lost row). A probe never has
// the merged filter as a value beside its rows. A scalar subquery's value is a column of the rows
// it is tested against: DuckDB copies it for every chunk of them it reads, and again with every
// row that passes where few in a chunk do (an operator gathers its small chunks into a full one,
// row by row, some two thousand of them a thread), all of it outside the pool. Megabytes a row
// are gigabytes in seconds. hardcharger_runtime_filter_keep copies the words into the pool once,
// where they stay until the statement ends, and gives the number the test finds them by: that
// number is what the rows have beside them.
//
// Correctness: a Bloom filter has false positives, never false negatives, as long as equal keys
// hash alike on both sides. The planner hashes both sides' keys with the one SQL expression,
// cast to the type the join compares them in (placement.cc), and builds only from equalities
// (`=`, never IS NOT DISTINCT FROM): a NULL key matches nothing, so build rows with one are left
// out and probe rows with one fail the test. A filter carries the hash of a fixed value as its
// node's DuckDB computes it; a probe whose DuckDB hashes that value otherwise (nodes of two
// versions, mid-upgrade) lets every row pass.
#pragma once

#include "config.hpp"

#include <duckdb_v2.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace duckdb {
class DatabaseInstance;
}

namespace hardcharger {

// The largest filter a node may be asked to build, given its advertised DuckDB memory limit
// and threads: a parallel build keeps a filter per thread, and copies for the final
// aggregate and the result. A quarter of the node's limit is budgeted for them.
int64_t BloomMemoryCap(int64_t memory_bytes, int32_t threads);

// The filter's layout, as a BLOB:
//   [u32 magic "HCRF"][u32 layout = 1][u64 hash canary][blocks x 32 bytes], blocks a power of two;
//   no blocks: every row passes (the filter gave up). NULL: no keys at all, nothing passes.
inline constexpr std::size_t kRuntimeFilterHeader = 16;
inline constexpr std::size_t kRuntimeFilterBlock = 32;

// Bits per key the filter is sized for: about 0.05% false positives for a split-block filter.
inline constexpr int64_t kRuntimeFilterBitsPerKey = 16;
// Below this many bits per key (when the cap forces it) the filter is not worth its build.
inline constexpr int64_t kRuntimeFilterMinBitsPerKey = 4;
inline constexpr int64_t kRuntimeFilterMinBytes = 1024;

// The filter's size in bytes (words only) for about `keys` distinct keys: 16 bits a key, a
// power of two, at least kRuntimeFilterMinBytes, at most `max_bytes` rounded down to a power of
// two. 0 when even `max_bytes` would give fewer than kRuntimeFilterMinBitsPerKey bits a key.
int64_t RuntimeFilterBytes(double keys, int64_t max_bytes);

// Whether a filter pays, and its size: the planner's estimates of the rows that would move
// (`probe_rows`), the rows the join keeps of them (`passing_rows`, at most probe_rows), the
// rows of the side the filter is built from (`build_rows`), and the tasks. The filter costs a
// second read of the build side and one filter per task sent to the asking node and back; it
// saves the moving rows that fail it.
struct RuntimeFilterChoice {
  int64_t bytes = 0;   // the filter's size (RuntimeFilterBytes)
  double pass = 1.0;   // the fraction of the moving rows expected to pass, false positives included
};
// Costs are seconds of wall time, as the placement's (plan/cost.hpp): `move_cost` is what moving
// one probe row costs on the statement's critical path by the exchange it would take (a
// gather's, 64 bytes into the asking node by default, or a hash exchange's share of one).
// `reread` false: the filter is built where the build side's rows are sent anyway (an exchange's
// sink): no second read of them, and no stage of its own.
// `build_keys`: the distinct keys among the build rows where known (0: as many as its rows); the
// filter is sized for them, while a second read of the build side reads all its rows.
// `builders`: the tasks that build a filter each (0: every task; 1: the asking node, which reads
// the build side alone and sends the filter it builds to every task, with no merge).
std::optional<RuntimeFilterChoice> ChooseRuntimeFilter(double probe_rows, double passing_rows, double build_rows, int tasks,
                                                       int64_t max_bytes, bool reread = true, double move_cost = 64e-9,
                                                       double build_keys = 0, int builders = 0);

// The fraction of absent keys a filter (its words, no header) lets through: the mean over its
// blocks of (bits set in each word / 32) multiplied over the eight words.
double RuntimeFilterFalsePositiveRate(std::string_view words);

// The pieces, for tests and tools: add a hash to / test a hash against words of `blocks` blocks.
void RuntimeFilterInsert(uint32_t* words, uint64_t blocks, uint64_t hash);
bool RuntimeFilterTest(const void* words, uint64_t blocks, uint64_t hash);  // words need no alignment

// The canary this DuckDB writes into a filter: its hash() of a fixed BIGINT.
uint64_t RuntimeFilterCanary();

// A filter built outside SQL (an exchange sink builds one of the keys it sends, beside sending
// them): RuntimeFilterInsert for many threads at once on the same words (an atomic OR of each
// word); the BLOB of finished words (`blocks` 0: every row passes), all-pass when the words are
// too full to be worth a test, as hardcharger_runtime_filter_build gives; and the OR of the
// tasks' BLOBs as hardcharger_runtime_filter_merge gives it (nullopt: no task had a key, so
// nothing passes), except that a BLOB that is not a filter of this layout, or filters of
// different sizes, make it pass every row rather than fail.
void RuntimeFilterInsertShared(uint32_t* words, uint64_t blocks, uint64_t hash);
std::string RuntimeFilterBlob(const uint32_t* words, uint64_t blocks);
std::optional<std::string> MergeRuntimeFilterBlobs(const std::vector<std::optional<std::string>>& filters);

// SQL pieces the planner writes (cluster_placement.cc, tests):
// the build over `rows_sql`, whose rows have the hash in `hash_sql` (over their columns) and the
// key expressions `keys` that must not be NULL;
std::string RuntimeFilterBuildSql(const std::string& rows_sql, const std::string& hash_sql,
                                  const std::vector<std::string>& keys, int64_t bytes);
// the merge of the filters in the column f of `filters_sql`;
std::string RuntimeFilterMergeSql(const std::string& filters_sql);
// the test of `hash_sql` against the filter the one-row, one-column query `filter_sql` gives.
std::string RuntimeFilterProbeSql(const std::string& filter_sql, const std::string& hash_sql);

// Registers hardcharger_runtime_filter_build(UBIGINT, BIGINT) -> BLOB,
// hardcharger_runtime_filter_merge(BLOB) -> BLOB,
// hardcharger_runtime_filter_keep(BLOB) -> UBIGINT (the number of the filter kept for the
// statement; NULL for NULL) and hardcharger_runtime_filter_contains(UBIGINT, UBIGINT) -> BOOLEAN
// (that number, and a hash) in the instance's system catalog, once per instance.
void RegisterRuntimeFilterFunctions(duckdb_v2_connection_handle connection);
void RegisterRuntimeFilterFunctions(duckdb::DatabaseInstance& database);

}  // namespace hardcharger
