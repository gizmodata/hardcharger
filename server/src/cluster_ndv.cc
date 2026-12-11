#include "cluster_ndv.hpp"

#include <duckdb.hpp>
#include <duckdb/catalog/catalog.hpp>
#include <duckdb/catalog/catalog_transaction.hpp>
#include <duckdb/common/types/hash.hpp>
#include <duckdb/common/vector_operations/binary_executor.hpp>
#include <duckdb/common/vector_operations/unary_executor.hpp>
#include <duckdb/common/types/hyperloglog.hpp>
#include <duckdb/function/aggregate_function.hpp>
#include <duckdb/function/scalar_function.hpp>
#include <duckdb/main/capi_v2/capi_v2_internal.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/main/database.hpp>
#include <duckdb/parser/parsed_data/create_aggregate_function_info.hpp>
#include <duckdb/parser/parsed_data/create_scalar_function_info.hpp>
#include <duckdb/storage/buffer_manager.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace hardcharger {

namespace dd = duckdb;

namespace {

using Hll = dd::HyperLogLogP<kNdvHllPrecision>;
constexpr uint32_t kMagic = 0x444e4348;  // "HCND"
constexpr uint32_t kLayout = 1;
constexpr std::size_t kHeader = 4 + 4 + 8 + 8 + 8 + 4 + 4;  // magic, layout, canary, rows, theta, values, precision
constexpr double kTwoTo64 = 18446744073709551616.0;
// HLL's relative standard error: 1.04 / sqrt(registers).
const double kHllRse = 1.04 / std::sqrt(static_cast<double>(kNdvHllRegisters));

}  // namespace

uint64_t NdvCanary() { return dd::Hash<int64_t>(int64_t{0x7e57ab1e}); }

std::string NdvHashSql(const std::string& column_sql, bool whole_number) {
  return whole_number ? "hash(CAST((" + column_sql + ") AS BIGINT))" : "hash(" + column_sql + ")";
}

ColumnSketch::ColumnSketch() : registers_(kNdvHllRegisters, 0) {}

void ColumnSketch::Insert(uint64_t hash) {
  ++rows_;
  // DuckDB's HyperLogLogP::InsertElement: the low bits pick the register, the rest's first set bit is its value.
  const uint64_t index = hash & (kNdvHllRegisters - 1);
  uint64_t rest = hash >> kNdvHllPrecision;
  rest |= uint64_t{1} << (64 - kNdvHllPrecision);
  const auto z = static_cast<uint8_t>(std::countr_zero(rest) + 1);
  if (registers_[index] < z) registers_[index] = z;
  if (hash >= theta_) return;
  values_.push_back(hash);
  if (values_.size() >= 2 * kNdvThetaK + sorted_ / 2) Compact();
}

void ColumnSketch::Compact() const {
  if (sorted_ == values_.size()) return;
  std::sort(values_.begin(), values_.end());
  values_.erase(std::unique(values_.begin(), values_.end()), values_.end());
  if (values_.size() > kNdvThetaK) {
    theta_ = values_[kNdvThetaK];
    values_.resize(kNdvThetaK);
  }
  sorted_ = values_.size();
}

bool ColumnSketch::Exact() const {
  Compact();
  return theta_ == UINT64_MAX;
}

void ColumnSketch::Merge(const ColumnSketch& other) {
  rows_ += other.rows_;
  for (uint64_t i = 0; i < kNdvHllRegisters; ++i) registers_[i] = std::max(registers_[i], other.registers_[i]);
  other.Compact();
  Compact();
  theta_ = std::min(theta_, other.theta_);
  while (!values_.empty() && values_.back() >= theta_) values_.pop_back();
  sorted_ = values_.size();
  for (uint64_t value : other.values_) {
    if (value < theta_) values_.push_back(value);
  }
  Compact();
}

NdvEstimate ColumnSketch::ThetaDistinct() const {
  Compact();
  NdvEstimate out;
  out.rows = static_cast<double>(rows_);
  if (theta_ == UINT64_MAX) {
    out.estimate = static_cast<double>(values_.size());
    out.method = "exact";
    return out;
  }
  out.estimate = static_cast<double>(values_.size()) / ThetaFraction();
  out.error = 2.0 * out.estimate / std::sqrt(static_cast<double>(kNdvThetaK - 1));
  out.method = "theta";
  return out;
}

