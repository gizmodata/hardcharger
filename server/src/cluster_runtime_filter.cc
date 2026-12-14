#include "cluster_runtime_filter.hpp"
#include "plan/cost.hpp"

#include <duckdb.hpp>
#include <duckdb/catalog/catalog.hpp>
#include <duckdb/catalog/catalog_transaction.hpp>
#include <duckdb/common/types/hash.hpp>
#include <duckdb/common/vector_operations/binary_executor.hpp>
#include <duckdb/function/aggregate_function.hpp>
#include <duckdb/function/scalar_function.hpp>
#include <duckdb/main/capi_v2/capi_v2_internal.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/main/client_context_state.hpp>
#include <duckdb/parser/parsed_data/create_aggregate_function_info.hpp>
#include <duckdb/parser/parsed_data/create_scalar_function_info.hpp>
#include <duckdb/storage/buffer_manager.hpp>

#include <algorithm>
#include <atomic>
#include <version>
#include <bit>
#include <cmath>
#include <cstring>
#include <mutex>
#include <memory>
#include <unordered_map>

namespace hardcharger {

int64_t BloomMemoryCap(int64_t memory_bytes, int32_t threads) {
  if (memory_bytes <= 0 || threads <= 0) return kInitialBloomMaxBytes;
  const int64_t copies = 2 * int64_t{threads} + 8;
  return std::clamp(memory_bytes / 4 / copies, kInitialBloomMaxBytes, kMaxBloomBytes);
}

namespace dd = duckdb;

namespace {

constexpr uint32_t kMagic = 0x46524348;  // "HCRF" little-endian
constexpr uint32_t kLayout = 1;
constexpr uint32_t kSalt[8] = {0x47b6137bU, 0x44974d91U, 0x8824ad5bU, 0xa2b7289dU,
                               0x705495c7U, 0x2df1424bU, 0x9efc4947U, 0x5c6bfb31U};

// The false-positive rate of a split-block filter with `bits_per_key` bits a key, keys spread
// evenly over the blocks: each word has one bit of 32 set per key of its block.
double ExpectedFalsePositives(double bits_per_key) {
  if (bits_per_key <= 0) return 1.0;
  const double keys_per_block = 256.0 / bits_per_key;
  const double fill = 1.0 - std::pow(31.0 / 32.0, keys_per_block);
  return std::pow(fill, 8);
}

}  // namespace

int64_t RuntimeFilterBytes(double keys, int64_t max_bytes) {
  if (max_bytes < kRuntimeFilterMinBytes) return 0;
  const auto cap = static_cast<int64_t>(std::bit_floor(static_cast<uint64_t>(max_bytes)));
  const double wanted = std::max(keys, 1.0) * kRuntimeFilterBitsPerKey / 8;
  int64_t bytes = kRuntimeFilterMinBytes;
  while (bytes < wanted && bytes < cap) bytes *= 2;
  bytes = std::min(bytes, cap);
  if (static_cast<double>(bytes) * 8 / std::max(keys, 1.0) < kRuntimeFilterMinBitsPerKey) return 0;
  return bytes;
}

std::optional<RuntimeFilterChoice> ChooseRuntimeFilter(double probe_rows, double passing_rows, double build_rows, int tasks,
                                                       int64_t max_bytes, bool reread, double move_cost, double build_keys,
                                                       int builders) {
  if (probe_rows <= 0 || build_rows <= 0 || tasks < 1) return std::nullopt;
  RuntimeFilterChoice choice;
  // The keys: the build side's distinct keys where the estimates know them, at most its rows.
  const double keys = build_keys > 0 ? std::min(build_keys, build_rows) : build_rows;
  choice.bytes = RuntimeFilterBytes(keys, max_bytes);
  if (choice.bytes == 0) return std::nullopt;
  const double fpr = ExpectedFalsePositives(static_cast<double>(choice.bytes) * 8 / keys);
  const double matched = std::clamp(passing_rows / probe_rows, 0.0, 1.0);
  choice.pass = std::min(1.0, matched + (1.0 - matched) * fpr);
  // In seconds, at the cost model's default rates (plan/cost.hpp): the build reads its side
  // again (two values a row, and a pass), spread over the tasks that build; each of those
  // tasks' filters travels to the asking node (none when the asking node builds the only one)
  // and the merged one to every task; each moving row is tested once (a row's pass) where it
  // is. Where the filter's own stage sits on the critical path the placement prices it (its
  // latency): here only the work.
  const plan::CostModel rates;
  const int building = builders > 0 ? std::min(builders, tasks) : tasks;
  const double bytes = static_cast<double>(choice.bytes);
  const double saved = probe_rows * (1.0 - choice.pass) * move_cost;
  const double spent = (reread ? build_rows * (2 * rates.scan_row + rates.row) / building : 0.0) +
                       (building > 1 ? building * bytes / rates.gather_bytes_per_s : 0.0) +
                       tasks * bytes / rates.gather_bytes_per_s + probe_rows * rates.row / tasks;
  // The join's estimate decides what passes; estimates of key joins are rough, so the filter
  // must be expected to drop at least two rows in five.
  if (choice.pass > 0.6 || saved <= spent) return std::nullopt;
  return choice;
}

void RuntimeFilterInsert(uint32_t* words, uint64_t blocks, uint64_t hash) {
  uint32_t* block = words + ((hash >> 32) & (blocks - 1)) * 8;
  const auto key = static_cast<uint32_t>(hash);
  for (int i = 0; i < 8; ++i) block[i] |= uint32_t{1} << ((key * kSalt[i]) >> 27);
}

bool RuntimeFilterTest(const void* words, uint64_t blocks, uint64_t hash) {
  const char* block = static_cast<const char*>(words) + ((hash >> 32) & (blocks - 1)) * kRuntimeFilterBlock;
  const auto key = static_cast<uint32_t>(hash);
  for (int i = 0; i < 8; ++i) {
    uint32_t word;
    std::memcpy(&word, block + i * 4, 4);
    if (!(word & (uint32_t{1} << ((key * kSalt[i]) >> 27)))) return false;
  }
  return true;
}

double RuntimeFilterFalsePositiveRate(std::string_view words) {
  const std::size_t blocks = words.size() / kRuntimeFilterBlock;
  if (blocks == 0) return 1.0;
  double sum = 0;
  for (std::size_t b = 0; b < blocks; ++b) {
    double product = 1.0;
    for (int i = 0; i < 8; ++i) {
      uint32_t word;
      std::memcpy(&word, words.data() + b * kRuntimeFilterBlock + i * 4, 4);
      product *= std::popcount(word) / 32.0;
    }
    sum += product;
  }
  return sum / static_cast<double>(blocks);
}

uint64_t RuntimeFilterCanary() { return dd::Hash<int64_t>(int64_t{0x5eed5eed}); }

namespace {

// Relaxed atomic access to a word other threads also set bits in: std::atomic_ref where the
// library has it, the compiler's atomic builtins where it doesn't (libc++ before LLVM 19, as
// in Android NDK r28; GCC and Clang both have them).
inline uint32_t RelaxedLoad(uint32_t& word) {
#if defined(__cpp_lib_atomic_ref)
  return std::atomic_ref<uint32_t>(word).load(std::memory_order_relaxed);
#else
  return __atomic_load_n(&word, __ATOMIC_RELAXED);
#endif
}

inline void RelaxedOr(uint32_t& word, uint32_t bits) {
#if defined(__cpp_lib_atomic_ref)
  std::atomic_ref<uint32_t>(word).fetch_or(bits, std::memory_order_relaxed);
#else
  __atomic_fetch_or(&word, bits, __ATOMIC_RELAXED);
#endif
}

}  // namespace

void RuntimeFilterInsertShared(uint32_t* words, uint64_t blocks, uint64_t hash) {
  uint32_t* block = words + ((hash >> 32) & (blocks - 1)) * 8;
  const auto key = static_cast<uint32_t>(hash);
  for (int i = 0; i < 8; ++i) {
    const uint32_t bit = uint32_t{1} << ((key * kSalt[i]) >> 27);
    // Most bits are set already once a filter fills: a read is cheaper than a locked OR.
    if (!(RelaxedLoad(block[i]) & bit)) RelaxedOr(block[i], bit);
  }
}

namespace {

std::string Blob(const char* words, uint64_t blocks) {
  const uint64_t canary = RuntimeFilterCanary();
  std::string out(kRuntimeFilterHeader + blocks * kRuntimeFilterBlock, '\0');
  std::memcpy(out.data(), &kMagic, 4);
  std::memcpy(out.data() + 4, &kLayout, 4);
  std::memcpy(out.data() + 8, &canary, 8);
  if (blocks) std::memcpy(out.data() + kRuntimeFilterHeader, words, blocks * kRuntimeFilterBlock);
  return out;
}

}  // namespace

std::string RuntimeFilterBlob(const uint32_t* words, uint64_t blocks) {
  if (words == nullptr || blocks == 0) return Blob(nullptr, 0);
  const char* bytes = reinterpret_cast<const char*>(words);
  // As the SQL build: a filter so full it lets most rows through is not worth its test.
  if (RuntimeFilterFalsePositiveRate(std::string_view(bytes, blocks * kRuntimeFilterBlock)) > 0.25) return Blob(nullptr, 0);
  return Blob(bytes, blocks);
}

std::optional<std::string> MergeRuntimeFilterBlobs(const std::vector<std::optional<std::string>>& filters) {
  std::optional<std::string> merged;  // the header and the OR of the words so far
  for (const auto& filter : filters) {
    if (!filter) continue;
    uint32_t magic = 0, layout = 0;
    uint64_t canary = 0;
    const uint64_t body = filter->size() >= kRuntimeFilterHeader ? filter->size() - kRuntimeFilterHeader : 0;
    if (filter->size() >= kRuntimeFilterHeader) {
      std::memcpy(&magic, filter->data(), 4);
      std::memcpy(&layout, filter->data() + 4, 4);
      std::memcpy(&canary, filter->data() + 8, 8);
    }
    const bool usable = filter->size() >= kRuntimeFilterHeader && magic == kMagic && layout == kLayout && body > 0 &&
                        body % kRuntimeFilterBlock == 0 && std::has_single_bit(body / kRuntimeFilterBlock) &&
                        canary == RuntimeFilterCanary();
    if (!usable || (merged && merged->size() != filter->size())) return Blob(nullptr, 0);
    if (!merged) {
      merged = *filter;
      continue;
    }
    for (uint64_t at = kRuntimeFilterHeader; at < filter->size(); at += 4) {
      uint32_t have, more;
      std::memcpy(&have, merged->data() + at, 4);
      std::memcpy(&more, filter->data() + at, 4);
      have |= more;
      std::memcpy(merged->data() + at, &have, 4);
    }
  }
  // The OR of the tasks' filters fills more than each did: as the SQL merge, too full passes all.
  if (merged && RuntimeFilterFalsePositiveRate(std::string_view(*merged).substr(kRuntimeFilterHeader)) > 0.25) return Blob(nullptr, 0);
  return merged;
}

std::string RuntimeFilterBuildSql(const std::string& rows_sql, const std::string& hash_sql, const std::vector<std::string>& keys,
                                  int64_t bytes) {
  std::string where;
  for (const auto& key : keys) where += (where.empty() ? " WHERE " : " AND ") + std::string("(") + key + ") IS NOT NULL";
  return "SELECT hardcharger_runtime_filter_build(" + hash_sql + ", " + std::to_string(bytes) + ") AS f FROM (" + rows_sql +
         ") AS __hc_build" + where;
}

std::string RuntimeFilterMergeSql(const std::string& filters_sql) {
  return "SELECT hardcharger_runtime_filter_merge(f) AS f FROM (" + filters_sql + ") AS __hc_filters";
}

std::string RuntimeFilterProbeSql(const std::string& filter_sql, const std::string& hash_sql) {
  // The scalar subquery gives the rows it is tested against a small number, not the filter: its
  // value is a column of those rows, copied with them (cluster_runtime_filter.hpp, Memory).
  return "hardcharger_runtime_filter_contains((SELECT hardcharger_runtime_filter_keep(f) FROM (" + filter_sql + ") AS __hc_filter(f)), " +
         hash_sql + ")";
}

namespace {

// A filter being built: its words in the buffer pool, pinned while the aggregate holds them.
struct Words {
  dd::BufferHandle handle;
  uint32_t* data = nullptr;
  uint64_t blocks = 0;
};

struct FilterState {
  Words* words;     // null: no key yet
  bool pass_all;    // the filter gave up (no memory, or it was given an all-pass filter)
  bool any;         // some input was seen (merge: a non-NULL filter)
};

struct FilterBindData final : dd::FunctionData {
  dd::BufferManager* buffers = nullptr;
  explicit FilterBindData(dd::BufferManager* b) : buffers(b) {}
  dd::unique_ptr<dd::FunctionData> Copy() const override { return dd::make_uniq<FilterBindData>(buffers); }
  bool Equals(const dd::FunctionData& other) const override { return buffers == other.Cast<FilterBindData>().buffers; }
};

dd::unique_ptr<dd::FunctionData> BindFilter(dd::BindAggregateFunctionInput& input) {
  return dd::make_uniq<FilterBindData>(&dd::BufferManager::GetBufferManager(input.GetClientContext()));
}

// The words of `blocks` blocks for `state`, zeroed; false (and the state passes all) when the
// buffer pool cannot give them.
bool Allocate(FilterState& state, dd::AggregateInputData& input, uint64_t blocks) {
  if (state.pass_all) return false;
  if (state.words) return true;
  auto& bind = input.bind_data->Cast<FilterBindData>();
  auto words = std::make_unique<Words>();
  try {
    words->handle = bind.buffers->Allocate(dd::MemoryTag::HASH_TABLE, blocks * kRuntimeFilterBlock, false);
  } catch (const dd::OutOfMemoryException&) {
    state.pass_all = true;
    return false;
  }
  words->data = reinterpret_cast<uint32_t*>(words->handle.GetDataMutable());
  words->blocks = blocks;
  std::memset(words->data, 0, blocks * kRuntimeFilterBlock);
  state.words = words.release();
  return true;
}

void Release(FilterState& state) {
  delete state.words;
  state.words = nullptr;
}

void OrInto(FilterState& target, const void* words, uint64_t blocks) {
  if (target.words->blocks != blocks) throw dd::InvalidInputException("runtime filters of different sizes cannot be merged");
  const auto* bytes = static_cast<const char*>(words);
  for (uint64_t i = 0; i < blocks * 8; ++i) {
    uint32_t word;
    std::memcpy(&word, bytes + i * 4, 4);
    target.words->data[i] |= word;
  }
}

struct FilterOperation {
  template <class STATE>
  static void Initialize(STATE& state) {
    state.words = nullptr;
    state.pass_all = false;
    state.any = false;
  }

