#include "exchange_operators.hpp"

#include "cluster_runtime_filter.hpp"

#include <algorithm>
#include <cstring>
#include <bit>
#include <atomic>
#include <cctype>
#include <map>
#include <mutex>
#include <stdexcept>

#include <set>
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"
#include "duckdb/storage/statistics/node_statistics.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

namespace hardcharger::exchange {

namespace dd = duckdb;

namespace {

constexpr const char* kSinkSetting = "hardcharger_exchange_sink";

struct Attachment {
  ExchangeNode* node = nullptr;
  std::map<std::string, SinkSpec> sinks;  // by "<statement>/<exchange>"
  // Of those, the ones a statement was wrapped in (it sends, or failed sending), and why a statement of the
  // stage's session was not: its columns were other than the exchange's.
  std::set<std::string> started;
  std::map<std::string, std::string> unlike;
};
std::mutex attachments_mutex;
std::map<dd::DatabaseInstance*, Attachment> attachments;

ExchangeKey ParseKey(const std::string& text) {
  const auto slash = text.rfind('/');
  if (slash == std::string::npos || slash == 0 || slash + 1 == text.size())
    throw dd::InvalidInputException("exchange key '%s' is not <statement>/<exchange>", text);
  ExchangeKey key;
  key.statement = text.substr(0, slash);
  key.exchange = static_cast<uint32_t>(std::stoul(text.substr(slash + 1)));
  return key;
}

// ---------------------------------------------------------------------------------------------------------------
// The access gate: which statements' exchanges this connection may use. Only server code inserts it.

constexpr const char* kStageStateName = "hardcharger_exchange_stage";

class StageState : public dd::ClientContextState {
 public:
  std::mutex mutex;
  std::set<std::string> statements;
  std::set<std::string> sinks_used;  // "<statement>/<n>": a stage session produces into a sink once
  // Each stage query produces into one outbound. DuckDB destroys its physical sink before
  // QueryEnd supplies the error. Keep the unfinished outbound until we can tell its readers why.
  std::shared_ptr<Outbound> producing;

  void QueryEnd(dd::ClientContext&, dd::optional_ptr<dd::ErrorData> error) override {
    std::shared_ptr<Outbound> unfinished;
    {
      std::lock_guard lock(mutex);
      unfinished.swap(producing);
    }
    if (unfinished) {
      unfinished->Cancel(error && error->HasError() ? error->Message() : "the producing statement ended before its final frame");
    }
  }
};

// The exchanges a planning session has declared (DeclarePlannedExchange): what their scans bind to there.
constexpr const char* kPlannedStateName = "hardcharger_exchange_planned";

class PlannedState : public dd::ClientContextState {
 public:
  struct Columns {
    dd::vector<dd::LogicalType> types;
    std::vector<std::string> names;
  };
  std::mutex mutex;
  std::map<std::string, Columns> exchanges;  // by "<statement>/<n>"
};

bool ConsumeSink(dd::ClientContext& context, const std::string& key) {
  auto state = context.registered_state->Get<StageState>(kStageStateName);
  if (!state) return false;
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->sinks_used.insert(key).second;
}

// SET hardcharger_exchange_sink: refused (whatever its scope) unless the setting session is a stage session of
// the exchange's statement. '' (RESET) is always allowed.
void SinkSettingGate(dd::ClientContext& context, dd::SetScope, dd::Value& parameter) {
  if (parameter.IsNull()) return;
  const auto text = parameter.ToString();
  if (text.empty()) return;
  RequireExchangeStage(context, ParseKey(text).statement, std::string("SET ") + kSinkSetting);
}

// ---------------------------------------------------------------------------------------------------------------
// Sink

class ExchangeSinkGlobal : public dd::GlobalSinkState {
 public:
  explicit ExchangeSinkGlobal(std::shared_ptr<Outbound> out) : outbound(std::move(out)) {}
  std::shared_ptr<Outbound> outbound;
  // SinkSpec::filter_bytes: the words every thread ORs its keys' bits into (no words: it passes every row).
  dd::BufferHandle filter;
  uint32_t* words = nullptr;
  uint64_t blocks = 0;
  std::atomic<bool> any_key{false};
};

struct PartitionBuffer {
  std::unique_ptr<dd::DataChunk> rows;  // < STANDARD_VECTOR_SIZE rows not yet serialized
  std::unique_ptr<dd::MemoryStream> bytes;
  uint64_t rows_in_bytes = 0;
};

struct ReadyFrame {
  uint32_t partition;
  std::shared_ptr<const std::string> payload;
  uint64_t rows;
};

class ExchangeSinkLocal : public dd::LocalSinkState {
 public:
  ExchangeSinkLocal(dd::ClientContext& context, const dd::vector<dd::LogicalType>& types, uint32_t partitions)
      : allocator(dd::Allocator::Get(context)), types(types), hashes(dd::LogicalType::HASH), buffers(partitions),
        partition_of(STANDARD_VECTOR_SIZE), counts(partitions), starts(partitions + 1), order(STANDARD_VECTOR_SIZE) {
    input.InitializeEmpty(types);
  }
  dd::Allocator& allocator;
  dd::vector<dd::LogicalType> types;
  dd::DataChunk input;  // the stage columns, referenced from the child's chunk
  dd::Vector hashes;
  std::vector<PartitionBuffer> buffers;
  std::vector<uint32_t> partition_of;
  std::vector<uint32_t> counts;
  std::vector<uint32_t> starts;
  dd::SelectionVector order;
  std::deque<ReadyFrame> ready;
  uint64_t buffered = 0;  // serialized bytes not yet framed
  bool absorbed = false;  // the chunk being re-pushed after BLOCKED is already in the buffers
};

class PhysicalExchangeSink : public dd::PhysicalOperator {
 public:
  PhysicalExchangeSink(dd::PhysicalPlan& plan, SinkSpec spec, ExchangeNode* node, std::vector<dd::idx_t> columns,
                       dd::vector<dd::LogicalType> column_types, dd::idx_t cardinality)
      : PhysicalOperator(plan, dd::PhysicalOperatorType::EXTENSION, column_types, cardinality),
        spec_(std::move(spec)), node_(node), columns_(std::move(columns)), column_types_(std::move(column_types)) {}