NdvEstimate ColumnSketch::Distinct() const {
  if (Exact()) return ThetaDistinct();
  uint32_t counts[Hll::Q + 2] = {0};
  for (uint8_t value : registers_) counts[std::min<uint64_t>(value, Hll::Q + 1)]++;
  NdvEstimate out;
  out.rows = static_cast<double>(rows_);
  out.estimate = static_cast<double>(Hll::EstimateCardinality(counts));
  out.error = 2.0 * kHllRse * out.estimate;
  out.method = "hll";
  return out;
}

namespace {

// The values below `theta` in both (in a and not in b, when `difference`).
NdvEstimate SetOperation(const ColumnSketch& a, const std::vector<uint64_t>& av, uint64_t a_theta, const std::vector<uint64_t>& bv,
                         uint64_t b_theta, bool difference) {
  const uint64_t theta = std::min(a_theta, b_theta);
  std::size_t i = 0, j = 0, count = 0;
  while (i < av.size() && av[i] < theta) {
    while (j < bv.size() && bv[j] < av[i]) ++j;
    const bool both = j < bv.size() && bv[j] == av[i];
    if (both != difference) ++count;
    ++i;
  }
  NdvEstimate out;
  out.rows = static_cast<double>(a.Rows());
  if (theta == UINT64_MAX) {
    out.estimate = static_cast<double>(count);
    out.method = "exact";
    return out;
  }
  const double p = static_cast<double>(theta) / kTwoTo64;
  out.estimate = static_cast<double>(count) / p;
  // The kept values are a Bernoulli(p) sample of the set: sd = sqrt(n (1 - p) / p).
  out.error = 2.0 * std::sqrt(std::max(out.estimate, 1.0) * (1 - p) / p);
  out.method = "theta";
  return out;
}

}  // namespace

NdvEstimate ColumnSketch::Intersection(const ColumnSketch& a, const ColumnSketch& b) {
  a.Compact();
  b.Compact();
  NdvEstimate out = SetOperation(a, a.values_, a.theta_, b.values_, b.theta_, false);
  if (out.method == "exact") return out;
  // Never more than the smaller set. And where the smaller set has too few of its keys below the
  // shared theta to say anything (a small exact set against a big sketch: about p x |small| of
  // them), say "containment" with an error as large as the set, instead of a noisy 0 or 1/p.
  const double smaller = std::min(a.Distinct().estimate, b.Distinct().estimate);
  const double p = static_cast<double>(std::min(a.theta_, b.theta_)) / kTwoTo64;
  if (p * smaller < 3) {
    out.estimate = smaller;
    out.error = smaller;
    out.method = "containment (too few shared keys sampled)";
    return out;
  }
  out.estimate = std::min(out.estimate, smaller);
  out.error = std::min(out.error, smaller);
  return out;
}

NdvEstimate ColumnSketch::Difference(const ColumnSketch& a, const ColumnSketch& b) {
  a.Compact();
  b.Compact();
  return SetOperation(a, a.values_, a.theta_, b.values_, b.theta_, true);
}

std::size_t ColumnSketch::Bytes() const { return sizeof(*this) + registers_.size() + values_.capacity() * sizeof(uint64_t); }

std::string ColumnSketch::Serialize() const {
  Compact();
  std::string out(kHeader + kNdvHllRegisters + values_.size() * 8, '\0');
  char* at = out.data();
  auto put = [&](const void* data, std::size_t size) {
    std::memcpy(at, data, size);
    at += size;
  };
  const uint64_t canary = NdvCanary();
  const auto count = static_cast<uint32_t>(values_.size());
  const auto precision = static_cast<uint32_t>(kNdvHllPrecision);
  put(&kMagic, 4);
  put(&kLayout, 4);
  put(&canary, 8);
  put(&rows_, 8);
  put(&theta_, 8);
  put(&count, 4);
  put(&precision, 4);
  put(registers_.data(), kNdvHllRegisters);
  if (count) put(values_.data(), values_.size() * 8);
  return out;
}