  template <class STATE, class OP>
  static void Combine(const STATE& source, STATE& target, dd::AggregateInputData& input) {
    target.any = target.any || source.any;
    if (target.pass_all) return;
    if (source.pass_all) {
      target.pass_all = true;
      Release(target);
      return;
    }
    if (!source.words) return;
    if (!target.words) {
      if (!Allocate(target, input, source.words->blocks)) {
        Release(target);
        return;
      }
    }
    OrInto(target, source.words->data, source.words->blocks);
  }

  template <class T, class STATE>
  static void Finalize(STATE& state, T& target, dd::AggregateFinalizeData& finalize) {
    if (!state.any) {
      finalize.ReturnNull();
      return;
    }
    const uint64_t canary = RuntimeFilterCanary();
    // A filter so full it lets most rows through is not worth its test: pass all instead.
    bool pass_all = state.pass_all || !state.words;
    if (!pass_all) {
      const std::string_view words(reinterpret_cast<const char*>(state.words->data), state.words->blocks * kRuntimeFilterBlock);
      pass_all = RuntimeFilterFalsePositiveRate(words) > 0.25;
    }
    const uint64_t blocks = pass_all ? 0 : state.words->blocks;
    target = dd::StringVector::EmptyString(finalize.result, kRuntimeFilterHeader + blocks * kRuntimeFilterBlock);
    auto* out = target.GetDataWriteable();
    std::memcpy(out, &kMagic, 4);
    std::memcpy(out + 4, &kLayout, 4);
    std::memcpy(out + 8, &canary, 8);
    if (blocks) std::memcpy(out + kRuntimeFilterHeader, state.words->data, blocks * kRuntimeFilterBlock);
    target.Finalize();
  }