  dd::string GetName() const override { return "EXCHANGE_SINK"; }
  dd::InsertionOrderPreservingMap<dd::string> ParamsToString() const override {
    dd::InsertionOrderPreservingMap<dd::string> result;
    result["Exchange"] = spec_.exchange.key.ToString();
    result["Partitions"] = std::to_string(spec_.exchange.partitions);
    return result;
  }

  bool IsSink() const override { return true; }
  bool ParallelSink() const override { return true; }
  bool IsSource() const override { return true; }

  dd::unique_ptr<dd::GlobalSinkState> GetGlobalSinkState(dd::ClientContext& context) const override {
    auto out = node_->OpenOutbound(spec_.exchange, spec_.retain);
    auto state = context.registered_state->GetOrCreate<StageState>(kStageStateName);
    {
      std::lock_guard lock(state->mutex);
      state->producing = out;
    }
    auto global = dd::make_uniq<ExchangeSinkGlobal>(std::move(out));
    if (Filters()) {
      try {
        global->filter = dd::BufferManager::GetBufferManager(context).Allocate(dd::MemoryTag::HASH_TABLE, spec_.filter_bytes, false);
        global->words = reinterpret_cast<uint32_t*>(global->filter.GetDataMutable());
        global->blocks = spec_.filter_bytes / kRuntimeFilterBlock;
        std::memset(global->words, 0, spec_.filter_bytes);
      } catch (const dd::OutOfMemoryException&) {
        global->words = nullptr;  // the filter gives up: every row passes it
      }
    }
    return global;
  }
  dd::unique_ptr<dd::LocalSinkState> GetLocalSinkState(dd::ExecutionContext& context) const override {
    return dd::make_uniq<ExchangeSinkLocal>(context.client, column_types_, spec_.exchange.partitions);
  }

  dd::SinkResultType Sink(dd::ExecutionContext&, dd::DataChunk& chunk, dd::OperatorSinkInput& input) const override {
    auto& g = input.global_state.Cast<ExchangeSinkGlobal>();
    auto& l = input.local_state.Cast<ExchangeSinkLocal>();
    if (!l.absorbed) Scatter(g, l, chunk);
    if (!Drain(g, l, &input.interrupt_state)) {
      l.absorbed = true;
      return dd::SinkResultType::BLOCKED;
    }
    l.absorbed = false;
    return dd::SinkResultType::NEED_MORE_INPUT;
  }

  dd::SinkCombineResultType Combine(dd::ExecutionContext&, dd::OperatorSinkCombineInput& input) const override {
    auto& g = input.global_state.Cast<ExchangeSinkGlobal>();
    auto& l = input.local_state.Cast<ExchangeSinkLocal>();
    for (uint32_t p = 0; p < l.buffers.size(); ++p) Frame(l, p, true);
    if (!Drain(g, l, &input.interrupt_state)) return dd::SinkCombineResultType::BLOCKED;
    return dd::SinkCombineResultType::FINISHED;
  }

