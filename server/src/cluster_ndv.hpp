// Approximate distinct counts (NDV) of table columns for the plan-based planner's cost model
// (design §4): how many distinct keys a join or group-by sees, and how many keys two join sides
// share, without the containment assumption DuckDB's own join estimate makes (a key join against
// an unfiltered small table is estimated to match every probe row).
//
// One sketch per (column, data file), built where the file is read, merged by union for any set
// of files and across nodes. A sketch holds two summaries of the column's hashes (DuckDB's
// hash() of the value, integers cast to BIGINT first so every integer type hashes alike):
//
//   - HyperLogLog, 2^12 one-byte registers (DuckDB's HyperLogLogP<12> and its Ertl estimator):
//     the distinct count, about 1.6% relative standard error, 4 KiB. Union = register-wise max.
//   - Theta (K minimum values, the base Theta sketch of Apache DataSketches): the K = 4096
//     smallest hashes, at most 32 KiB, exact while a file has fewer distinct values. Union =
//     the K smallest of both below the smaller theta; INTERSECTION and difference = the values
//     below the smaller theta that are in both (one) of them, divided by theta. That is what
//     estimates |keys(R) ∩ keys(S)| directly: the join's matching keys and the share of probe
//     keys a runtime filter keeps, with no assumption that one side's keys contain the other's.
//
// Why own code rather than the DataSketches library: the Theta set operations are the ~150
// lines below, DuckDB already ships the HLL, and a vendored library would be one more static
// dependency (Apache-2.0 would fit) for no extra accuracy at these sizes. The layout is ours
// (not DataSketches' serialization); every node runs the same server, and a sketch carries the
// hash of a fixed value, so a sketch from a DuckDB that hashes otherwise is refused.
//
// SQL (system catalog, pure functions of their arguments; the caller hashes its own rows, so
// access control is that of the SELECT that feeds them):
//   hardcharger_ndv_sketch(hash UBIGINT) -> BLOB      aggregate: the sketch of the hashes
//   hardcharger_ndv_union(sketch BLOB) -> BLOB        aggregate: the union of sketches
//   hardcharger_ndv_estimate(sketch BLOB) -> DOUBLE   distinct values
//   hardcharger_ndv_overlap(a BLOB, b BLOB) -> DOUBLE distinct values in both
#pragma once

#include <duckdb_v2.h>
#include <duckdb/common/shared_ptr.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <list>
#include <set>
#include <thread>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace duckdb {
class DatabaseInstance;
}

namespace hardcharger {

inline constexpr int kNdvHllPrecision = 12;
inline constexpr uint64_t kNdvHllRegisters = uint64_t{1} << kNdvHllPrecision;
inline constexpr uint64_t kNdvThetaK = 4096;

// An estimate and how far it can be off: `error` is two standard errors, in values (a 95%
// interval is estimate ± error). `method` says how it was made: "exact" (a theta sketch
// that kept every value), "hll", "theta", or "sample k/n files: ..." (see NdvOf).
struct NdvEstimate {
  double estimate = 0;
  double error = 0;
  std::string method;
  double rows = 0;  // non-NULL values the sketches saw (scaled up for a sample)
};

class ColumnSketch {
 public:
  ColumnSketch();
  void Insert(uint64_t hash);
  void Merge(const ColumnSketch& other);
  // Distinct values: the theta sketch's count while it is exact, otherwise the HLL's.
  NdvEstimate Distinct() const;
  // The theta sketch's own estimate (for tests: the two summaries agree within error).
  NdvEstimate ThetaDistinct() const;
  // Distinct values in both / in this one only.
  static NdvEstimate Intersection(const ColumnSketch& a, const ColumnSketch& b);
  static NdvEstimate Difference(const ColumnSketch& a, const ColumnSketch& b);
  uint64_t Rows() const { return rows_; }
  bool Exact() const;
  std::string Serialize() const;
  // Nothing for a blob that is not a sketch of this layout, or from a DuckDB that hashes otherwise.
  static std::optional<ColumnSketch> Parse(std::string_view blob);
  // Bytes it holds (what a cache counts).
  std::size_t Bytes() const;

 private:
  void Compact() const;  // sorts and trims the pending values (logically const)
  double ThetaFraction() const { return theta_ == UINT64_MAX ? 1.0 : static_cast<double>(theta_) / 18446744073709551616.0; }