std::optional<ColumnSketch> ColumnSketch::Parse(std::string_view blob) {
  if (blob.size() < kHeader + kNdvHllRegisters) return std::nullopt;
  const char* at = blob.data();
  auto get = [&](void* data, std::size_t size) {
    std::memcpy(data, at, size);
    at += size;
  };
  uint32_t magic = 0, layout = 0, count = 0, precision = 0;
  uint64_t canary = 0, rows = 0, theta = 0;
  get(&magic, 4);
  get(&layout, 4);
  get(&canary, 8);
  get(&rows, 8);
  get(&theta, 8);
  get(&count, 4);
  get(&precision, 4);
  if (magic != kMagic || layout != kLayout || canary != NdvCanary() || precision != kNdvHllPrecision || count > kNdvThetaK ||
      blob.size() != kHeader + kNdvHllRegisters + static_cast<std::size_t>(count) * 8) {
    return std::nullopt;
  }
  ColumnSketch sketch;
  get(sketch.registers_.data(), kNdvHllRegisters);
  for (uint8_t value : sketch.registers_) {
    if (value > Hll::Q + 1) return std::nullopt;
  }
  sketch.values_.resize(count);
  if (count) get(sketch.values_.data(), static_cast<std::size_t>(count) * 8);
  for (uint32_t i = 0; i < count; ++i) {
    if (sketch.values_[i] >= theta || (i > 0 && sketch.values_[i] <= sketch.values_[i - 1])) return std::nullopt;
  }
  sketch.sorted_ = count;
  sketch.theta_ = theta;
  sketch.rows_ = rows;
  return sketch;
}

namespace {

ColumnSketch Union(const std::vector<const ColumnSketch*>& files) {
  ColumnSketch merged;
  for (const auto* file : files) merged.Merge(*file);
  return merged;
}

// The scale a sample's distinct count is grown by (NdvOf), 1 for no sample.
double SampleScale(const SketchSet& set, double distinct, double rows, std::string* note) {
  if (set.total_files <= set.files.size() || set.files.empty()) return 1.0;
  double fraction = static_cast<double>(set.files.size()) / static_cast<double>(set.total_files);
  if (set.total_rows > 0 && rows > 0) fraction = std::min(1.0, rows / set.total_rows);
  const double unique = rows > 0 ? std::min(1.0, distinct / rows) : 1.0;
  if (note) *note = "sample " + std::to_string(set.files.size()) + "/" + std::to_string(set.total_files) + " files: ";
  return unique / std::max(fraction, 1e-9) + (1 - unique);
}

}  // namespace

// The distinct values of all `set.total_files` files, from how the sample's union grows with its
// files (each file's distinct count against the union of k): files whose values are their own
// (a key clustered by file: TPC-H's l_orderkey, each order's lines in one file) add theirs whole,
// and the whole is the files' count times a file's; files drawing from one pool of D values add
// fewer and fewer, and the whole is D(1 - (1 - d/D)^n). D is solved from the sample's union, k
// files of d values each on average: U = D(1 - (1 - d/D)^k). Nothing for one file.
std::optional<double> FileGrowthDistinct(const SketchSet& set, double union_distinct) {
  const double k = static_cast<double>(set.files.size()), n = static_cast<double>(set.total_files);
  if (k < 2 || n <= k || union_distinct <= 0) return std::nullopt;
  double sum = 0;
  for (const auto* file : set.files) sum += file->Distinct().estimate;
  const double d = sum / k;
  if (d <= 0) return std::nullopt;
  auto grown = [&](double pool, double files) { return pool * (1 - std::pow(std::max(0.0, 1 - d / pool), files)); };
  const double linear = union_distinct * n / k;  // files with values of their own
  // A union of near k files' worth: their values are their own (D unbounded).
  if (grown(linear, k) <= union_distinct) return linear;
  double low = std::max(union_distinct, d), high = linear;
  for (int i = 0; i < 100 && high - low > 1e-6 * high; ++i) {
    const double mid = (low + high) / 2;
    (grown(mid, k) < union_distinct ? low : high) = mid;
  }
  return std::min(linear, grown(high, n));
}