  dd::SinkFinalizeType Finalize(dd::Pipeline&, dd::Event&, dd::ClientContext& context,
                                dd::OperatorSinkFinalizeInput& input) const override {
    auto& g = input.global_state.Cast<ExchangeSinkGlobal>();
    if (Filters() && spec_.filter_done) {
      // Before the final frames: whoever waits for this stage's end finds its filter there.
      spec_.filter_done(!g.any_key.load() ? std::nullopt
                                          : std::optional<std::string>(RuntimeFilterBlob(g.words, g.words ? g.blocks : 0)));
    }
    g.outbound->Finish();
    auto state = context.registered_state->Get<StageState>(kStageStateName);
    std::lock_guard lock(state->mutex);
    state->producing.reset();
    return dd::SinkFinalizeType::READY;
  }

  dd::SourceResultType GetDataInternal(dd::ExecutionContext&, dd::DataChunk& chunk,
                                       dd::OperatorSourceInput&) const override {
    // The statement keeps its own result columns and answers no rows (the optimizer hook must not change the
    // statement's shape); what was sent is on the Outbound (rows_sent, counts).
    chunk.SetCardinalityUnsafe(0);
    return dd::SourceResultType::FINISHED;
  }

 private:
  // Hash once, group the rows by partition (counting sort into one selection), append each group to its buffer.
  bool Filters() const {
    return spec_.filter_bytes >= kRuntimeFilterBlock && std::has_single_bit(spec_.filter_bytes) && !spec_.broadcast;
  }

  // The filter of the chunk's keys: their partitioning hashes (hash(k0, k1, ...)), rows with a NULL key left out
  // (a NULL key matches nothing on the other side).
  void AddToFilter(ExchangeSinkGlobal& g, ExchangeSinkLocal& l, const dd::hash_t* hashes, dd::idx_t count) const {
    std::vector<dd::UnifiedVectorFormat> keys(spec_.keys.size());
    bool nullable = false;
    for (size_t k = 0; k < spec_.keys.size(); ++k) {
      l.input.data[spec_.keys[k]].ToUnifiedFormat(keys[k]);
      nullable = nullable || !keys[k].validity.CannotHaveNull();
    }
    bool any = false;
    for (dd::idx_t i = 0; i < count; ++i) {
      if (nullable) {
        bool valid = true;
        for (const auto& key : keys) valid = valid && key.validity.RowIsValid(key.sel->get_index(i));
        if (!valid) continue;
      }
      any = true;
      if (g.words) RuntimeFilterInsertShared(g.words, g.blocks, hashes[i]);
    }
    if (any && !g.any_key.load(std::memory_order_relaxed)) g.any_key.store(true);
  }

  void Scatter(ExchangeSinkGlobal& g, ExchangeSinkLocal& l, dd::DataChunk& chunk) const {
    const auto count = chunk.size();
    if (count == 0) return;
    l.input.Reset();
    for (size_t i = 0; i < columns_.size(); ++i) l.input.data[i].Reference(chunk.data[columns_[i]]);
    l.input.SetCardinalityUnsafe(count);
    const auto partitions = spec_.exchange.partitions;
    if (spec_.broadcast) {
      // Every partition (one per receiving node) gets every row.
      for (uint32_t p = 0; p < partitions; ++p) {
        dd::idx_t done = 0;
        auto& buf = l.buffers[p];
        while (done < count) {
          if (!buf.rows) {
            buf.rows = std::make_unique<dd::DataChunk>();
            buf.rows->Initialize(l.allocator, l.types);
          }
          const auto take = std::min<dd::idx_t>(STANDARD_VECTOR_SIZE - buf.rows->size(), count - done);
          for (dd::idx_t i = 0; i < take; ++i) l.order.set_index(i, done + i);
          buf.rows->Append(l.input, l.order, take);
          done += take;
          if (buf.rows->size() == STANDARD_VECTOR_SIZE) Serialize(l, p);
        }
      }
      FrameEarly(l);
      return;
    }
    PartitionHash(l.input, spec_.keys, l.hashes);
    l.hashes.Flatten();
    auto hashes = dd::FlatVector::GetData<dd::hash_t>(l.hashes);
    if (Filters()) AddToFilter(g, l, hashes, count);
    std::fill(l.counts.begin(), l.counts.end(), 0);
    for (dd::idx_t i = 0; i < count; ++i) {
      const auto p = PartitionOf(hashes[i], partitions);
      l.partition_of[i] = p;
      l.counts[p]++;
    }
    l.starts[0] = 0;
    for (uint32_t p = 0; p < partitions; ++p) l.starts[p + 1] = l.starts[p] + l.counts[p];
    {
      auto fill = l.starts;  // copy: positions to write
      for (dd::idx_t i = 0; i < count; ++i) l.order.set_index(fill[l.partition_of[i]]++, i);
    }
    for (uint32_t p = 0; p < partitions; ++p) {
      dd::idx_t done = 0;
      const dd::idx_t n = l.counts[p];
      auto& buf = l.buffers[p];
      while (done < n) {
        if (!buf.rows) {
          buf.rows = std::make_unique<dd::DataChunk>();
          buf.rows->Initialize(l.allocator, l.types);
        }
        const auto room = STANDARD_VECTOR_SIZE - buf.rows->size();
        const auto take = std::min<dd::idx_t>(room, n - done);
        dd::SelectionVector sel(l.order.data() + l.starts[p] + done, take);
        buf.rows->Append(l.input, sel, take);
        done += take;
        if (buf.rows->size() == STANDARD_VECTOR_SIZE) Serialize(l, p);
      }
    }
    FrameEarly(l);
  }