  template <class STATE>
  static void Destroy(STATE& state, dd::AggregateInputData&) {
    Release(state);
  }

  static bool IgnoreNull() { return true; }
};

// hardcharger_runtime_filter_build(hash, bytes): the filter of the hashes, of `bytes` bytes.
struct BuildOperation : FilterOperation {
  template <class A, class B, class STATE, class OP>
  static void Operation(STATE& state, const A& hash, const B& bytes, dd::AggregateBinaryInput& input) {
    state.any = true;
    if (!state.words) {
      if (bytes < static_cast<int64_t>(kRuntimeFilterBlock) || !std::has_single_bit(static_cast<uint64_t>(bytes))) {
        throw dd::InvalidInputException("hardcharger_runtime_filter_build: the size is a power of two of bytes, at least 32");
      }
      if (!Allocate(state, input.input, static_cast<uint64_t>(bytes) / kRuntimeFilterBlock)) return;
    }
    RuntimeFilterInsert(state.words->data, state.words->blocks, hash);
  }
};

// The words of a filter BLOB, or why it is not one. `blocks` 0: it passes every row.
struct Parsed {
  const char* words = nullptr;  // not necessarily aligned: read with memcpy
  uint64_t blocks = 0;
  bool pass_all = false;
};

Parsed Parse(const dd::string_t& blob) {
  const auto size = blob.GetSize();
  const char* data = blob.GetData();
  uint32_t magic = 0, layout = 0;
  uint64_t canary = 0;
  if (size < kRuntimeFilterHeader) throw dd::InvalidInputException("not a runtime filter");
  std::memcpy(&magic, data, 4);
  std::memcpy(&layout, data + 4, 4);
  std::memcpy(&canary, data + 8, 8);
  const uint64_t body = size - kRuntimeFilterHeader;
  if (magic != kMagic || layout != kLayout || body % kRuntimeFilterBlock != 0 ||
      (body > 0 && !std::has_single_bit(body / kRuntimeFilterBlock))) {
    throw dd::InvalidInputException("not a runtime filter of this server's layout");
  }
  Parsed parsed;
  // Built by a DuckDB whose hash() differs from this one's: its bits say nothing here.
  if (body == 0 || canary != RuntimeFilterCanary()) {
    parsed.pass_all = true;
    return parsed;
  }
  parsed.words = data + kRuntimeFilterHeader;
  parsed.blocks = body / kRuntimeFilterBlock;
  return parsed;
}

// hardcharger_runtime_filter_merge(filter): the OR of the tasks' filters. NULL filters (a task
// with no keys) add nothing; an all-pass filter makes the result one.
struct MergeOperation : FilterOperation {
  template <class INPUT, class STATE, class OP>
  static void Operation(STATE& state, const INPUT& blob, dd::AggregateUnaryInput& input) {
    state.any = true;
    if (state.pass_all) return;
    const Parsed parsed = Parse(blob);
    if (parsed.pass_all) {
      state.pass_all = true;
      Release(state);
      return;
    }
    if (!Allocate(state, input.input, parsed.blocks)) return;
    OrInto(state, parsed.words, parsed.blocks);
  }