NdvEstimate NdvOf(const SketchSet& set) {
  const ColumnSketch merged = Union(set.files);
  NdvEstimate out = merged.Distinct();
  std::string note;
  double scale = SampleScale(set, out.estimate, out.rows, &note);
  // From the growth over the sample's files where it can be measured: the uniqueness scale above
  // takes a value's repeats to be spread over the files, and counted a clustered key 3 times
  // short (l_orderkey at SF1000: 480M of 1.5B from 64 of 755 files; TPC-H Q9's join estimated at
  // a quarter of its rows, and planned on the asking node: 62 s against 8 s).
  if (scale != 1.0 && out.estimate > 0) {
    if (const auto whole = FileGrowthDistinct(set, out.estimate)) scale = std::max(1.0, *whole / out.estimate);
  }
  if (scale != 1.0) {
    const double grown = out.estimate * scale;
    const double limit = set.total_rows > 0 ? set.total_rows : grown;
    const double scaled = std::min(grown, limit);
    out.error = std::max(out.error * scale, 0.5 * (scaled - out.estimate));
    out.rows = set.total_rows > 0 ? set.total_rows : out.rows * scale;
    out.estimate = scaled;
    out.method = note + out.method;
  }
  return out;
}

NdvEstimate OverlapOf(const SketchSet& a, const SketchSet& b) {
  const ColumnSketch ma = Union(a.files), mb = Union(b.files);
  NdvEstimate both = ColumnSketch::Intersection(ma, mb);
  const bool sampled = a.total_files > a.files.size() || b.total_files > b.files.size();
  if (!sampled) return both;
  // Containment of the smaller set's keys in the other, measured on the samples, applied to its whole count.
  const NdvEstimate da = ma.Distinct(), db = mb.Distinct();
  const bool a_smaller = NdvOf(a).estimate <= NdvOf(b).estimate;
  const NdvEstimate& sample_small = a_smaller ? da : db;
  const NdvEstimate whole_small = NdvOf(a_smaller ? a : b);
  // The other side's sample holds only its share of that side's values (a key clustered by file:
  // 64 of lineitem's 755 files hold a twelfth of its order keys, and of the 64 of orders' 192 files
  // sampled, a twelfth of their keys were found in it, not every one): what the small side's sample
  // finds there, out of that share.
  const NdvEstimate& sample_large = a_smaller ? db : da;
  const double whole_large = NdvOf(a_smaller ? b : a).estimate;
  const double covered = whole_large > 0 ? std::min(1.0, sample_large.estimate / whole_large) : 1.0;
  const double share = sample_small.estimate > 0 && covered > 0 ? std::min(1.0, both.estimate / (sample_small.estimate * covered)) : 0;
  NdvEstimate out;
  out.estimate = share * whole_small.estimate;
  out.error = std::max(whole_small.error, both.error * (sample_small.estimate > 0 ? whole_small.estimate / sample_small.estimate : 1));
  out.method = "sample containment: " + both.method;
  out.rows = whole_small.rows;
  return out;
}

std::optional<double> ShareIn(const ColumnSketch& keys, const SketchSet& set) {
  if (set.files.empty()) return std::nullopt;
  const ColumnSketch whole = Union(set.files);
  const NdvEstimate both = ColumnSketch::Intersection(keys, whole);
  if (both.method != "exact" && both.method != "theta") return std::nullopt;  // containment: nothing measured
  // Out of the same values the intersection was counted among (the theta sample of `set`).
  const NdvEstimate all = whole.ThetaDistinct();
  if (all.estimate <= 0) return std::nullopt;
  if (both.method == "theta" && both.error > 0.5 * std::max(both.estimate, 1.0)) return std::nullopt;
  const bool sampled = set.total_files > set.files.size();
  if (sampled && both.estimate <= 0) return std::nullopt;
  return std::clamp(both.estimate / all.estimate, 0.0, 1.0);
}

// The store.