  // Too much held by this thread: frames the largest buffers early.
  void FrameEarly(ExchangeSinkLocal& l) const {
    if (l.buffered <= spec_.thread_buffer_bytes) return;
    const auto partitions = spec_.exchange.partitions;
    while (l.buffered > spec_.thread_buffer_bytes / 2) {
      uint32_t largest = 0;
      uint64_t size = 0;
      for (uint32_t p = 0; p < partitions; ++p) {
        auto s = l.buffers[p].bytes ? l.buffers[p].bytes->GetPosition() : 0;
        if (s > size) size = s, largest = p;
      }
      if (size == 0) break;
      Frame(l, largest, false);
    }
  }

  void Serialize(ExchangeSinkLocal& l, uint32_t p) const {
    auto& buf = l.buffers[p];
    if (!buf.rows || buf.rows->size() == 0) return;
    if (!buf.bytes) buf.bytes = std::make_unique<dd::MemoryStream>(64 * 1024);
    const auto before = buf.bytes->GetPosition();
    AppendChunk(*buf.bytes, *buf.rows);
    l.buffered += buf.bytes->GetPosition() - before;
    buf.rows_in_bytes += buf.rows->size();
    buf.rows->Reset();
    if (buf.bytes->GetPosition() >= spec_.frame_bytes) Frame(l, p, false);
  }

  // Moves partition p's serialized rows (and, when `all`, its unserialized tail) into a ready frame.
  void Frame(ExchangeSinkLocal& l, uint32_t p, bool all) const {
    auto& buf = l.buffers[p];
    if (all && buf.rows && buf.rows->size() > 0) {
      if (!buf.bytes) buf.bytes = std::make_unique<dd::MemoryStream>(64 * 1024);
      const auto before = buf.bytes->GetPosition();
      AppendChunk(*buf.bytes, *buf.rows);
      l.buffered += buf.bytes->GetPosition() - before;
      buf.rows_in_bytes += buf.rows->size();
      buf.rows->Reset();
    }
    if (!buf.bytes || buf.bytes->GetPosition() == 0) return;
    const auto size = buf.bytes->GetPosition();
    l.ready.push_back(ReadyFrame{
        p, std::make_shared<const std::string>(reinterpret_cast<const char*>(buf.bytes->GetData()), size),
        buf.rows_in_bytes});
    l.buffered -= size;
    buf.bytes->Rewind();
    buf.rows_in_bytes = 0;
  }

  bool Drain(ExchangeSinkGlobal& g, ExchangeSinkLocal& l, const dd::InterruptState* waker) const {
    while (!l.ready.empty()) {
      auto& f = l.ready.front();
      if (!g.outbound->TrySend(f.partition, f.payload, f.rows, waker->CanCallback() ? waker : nullptr)) {
        if (!waker->CanCallback()) {
          // no task to park (a synchronous path): wait here, the outbound wakes on credit or cancel
          g.outbound->SendBlocking(f.partition, f.payload, f.rows, nullptr);
          l.ready.pop_front();
          continue;
        }
        return false;
      }
      l.ready.pop_front();
    }
    return true;
  }

  SinkSpec spec_;
  ExchangeNode* node_;
  std::vector<dd::idx_t> columns_;
  dd::vector<dd::LogicalType> column_types_;
};

// ---------------------------------------------------------------------------------------------------------------
// Logical node

struct LogicalExchangeSink : public dd::LogicalExtensionOperator {
  LogicalExchangeSink(SinkSpec spec, ExchangeNode* node, dd::unique_ptr<dd::LogicalOperator> child)
      : spec_(std::move(spec)), node_(node) {
    child->ResolveOperatorTypes();
    auto bindings = child->GetColumnBindings();
    for (size_t i = 0; i < bindings.size(); ++i)
      expressions.push_back(dd::make_uniq<dd::BoundColumnRefExpression>(child->types[i], bindings[i]));
    children.push_back(std::move(child));
  }

  dd::PhysicalOperator& CreatePlan(dd::ClientContext&, dd::PhysicalPlanGenerator& planner) override {
    // after column binding resolution our expressions are references into the child's chunk
    std::vector<dd::idx_t> columns;
    dd::vector<dd::LogicalType> types;
    for (auto& e : expressions) {
      auto& ref = e->Cast<dd::BoundReferenceExpression>();
      columns.push_back(ref.Index());
      types.push_back(ref.GetReturnType());
    }
    auto& child = planner.CreatePlan(*children[0]);
    auto& sink = planner.Make<PhysicalExchangeSink>(spec_, node_, std::move(columns), std::move(types),
                                                    children[0]->estimated_cardinality);
    sink.children.push_back(child);
    return sink;
  }