  std::vector<uint8_t> registers_;
  mutable std::vector<uint64_t> values_;  // the hashes below theta_, sorted and unique after Compact
  mutable std::size_t sorted_ = 0;        // values_[0, sorted_) are compacted
  mutable uint64_t theta_ = UINT64_MAX;   // values kept are < theta_; UINT64_MAX: every value is kept
  uint64_t rows_ = 0;
};

// The hash every node's DuckDB gives a fixed BIGINT: a sketch built where it differs is refused.
uint64_t NdvCanary();

// The SQL that feeds a sketch: DuckDB's hash of the column, integers as BIGINT. `column_sql` is
// an expression over the scan; `type_id` DuckDB's LogicalTypeId of it.
std::string NdvHashSql(const std::string& column_sql, bool whole_number);

// A set of per-file sketches (not null), merged by union, and the whole source they were taken
// from when they are a sample of it (total_files > files: k of n files; total_rows 0: unknown).
struct SketchSet {
  std::vector<const ColumnSketch*> files;
  std::size_t total_files = 0;
  double total_rows = 0;
};

// NDV of a set of files. For a sample the estimate is scaled up by how unique the sample's values
// are (u = distinct / rows; scale = u / fraction + (1 - u), fraction by rows when total_rows is
// known, else by files): a key column (every value new, u = 1) scales with the rows, a column
// whose values repeat across files (u small) does not. Biased low for keys clustered in a few
// unsampled files, high for values unique within each file but repeated across files; the error
// says so (at least half the estimate's growth). Method "sample k/n files: <method>".
NdvEstimate NdvOf(const SketchSet& set);

// Distinct values in both sets (each merged by union first). For samples: the share of the
// smaller set's sampled keys found in the other's sample, times the smaller set's NdvOf.
NdvEstimate OverlapOf(const SketchSet& a, const SketchSet& b);

// The share of `set`'s distinct values that are among `keys` (all of a filtered join side's keys,
// read at plan time), measured on the files of `set` as sampled: |keys and set| / |set|. Nothing
// when that is too uncertain to use: the intersection's error over half of it, too few shared
// keys sampled to say, or none found in a sample (they may all be in files the sample left out).
std::optional<double> ShareIn(const ColumnSketch& keys, const SketchSet& set);

// The cost-model formulas over these estimates are in plan/estimates.hpp.

// The coordinator's sketches, one per (scope, source, column, file identity), so a sketch can
// never be stale: a DuckLake data file never changes, and its identity includes the delete file
// it is read with at the snapshot (a delete makes a new identity). Memory: every entry's bytes
// are reserved in the DuckDB instance's buffer manager (BufferManager::ReserveMemory), so they
// count against its memory limit; at most `capacity` bytes, least recently used out first; an
// entry the pool refuses is not kept (the estimate is still given). Not persisted: a restart
// recomputes on first use (a sidecar would have to be kept in step with the lake's files and
// guarded like them; the sketches of a table are one scan of its key columns).
class NdvStore {
 public:
  static NdvStore& For(duckdb::DatabaseInstance& database);
  ~NdvStore();
  std::shared_ptr<const ColumnSketch> Get(const std::string& key);
  void Put(const std::string& key, ColumnSketch sketch);
  void SetCapacity(int64_t bytes);
  int64_t Capacity() const;
  int64_t Bytes() const;
  std::size_t Entries() const;
  void Clear();

  // For tests and stores of no instance: `database` null reserves nothing.
  explicit NdvStore(duckdb::weak_ptr<duckdb::DatabaseInstance> database);

 private:
  struct Entry {
    std::string key;
    std::shared_ptr<const ColumnSketch> sketch;
    int64_t bytes = 0;
  };
  void EvictTo(int64_t limit);  // holds mutex_
  void Release(int64_t bytes);  // holds mutex_

  duckdb::weak_ptr<duckdb::DatabaseInstance> database_;
  bool reserves_ = false;
  mutable std::mutex mutex_;
  std::list<Entry> lru_;  // front: most recent
  std::unordered_map<std::string, std::list<Entry>::iterator> index_;
  int64_t bytes_ = 0;
  int64_t capacity_ = 64ll << 20;
};

// Sketches taken behind the statements that want them (hardcharger.ndv_background): a plan
// uses what the store has and DuckDB's estimates for the rest, and queues the missing sketches
// here; the next plan finds them. One worker thread per instance runs one job at a time; a job
// reads one file at a time and then rests as long as the read took, so sketching takes at most
// half of one worker's time and a file's row groups' worth of DuckDB threads. At most
// kMaxQueued jobs wait; one already queued (same id) is not queued again.
class NdvFiller {
 public:
  static constexpr std::size_t kMaxQueued = 64;
  // `stopping` turns true when the instance shuts down: a job checks it between files.
  using Job = std::function<void(duckdb::DatabaseInstance& database, const std::atomic<bool>& stopping)>;

  static NdvFiller& For(duckdb::DatabaseInstance& database);
  // Stops the instance's worker (waits for the file being read) and drops its queue.
  static void StopFor(duckdb::DatabaseInstance& database);

  explicit NdvFiller(duckdb::weak_ptr<duckdb::DatabaseInstance> database);
  ~NdvFiller();
  // False: queued or running already under `id`, the queue is full, or stopped.
  bool Enqueue(const std::string& id, Job job);
  bool Busy(const std::string& id) const;  // queued or running
  std::size_t Pending() const;             // queued and running
  // Rests for `duration` unless stopping first; false when stopping.
  bool Rest(std::chrono::nanoseconds duration);
  void Stop();

 private:
  void Run();

  duckdb::weak_ptr<duckdb::DatabaseInstance> database_;
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::list<std::pair<std::string, Job>> queue_;
  std::set<std::string> busy_;
  std::atomic<bool> stopping_{false};
  std::thread worker_;
};

void StopNdvFiller(duckdb_v2_connection_handle connection);

void RegisterNdvFunctions(duckdb::DatabaseInstance& database);
void RegisterNdvFunctions(duckdb_v2_connection_handle connection);

}  // namespace hardcharger