NdvStore::NdvStore(dd::weak_ptr<dd::DatabaseInstance> database) : database_(std::move(database)), reserves_(!database_.expired()) {}

NdvStore::~NdvStore() {
  std::lock_guard lock(mutex_);
  EvictTo(0);
}

namespace {
std::mutex stores_mutex;
std::vector<std::pair<dd::weak_ptr<dd::DatabaseInstance>, std::shared_ptr<NdvStore>>> stores;
}  // namespace

NdvStore& NdvStore::For(dd::DatabaseInstance& database) {
  std::lock_guard lock(stores_mutex);
  // A store whose instance is gone has nothing to give back to: its reservations went with it.
  std::erase_if(stores, [](const auto& entry) { return entry.first.expired(); });
  for (const auto& [weak, store] : stores) {
    if (weak.lock().get() == &database) return *store;
  }
  auto weak = dd::weak_ptr<dd::DatabaseInstance>(database.shared_from_this());
  stores.emplace_back(weak, std::make_shared<NdvStore>(weak));
  return *stores.back().second;
}

void NdvStore::Release(int64_t bytes) {
  bytes_ -= bytes;
  if (!reserves_) return;
  if (auto database = database_.lock()) dd::BufferManager::GetBufferManager(*database).FreeReservedMemory(static_cast<dd::idx_t>(bytes));
}

void NdvStore::EvictTo(int64_t limit) {
  while (bytes_ > limit && !lru_.empty()) {
    auto& last = lru_.back();
    index_.erase(last.key);
    Release(last.bytes);
    lru_.pop_back();
  }
}

std::shared_ptr<const ColumnSketch> NdvStore::Get(const std::string& key) {
  std::lock_guard lock(mutex_);
  auto found = index_.find(key);
  if (found == index_.end()) return nullptr;
  lru_.splice(lru_.begin(), lru_, found->second);
  return found->second->sketch;
}

void NdvStore::Put(const std::string& key, ColumnSketch sketch) {
  auto shared = std::make_shared<const ColumnSketch>(std::move(sketch));
  const int64_t bytes = static_cast<int64_t>(shared->Bytes() + key.size());
  std::lock_guard lock(mutex_);
  if (auto found = index_.find(key); found != index_.end()) {
    Release(found->second->bytes);
    lru_.erase(found->second);
    index_.erase(found);
  }
  if (bytes > capacity_) return;
  EvictTo(capacity_ - bytes);
  if (reserves_) {
    auto database = database_.lock();
    if (!database) return;
    try {
      dd::BufferManager::GetBufferManager(*database).ReserveMemory(static_cast<dd::idx_t>(bytes));
    } catch (const dd::OutOfMemoryException&) {
      return;  // the pool cannot hold it: not kept
    }
  }
  bytes_ += bytes;
  lru_.push_front(Entry{key, std::move(shared), bytes});
  index_[key] = lru_.begin();
}

void NdvStore::SetCapacity(int64_t bytes) {
  std::lock_guard lock(mutex_);
  capacity_ = std::max<int64_t>(bytes, 0);
  EvictTo(capacity_);
}

int64_t NdvStore::Capacity() const {
  std::lock_guard lock(mutex_);
  return capacity_;
}

int64_t NdvStore::Bytes() const {
  std::lock_guard lock(mutex_);
  return bytes_;
}

std::size_t NdvStore::Entries() const {
  std::lock_guard lock(mutex_);
  return lru_.size();
}

void NdvStore::Clear() {
  std::lock_guard lock(mutex_);
  EvictTo(0);
}

// The SQL functions.