  dd::vector<dd::ColumnBinding> GetColumnBindings() override { return children[0]->GetColumnBindings(); }
  void ResolveTypes() override { types = children[0]->types; }
  dd::string GetExtensionName() const override { return "hardcharger_exchange"; }

  SinkSpec spec_;
  ExchangeNode* node_;
};

bool CanWrap(const dd::LogicalOperator& op) {
  using T = dd::LogicalOperatorType;
  switch (op.type) {
    case T::LOGICAL_EXPLAIN:
    case T::LOGICAL_SET:
    case T::LOGICAL_RESET:
    case T::LOGICAL_PRAGMA:
    case T::LOGICAL_TRANSACTION:
    case T::LOGICAL_INSERT:
    case T::LOGICAL_DELETE:
    case T::LOGICAL_UPDATE:
    case T::LOGICAL_MERGE_INTO:
    case T::LOGICAL_CREATE_TABLE:
    case T::LOGICAL_COPY_TO_FILE:
    case T::LOGICAL_EXTENSION_OPERATOR:
      return false;
    default:
      return true;
  }
}

void OptimizeHook(dd::OptimizerExtensionInput& input, dd::unique_ptr<dd::LogicalOperator>& plan) {
  dd::Value value;
  auto found = input.context.TryGetCurrentSetting(kSinkSetting, value);
  if (!found || value.IsNull()) return;
  const auto key = value.ToString();
  if (key.empty()) return;
  // Only the stage session's own statement feeds the exchange. Any other connection that sees the value (one an
  // extension opens for its own metadata with the caller's settings, a value set for the whole instance) runs its
  // statements as ever: nothing of theirs is sent.
  if (found.GetScope() != dd::SettingScope::LOCAL || !ExchangeStageAuthorized(input.context, ParseKey(key).statement)) return;
  if (!CanWrap(*plan)) return;
  auto& db = dd::DatabaseInstance::GetDatabase(input.context);
  SinkSpec spec;
  ExchangeNode* node;
  {
    std::lock_guard<std::mutex> lock(attachments_mutex);
    auto it = attachments.find(&db);
    if (it == attachments.end()) throw dd::InvalidInputException("no exchange node on this database");
    auto s = it->second.sinks.find(key);
    if (s == it->second.sinks.end()) throw dd::InvalidInputException("no exchange sink registered as '%s'", key);
    spec = s->second;
    node = it->second.node;
  }
  // Only the stage's own statement: its columns are the exchange's. Anything else the server runs on the stage
  // session (its own checks) is left alone, and a sink is used once per session (one producer per stage).
  // A planned stage's statement is known by its text; whatever else runs on its session is not it.
  if (!spec.marker.empty() && input.context.GetCurrentQuery().find(spec.marker) == std::string::npos) return;
  plan->ResolveOperatorTypes();
  bool alike = plan->types.size() == spec.exchange.types.size();
  for (size_t i = 0; alike && i < plan->types.size(); ++i) alike = plan->types[i] == spec.exchange.types[i];
  if (!alike) {
    std::string has, wants;
    for (auto& type : plan->types) has += (has.empty() ? "" : ", ") + type.ToString();
    for (auto& type : spec.exchange.types) wants += (wants.empty() ? "" : ", ") + type.ToString();
    if (!spec.marker.empty())
      throw dd::InvalidInputException("a stage's columns are (%s) against its exchange's (%s)", has, wants);
    std::lock_guard<std::mutex> lock(attachments_mutex);
    auto it = attachments.find(&db);
    if (it != attachments.end() && it->second.sinks.count(key)) it->second.unlike[key] = "(" + has + ") against the exchange's (" + wants + ")";
    return;
  }
  if (!ConsumeSink(input.context, key)) return;
  {
    std::lock_guard<std::mutex> lock(attachments_mutex);
    auto it = attachments.find(&db);
    if (it != attachments.end()) it->second.started.insert(key);
  }
  plan = WrapInExchangeSink(std::move(plan), spec, node);
}

// ---------------------------------------------------------------------------------------------------------------
// Source: hardcharger_exchange_scan(statement, exchange)

struct ScanBind : public dd::TableFunctionData {
  dd::vector<dd::LogicalType> column_types;
  std::vector<int64_t> distinct;
  std::shared_ptr<Inbound> inbound;  // null: bound in a planning session, which never runs it
  std::vector<uint32_t> partitions;
  int64_t rows = -1;  // the planner's estimate of what this node reads (-1: none)
};

struct ScanGlobal : public dd::GlobalTableFunctionState {
  dd::idx_t MaxThreads() const override { return GlobalTableFunctionState::MAX_THREADS; }
  uint32_t reader = 0;  // this scan's own place in the exchange's rows (Inbound::NewReader)
};

struct ScanLocal : public dd::LocalTableFunctionState {
  std::vector<std::unique_ptr<dd::DataChunk>> chunks;
  size_t next = 0;
  std::unique_ptr<dd::DataChunk> held;
};

dd::unique_ptr<dd::FunctionData> ScanBindFunction(dd::ClientContext& context, dd::TableFunctionBindInput& input,
                                                  dd::vector<dd::LogicalType>& types,
                                                  dd::vector<dd::Identifier>& names) {
  ExchangeKey key;
  key.statement = input.inputs[0].GetValue<std::string>();
  key.exchange = static_cast<uint32_t>(input.inputs[1].GetValue<int64_t>());
  auto result = dd::make_uniq<ScanBind>();
  if (input.inputs.size() > 2 && !input.inputs[2].IsNull()) result->rows = input.inputs[2].GetValue<int64_t>();
  auto read_counts = [&] {
    if (input.inputs.size() < 4 || input.inputs[3].IsNull() || result->rows <= 0) return;
    const auto& counts = dd::ListValue::GetChildren(input.inputs[3]);
    if (counts.size() != types.size()) return;
    result->column_types = types;
    for (const auto& count : counts) result->distinct.push_back(count.IsNull() ? 0 : count.GetValue<int64_t>());
  };
  if (auto planned = context.registered_state->Get<PlannedState>(kPlannedStateName)) {
    // The session that plans the statement: the columns it declared, and no rows.
    std::lock_guard<std::mutex> lock(planned->mutex);
    auto found = planned->exchanges.find(key.ToString());
    if (found != planned->exchanges.end()) {
      for (size_t i = 0; i < found->second.types.size(); ++i) {
        types.push_back(found->second.types[i]);
        names.emplace_back(found->second.names[i]);
      }
      read_counts();
      return result;
    }
  }
  RequireExchangeStage(context, key.statement, "hardcharger_exchange_scan");
  auto* node = ExchangeNodeOf(dd::DatabaseInstance::GetDatabase(context));
  if (!node) throw dd::InvalidInputException("no exchange node on this database");
  auto inbound = node->FindInbound(key);
  if (!inbound || inbound->spec().types.empty())
    throw dd::InvalidInputException("exchange %s is not open on this node", key.ToString());
  const auto& spec = inbound->spec();
  for (size_t i = 0; i < spec.types.size(); ++i) {
    types.push_back(spec.types[i]);
    names.emplace_back(i < spec.names.size() ? spec.names[i] : "c" + std::to_string(i));
  }
  read_counts();
  result->partitions = inbound->OwnedPartitions();
  result->inbound = std::move(inbound);
  return result;
}

dd::unique_ptr<dd::GlobalTableFunctionState> ScanInitGlobal(dd::ClientContext&, dd::TableFunctionInitInput& input) {
  // A plan can read an exchange in more than one place (the optimizer copies a subtree, as for a window over
  // partitions): each scan reads all of this node's rows of it.
  auto global = dd::make_uniq<ScanGlobal>();
  const auto& bind = input.bind_data->Cast<ScanBind>();
  if (bind.inbound) global->reader = bind.inbound->NewReader();
  return global;
}
dd::unique_ptr<dd::LocalTableFunctionState> ScanInitLocal(dd::ExecutionContext&, dd::TableFunctionInitInput&,
                                                          dd::GlobalTableFunctionState*) {
  return dd::make_uniq<ScanLocal>();
}

dd::unique_ptr<dd::BaseStatistics> ScanStatistics(dd::ClientContext&, const dd::FunctionData* data,
                                                  dd::column_t column) {
  const auto& bind = data->Cast<ScanBind>();
  if (column >= bind.distinct.size() || bind.distinct[column] <= 0) return nullptr;
  // A sketch cannot rule out NULLs or values outside a sampled range.
  auto stats = dd::make_uniq<dd::BaseStatistics>(dd::BaseStatistics::CreateUnknown(bind.column_types[column]));
  stats->SetDistinctCount(static_cast<dd::idx_t>(std::min(bind.rows, bind.distinct[column])));
  return stats;
}

dd::unique_ptr<dd::NodeStatistics> ScanCardinality(dd::ClientContext&, const dd::FunctionData* data) {
  const auto& bind = data->Cast<ScanBind>();
  if (bind.rows < 0) return nullptr;
  return dd::make_uniq<dd::NodeStatistics>(static_cast<dd::idx_t>(bind.rows));
}

void ScanFunction(dd::ClientContext& context, dd::TableFunctionInput& data, dd::DataChunk& output) {
  auto& bind = data.bind_data->Cast<ScanBind>();
  if (!bind.inbound) throw dd::InvalidInputException("hardcharger_exchange_scan: an exchange is read on the nodes, by its stage");
  auto& local = data.local_state->Cast<ScanLocal>();
  auto& allocator = dd::Allocator::Get(context);
  const bool can_park = data.interrupt_state && data.results_execution_mode == dd::AsyncResultsExecutionMode::TASK_EXECUTOR;
  while (true) {
    if (local.next < local.chunks.size()) {
      local.held = std::move(local.chunks[local.next++]);
      output.Reference(*local.held);
      return;
    }
    local.chunks.clear();
    local.next = 0;
    std::shared_ptr<StoredBytes> frame;
    const auto next = bind.inbound->Take(bind.partitions, frame, can_park ? data.interrupt_state.get() : nullptr,
                                         data.global_state->Cast<ScanGlobal>().reader);
    if (next == Inbound::Next::kFrame) {
      auto view = frame->Load();
      ForEachChunk(view.data, view.size, allocator, [&](dd::DataChunk& chunk) {
        auto copy = std::make_unique<dd::DataChunk>();
        copy->InitializeEmpty(chunk.GetTypes());
        copy->Reference(chunk);  // the deserialized vectors own their buffers
        local.chunks.push_back(std::move(copy));
      });
      continue;
    }
    if (next == Inbound::Next::kFinished) {
      output.SetCardinalityUnsafe(0);
      return;
    }
    if (can_park) {
      data.async_result = dd::AsyncResultType::BLOCKED;
      return;
    }
    context.InterruptCheck();
    bind.inbound->WaitChange(std::chrono::milliseconds(10));
  }
}

}  // namespace

dd::unique_ptr<dd::LogicalOperator> WrapInExchangeSink(dd::unique_ptr<dd::LogicalOperator> plan,
                                                       const SinkSpec& spec, ExchangeNode* node) {
  if (spec.exchange.owners.size() != spec.exchange.partitions)
    throw dd::InvalidInputException("exchange sink %s: owners != partitions", spec.exchange.key.ToString());
  plan->ResolveOperatorTypes();
  for (auto k : spec.keys)
    if (k >= plan->types.size())
      throw dd::InvalidInputException("exchange sink %s: key column %d of a plan with %d columns",
                                      spec.exchange.key.ToString(), static_cast<int64_t>(k),
                                      static_cast<int64_t>(plan->types.size()));
  if (spec.keys.empty() && !spec.broadcast)
    throw dd::InvalidInputException("exchange sink %s: no key columns", spec.exchange.key.ToString());
  return dd::make_uniq<LogicalExchangeSink>(spec, node, std::move(plan));
}

void AttachExchange(dd::DatabaseInstance& database, ExchangeNode* node) {
  {
    std::lock_guard<std::mutex> lock(attachments_mutex);
    attachments[&database].node = node;
  }
  auto& config = dd::DBConfig::GetConfig(database);
  config.AddExtensionOption(kSinkSetting, "push this statement's rows into the registered exchange '<statement>/<n>'",
                            dd::LogicalType::VARCHAR, dd::Value(""), SinkSettingGate);
  dd::OptimizerExtension hook;
  hook.optimize_function = OptimizeHook;
  dd::OptimizerExtension::Register(config, hook);

  // Statement, exchange, optionally the rows read here and distinct counts by column.
  dd::TableFunctionSet scans("hardcharger_exchange_scan");
  for (int arity = 2; arity <= 4; ++arity) {
    dd::vector<dd::LogicalType> arguments{dd::LogicalType::VARCHAR, dd::LogicalType::BIGINT};
    if (arity >= 3) arguments.push_back(dd::LogicalType::BIGINT);
    if (arity == 4) arguments.push_back(dd::LogicalType::LIST(dd::LogicalType::BIGINT));
    dd::TableFunction scan("hardcharger_exchange_scan", std::move(arguments), ScanFunction, ScanBindFunction, ScanInitGlobal,
                           ScanInitLocal);
    scan.cardinality = ScanCardinality;
    if (arity == 4) scan.statistics = ScanStatistics;
    scans.AddFunction(std::move(scan));
  }
  auto& catalog = dd::Catalog::GetSystemCatalog(database);
  auto transaction = dd::CatalogTransaction::GetSystemTransaction(database);
  dd::CreateTableFunctionInfo info(std::move(scans));
  info.internal = true;
  info.on_conflict = dd::OnCreateConflict::REPLACE_ON_CONFLICT;
  catalog.CreateTableFunction(transaction, info);
}

void AuthorizeExchangeStage(dd::ClientContext& context, const std::string& statement) {
  auto state = context.registered_state->GetOrCreate<StageState>(kStageStateName);
  std::lock_guard<std::mutex> lock(state->mutex);
  state->statements.insert(statement);
}

bool ExchangeStageAuthorized(dd::ClientContext& context, const std::string& statement) {
  auto state = context.registered_state->Get<StageState>(kStageStateName);
  if (!state) return false;
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->statements.count(statement) > 0;
}

void RequireExchangeStage(dd::ClientContext& context, const std::string& statement, const std::string& what) {
  if (ExchangeStageAuthorized(context, statement)) return;
  throw dd::PermissionException(
      "%s is internal to the cluster's exchange: only a stage session the server opened for that statement may "
      "use it, not a user's SQL (administrators included)",
      what);
}

void DetachExchange(dd::DatabaseInstance& database) {
  std::lock_guard<std::mutex> lock(attachments_mutex);
  attachments.erase(&database);
}

ExchangeNode* ExchangeNodeOf(dd::DatabaseInstance& database) {
  std::lock_guard<std::mutex> lock(attachments_mutex);
  auto it = attachments.find(&database);
  return it == attachments.end() ? nullptr : it->second.node;
}

void RegisterSink(dd::DatabaseInstance& database, const SinkSpec& spec) {
  std::lock_guard<std::mutex> lock(attachments_mutex);
  attachments[&database].sinks[spec.exchange.key.ToString()] = spec;
}

}  // namespace hardcharger::exchange