  template <class INPUT, class STATE, class OP>
  static void ConstantOperation(STATE& state, const INPUT& blob, dd::AggregateUnaryInput& input, dd::idx_t) {
    Operation<INPUT, STATE, OP>(state, blob, input);
  }
};

// The filters a statement's probes test, kept in its connection for as long as the statement runs
// (hardcharger_runtime_filter_keep), each under a number that hardcharger_runtime_filter_contains
// is given: the words once, in the buffer pool, whatever number of threads and chunks test them.
struct KeptFilter {
  dd::BufferHandle handle;
  const void* words = nullptr;
  uint64_t blocks = 0;
  bool pass_all = false;
};

constexpr const char* kKeptFiltersName = "hardcharger_runtime_filters";

class KeptFilters : public dd::ClientContextState {
 public:
  uint64_t Keep(dd::ClientContext& context, const dd::string_t& blob) {
    const Parsed parsed = Parse(blob);
    auto filter = std::make_shared<KeptFilter>();
    filter->pass_all = parsed.pass_all;
    if (!filter->pass_all) {
      const uint64_t bytes = parsed.blocks * kRuntimeFilterBlock;
      try {
        filter->handle = dd::BufferManager::GetBufferManager(context).Allocate(dd::MemoryTag::HASH_TABLE, bytes, false);
        std::memcpy(filter->handle.GetDataMutable(), parsed.words, bytes);
        filter->words = filter->handle.GetDataMutable();
        filter->blocks = parsed.blocks;
      } catch (const dd::OutOfMemoryException&) {
        // The pool cannot give the words: every row passes, as where a filter cannot be built.
        filter->pass_all = true;
      }
    }
    std::lock_guard lock(mutex_);
    filters_[++last_] = std::move(filter);
    return last_;
  }