namespace {

struct SketchState {
  ColumnSketch* sketch;
};

struct SketchOperation {
  template <class STATE>
  static void Initialize(STATE& state) {
    state.sketch = nullptr;
  }
  template <class STATE>
  static ColumnSketch& Of(STATE& state) {
    if (!state.sketch) state.sketch = new ColumnSketch();
    return *state.sketch;
  }
  template <class STATE, class OP>
  static void Combine(const STATE& source, STATE& target, dd::AggregateInputData&) {
    if (!source.sketch) return;
    Of(target).Merge(*source.sketch);
  }
  template <class T, class STATE>
  static void Finalize(STATE& state, T& target, dd::AggregateFinalizeData& finalize) {
    const std::string blob = state.sketch ? state.sketch->Serialize() : ColumnSketch().Serialize();
    target = dd::StringVector::AddStringOrBlob(finalize.result, blob);
  }
  template <class STATE>
  static void Destroy(STATE& state, dd::AggregateInputData&) {
    delete state.sketch;
    state.sketch = nullptr;
  }
  static bool IgnoreNull() { return true; }
};

struct BuildOperation : SketchOperation {
  template <class INPUT, class STATE, class OP>
  static void Operation(STATE& state, const INPUT& hash, dd::AggregateUnaryInput&) {
    Of(state).Insert(hash);
  }
  template <class INPUT, class STATE, class OP>
  static void ConstantOperation(STATE& state, const INPUT& hash, dd::AggregateUnaryInput& input, dd::idx_t count) {
    for (dd::idx_t i = 0; i < count; ++i) Operation<INPUT, STATE, OP>(state, hash, input);
  }
};

ColumnSketch ParseOrThrow(const dd::string_t& blob) {
  auto parsed = ColumnSketch::Parse(std::string_view(blob.GetData(), blob.GetSize()));
  if (!parsed) throw dd::InvalidInputException("not an NDV sketch of this server's layout and hash");
  return std::move(*parsed);
}

struct UnionOperation : SketchOperation {
  template <class INPUT, class STATE, class OP>
  static void Operation(STATE& state, const INPUT& blob, dd::AggregateUnaryInput&) {
    Of(state).Merge(ParseOrThrow(blob));
  }
  template <class INPUT, class STATE, class OP>
  static void ConstantOperation(STATE& state, const INPUT& blob, dd::AggregateUnaryInput& input, dd::idx_t) {
    Operation<INPUT, STATE, OP>(state, blob, input);
  }
};

void Estimate(dd::DataChunk& args, dd::ExpressionState&, dd::Vector& result) {
  dd::UnaryExecutor::Execute<dd::string_t, double>(args.data[0], result, args.size(),
                                                   [](const dd::string_t& blob) { return ParseOrThrow(blob).Distinct().estimate; });
}

void Overlap(dd::DataChunk& args, dd::ExpressionState&, dd::Vector& result) {
  dd::BinaryExecutor::Execute<dd::string_t, dd::string_t, double>(
      args.data[0], args.data[1], result, args.size(), [](const dd::string_t& a, const dd::string_t& b) {
        return ColumnSketch::Intersection(ParseOrThrow(a), ParseOrThrow(b)).estimate;
      });
}

std::mutex registered_mutex;
std::vector<dd::weak_ptr<dd::DatabaseInstance>> registered;

}  // namespace