namespace hardcharger::exchange {
void UnregisterSink(dd::DatabaseInstance& database, const ExchangeKey& key) {
  std::lock_guard<std::mutex> lock(attachments_mutex);
  auto it = attachments.find(&database);
  if (it == attachments.end()) return;
  it->second.sinks.erase(key.ToString());
  it->second.started.erase(key.ToString());
  it->second.unlike.erase(key.ToString());
}

bool SinkStarted(dd::DatabaseInstance& database, const ExchangeKey& key, std::string* unlike) {
  std::lock_guard<std::mutex> lock(attachments_mutex);
  auto it = attachments.find(&database);
  if (it == attachments.end()) return false;
  if (unlike) {
    auto found = it->second.unlike.find(key.ToString());
    if (found != it->second.unlike.end()) *unlike = found->second;
  }
  return it->second.started.count(key.ToString()) > 0;
}

void DeclarePlannedExchange(dd::ClientContext& context, const ExchangeKey& key, const dd::vector<dd::LogicalType>& types,
                            const std::vector<std::string>& names) {
  auto state = context.registered_state->GetOrCreate<PlannedState>(kPlannedStateName);
  std::lock_guard<std::mutex> lock(state->mutex);
  state->exchanges[key.ToString()] = PlannedState::Columns{types, names};
}

void ForgetPlannedExchanges(dd::ClientContext& context, const std::string& statement) {
  auto state = context.registered_state->Get<PlannedState>(kPlannedStateName);
  if (!state) return;
  std::lock_guard<std::mutex> lock(state->mutex);
  std::erase_if(state->exchanges, [&](const auto& item) { return item.first.rfind(statement + "/", 0) == 0; });
}

std::string FeedMarker(const ExchangeKey& key) {
  std::string marker = "__hc_feed_" + key.statement + "_" + std::to_string(key.exchange) + "_";
  for (auto& c : marker)
    if (!std::isalnum(static_cast<unsigned char>(c))) c = '_';
  return marker;
}

std::string TypeToWire(const dd::LogicalType& type) {
  dd::MemoryStream stream;
  dd::BinarySerializer serializer(stream);
  serializer.Begin();
  type.Serialize(serializer);
  serializer.End();
  static const char* digits = "0123456789abcdef";
  std::string out;
  for (dd::idx_t i = 0; i < stream.GetPosition(); ++i) {
    out.push_back(digits[stream.GetData()[i] >> 4]);
    out.push_back(digits[stream.GetData()[i] & 15]);
  }
  return out;
}

dd::LogicalType TypeFromWire(const std::string& text) {
  const auto value = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  };
  if (text.empty() || text.size() % 2) throw std::runtime_error("an exchange column's type cannot be read");
  std::string bytes;
  for (size_t i = 0; i < text.size(); i += 2) {
    const int hi = value(text[i]), lo = value(text[i + 1]);
    if (hi < 0 || lo < 0) throw std::runtime_error("an exchange column's type cannot be read");
    bytes.push_back(static_cast<char>(hi * 16 + lo));
  }
  dd::MemoryStream stream(reinterpret_cast<dd::data_ptr_t>(bytes.data()), bytes.size());
  dd::BinaryDeserializer deserializer(stream);
  deserializer.Begin();
  auto type = dd::LogicalType::Deserialize(deserializer);
  deserializer.End();
  return type;
}
}  // namespace hardcharger::exchange