  std::shared_ptr<const KeptFilter> Get(uint64_t number) {
    std::lock_guard lock(mutex_);
    auto found = filters_.find(number);
    return found == filters_.end() ? nullptr : found->second;
  }

  void QueryEnd() override {
    std::lock_guard lock(mutex_);
    filters_.clear();
  }

 private:
  std::mutex mutex_;
  std::unordered_map<uint64_t, std::shared_ptr<const KeptFilter>> filters_;
  uint64_t last_ = 0;
};

void Keep(dd::DataChunk& args, dd::ExpressionState& state, dd::Vector& result) {
  auto& context = state.GetContext();
  auto kept = context.registered_state->GetOrCreate<KeptFilters>(kKeptFiltersName);
  dd::UnaryExecutor::Execute<dd::string_t, uint64_t>(args.data[0], result, args.size(),
                                                     [&](const dd::string_t& blob) { return kept->Keep(context, blob); });
}

void Contains(dd::DataChunk& args, dd::ExpressionState& state, dd::Vector& result) {
  // The filter is one for the whole statement (a scalar subquery's number): looked up once a chunk.
  auto kept = state.GetContext().registered_state->Get<KeptFilters>(kKeptFiltersName);
  uint64_t last = 0;
  std::shared_ptr<const KeptFilter> filter;
  dd::BinaryExecutor::Execute<uint64_t, uint64_t, bool>(args.data[0], args.data[1], result, args.size(), [&](uint64_t number, uint64_t hash) {
    if (!filter || number != last) {
      filter = kept ? kept->Get(number) : nullptr;
      if (!filter) throw dd::InvalidInputException("not a runtime filter kept for this statement");
      last = number;
    }
    return filter->pass_all || RuntimeFilterTest(filter->words, filter->blocks, hash);
  });
}

// The instances the functions are in: an instance gone and another at its address is new.
std::mutex registered_mutex;
std::vector<dd::weak_ptr<dd::DatabaseInstance>> registered;

}  // namespace

void RegisterRuntimeFilterFunctions(dd::DatabaseInstance& database) {
  std::lock_guard lock(registered_mutex);
  std::erase_if(registered, [](const auto& weak) { return weak.expired(); });
  for (const auto& weak : registered) {
    if (weak.lock().get() == &database) return;
  }
  registered.push_back(dd::weak_ptr<dd::DatabaseInstance>(database.shared_from_this()));
  auto transaction = dd::CatalogTransaction::GetSystemTransaction(database);
  auto& catalog = dd::Catalog::GetSystemCatalog(database);

  auto build = dd::AggregateFunction::BinaryAggregate<FilterState, uint64_t, int64_t, dd::string_t, BuildOperation>(
      dd::LogicalType::UBIGINT, dd::LogicalType::BIGINT, dd::LogicalType::BLOB);
  build.SetStateDestructorCallback(dd::AggregateFunction::StateDestroy<FilterState, BuildOperation>);
  build.SetBindCallback(BindFilter);
  build.name = dd::Identifier("hardcharger_runtime_filter_build");
  auto merge = dd::AggregateFunction::UnaryAggregate<FilterState, dd::string_t, dd::string_t, MergeOperation>(
      dd::LogicalType::BLOB, dd::LogicalType::BLOB);
  merge.SetBindCallback(BindFilter);
  merge.name = dd::Identifier("hardcharger_runtime_filter_merge");
  for (auto* function : {&build, &merge}) {
    dd::CreateAggregateFunctionInfo info(*function);
    info.internal = true;
    info.on_conflict = dd::OnCreateConflict::REPLACE_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }

  dd::ScalarFunction contains("hardcharger_runtime_filter_contains", {dd::LogicalType::UBIGINT, dd::LogicalType::UBIGINT},
                              dd::LogicalType::BOOLEAN, Contains);
  // Never folded into a plan: the number it gives is this run's.
  dd::ScalarFunction keep("hardcharger_runtime_filter_keep", {dd::LogicalType::BLOB}, dd::LogicalType::UBIGINT, Keep);
  keep.SetStability(dd::FunctionStability::VOLATILE);
  for (auto* function : {&contains, &keep}) {
    dd::CreateScalarFunctionInfo info(std::move(*function));
    info.internal = true;
    info.on_conflict = dd::OnCreateConflict::REPLACE_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
}

void RegisterRuntimeFilterFunctions(duckdb_v2_connection_handle connection) {
  RegisterRuntimeFilterFunctions(*dd::capiv2::Convert(connection)->context->db);
}

}  // namespace hardcharger