void RegisterNdvFunctions(dd::DatabaseInstance& database) {
  std::lock_guard lock(registered_mutex);
  std::erase_if(registered, [](const auto& weak) { return weak.expired(); });
  for (const auto& weak : registered) {
    if (weak.lock().get() == &database) return;
  }
  registered.push_back(dd::weak_ptr<dd::DatabaseInstance>(database.shared_from_this()));
  auto transaction = dd::CatalogTransaction::GetSystemTransaction(database);
  auto& catalog = dd::Catalog::GetSystemCatalog(database);

  auto build = dd::AggregateFunction::UnaryAggregate<SketchState, uint64_t, dd::string_t, BuildOperation>(dd::LogicalType::UBIGINT,
                                                                                                         dd::LogicalType::BLOB);
  build.SetStateDestructorCallback(dd::AggregateFunction::StateDestroy<SketchState, BuildOperation>);
  build.name = dd::Identifier("hardcharger_ndv_sketch");
  auto merge = dd::AggregateFunction::UnaryAggregate<SketchState, dd::string_t, dd::string_t, UnionOperation>(dd::LogicalType::BLOB,
                                                                                                            dd::LogicalType::BLOB);
  merge.SetStateDestructorCallback(dd::AggregateFunction::StateDestroy<SketchState, UnionOperation>);
  merge.name = dd::Identifier("hardcharger_ndv_union");
  for (auto* function : {&build, &merge}) {
    dd::CreateAggregateFunctionInfo info(*function);
    info.internal = true;
    info.on_conflict = dd::OnCreateConflict::REPLACE_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
  for (auto& function : {dd::ScalarFunction("hardcharger_ndv_estimate", {dd::LogicalType::BLOB}, dd::LogicalType::DOUBLE, Estimate),
                         dd::ScalarFunction("hardcharger_ndv_overlap", {dd::LogicalType::BLOB, dd::LogicalType::BLOB},
                                            dd::LogicalType::DOUBLE, Overlap)}) {
    dd::CreateScalarFunctionInfo info(function);
    info.internal = true;
    info.on_conflict = dd::OnCreateConflict::REPLACE_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
}

namespace {
std::mutex fillers_mutex;
std::vector<std::pair<dd::weak_ptr<dd::DatabaseInstance>, std::shared_ptr<NdvFiller>>> fillers;
}  // namespace

NdvFiller& NdvFiller::For(dd::DatabaseInstance& database) {
  std::lock_guard lock(fillers_mutex);
  std::erase_if(fillers, [](const auto& entry) { return entry.first.expired(); });
  for (const auto& [weak, filler] : fillers) {
    if (weak.lock().get() == &database) return *filler;
  }
  auto weak = dd::weak_ptr<dd::DatabaseInstance>(database.shared_from_this());
  fillers.emplace_back(weak, std::make_shared<NdvFiller>(weak));
  return *fillers.back().second;
}

void NdvFiller::StopFor(dd::DatabaseInstance& database) {
  std::shared_ptr<NdvFiller> found;
  {
    std::lock_guard lock(fillers_mutex);
    for (auto it = fillers.begin(); it != fillers.end(); ++it) {
      if (it->first.lock().get() == &database) {
        found = it->second;
        fillers.erase(it);
        break;
      }
    }
  }
  if (found) found->Stop();
}

NdvFiller::NdvFiller(dd::weak_ptr<dd::DatabaseInstance> database) : database_(std::move(database)) {
  worker_ = std::thread([this] { Run(); });
}

NdvFiller::~NdvFiller() { Stop(); }

void NdvFiller::Stop() {
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
    queue_.clear();
  }
  changed_.notify_all();
  if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) worker_.join();
}

bool NdvFiller::Enqueue(const std::string& id, Job job) {
  {
    std::lock_guard lock(mutex_);
    if (stopping_ || busy_.count(id) || queue_.size() >= kMaxQueued) return false;
    busy_.insert(id);
    queue_.emplace_back(id, std::move(job));
  }
  changed_.notify_all();
  return true;
}

bool NdvFiller::Busy(const std::string& id) const {
  std::lock_guard lock(mutex_);
  return busy_.count(id) > 0;
}

std::size_t NdvFiller::Pending() const {
  std::lock_guard lock(mutex_);
  return busy_.size();
}

bool NdvFiller::Rest(std::chrono::nanoseconds duration) {
  std::unique_lock lock(mutex_);
  return !changed_.wait_for(lock, duration, [this] { return stopping_.load(); });
}

void NdvFiller::Run() {
  for (;;) {
    std::pair<std::string, Job> next;
    {
      std::unique_lock lock(mutex_);
      changed_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
      if (stopping_) return;
      next = std::move(queue_.front());
      queue_.pop_front();
    }
    if (auto database = database_.lock()) {
      // A job that fails leaves its sketches out: the next plan asks again.
      try {
        next.second(*database, stopping_);
      } catch (...) {
      }
    }
    std::lock_guard lock(mutex_);
    busy_.erase(next.first);
  }
}

void StopNdvFiller(duckdb_v2_connection_handle connection) { NdvFiller::StopFor(*dd::capiv2::Convert(connection)->context->db); }

void RegisterNdvFunctions(duckdb_v2_connection_handle connection) {
  RegisterNdvFunctions(*dd::capiv2::Convert(connection)->context->db);
}

}  // namespace hardcharger
