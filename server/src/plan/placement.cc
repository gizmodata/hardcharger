#include "plan/placement.hpp"

#include <duckdb/common/type_visitor.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/main/settings.hpp>
#include <duckdb/parallel/task_scheduler.hpp>
#include <duckdb/parser/parser.hpp>
#include <duckdb/planner/bound_expression_sql_exporter.hpp>
#include <duckdb/planner/column_binding_map.hpp>
#include <duckdb/planner/expression/bound_aggregate_expression.hpp>
#include <duckdb/planner/expression/bound_cast_expression.hpp>
#include <duckdb/planner/expression/bound_columnref_expression.hpp>
#include <duckdb/planner/expression/bound_conjunction_expression.hpp>
#include <duckdb/planner/expression/bound_constant_expression.hpp>
#include <duckdb/planner/expression/bound_function_expression.hpp>
#include <duckdb/planner/expression/bound_window_expression.hpp>
#include <duckdb/planner/expression_iterator.hpp>
#include <duckdb/planner/filter/conjunction_filter.hpp>
#include <duckdb/planner/filter/expression_filter.hpp>
#include <duckdb/planner/filter/optional_filter.hpp>
#include <duckdb/planner/operator/logical_comparison_join.hpp>
#include <duckdb/planner/operator/logical_cteref.hpp>
#include <duckdb/planner/operator/logical_distinct.hpp>
#include <duckdb/planner/operator/logical_expression_get.hpp>
#include <duckdb/planner/operator/logical_limit.hpp>
#include <duckdb/planner/operator/logical_materialized_cte.hpp>
#include <duckdb/planner/operator/logical_projection.hpp>
#include <duckdb/planner/operator/logical_set_operation.hpp>
#include <duckdb/planner/operator/logical_top_n.hpp>
#include <duckdb/planner/operator/logical_window.hpp>
#include <duckdb/planner/planner.hpp>
#include <duckdb/storage/statistics/string_stats.hpp>

#include <algorithm>
#include <cstdio>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>

namespace hardcharger::plan {

namespace dd = duckdb;
using Kind = Distribution::Kind;

namespace {

struct Pending;
using PendingPtr = std::shared_ptr<Pending>;

// Where a fragment's SQL stops following the plan: an operator read from somewhere else.
struct Boundary {
  enum class What { kScan, kInput, kFinal };
  What what = What::kInput;
  dd::LogicalOperator* op = nullptr;
  ScanSplit split;   // kScan: `op` is the scan, each task reads its share
  PendingPtr stage;  // kInput: `op` is read from the stage's rows; kFinal: `op` is the aggregate
                     // whose partial half the stage ran
};

// The operators from an alternative's root down to its boundaries: what one task runs.
struct Fragment {
  std::vector<Boundary> boundaries;
  bool delim = false;        // holds a DELIM_GET whose join is above: cannot be cut off from it
  std::set<uint64_t> ctes;   // holds references to CTEs defined above: likewise
  bool whole = false;        // reads whole a scan that could have been shared out
  bool across = false;       // has work on the tasks: a scan's share, or a stage that ran there
  bool Pinned() const { return delim || !ctes.empty(); }
};

struct Pending {
  // kFilter: a runtime filter of the root's rows' `keys`, one per task (PlacementOptions::RuntimeFilters).
  enum class What { kRows, kPartialAggregate, kPartialLimit, kFilter };
  What what = What::kRows;
  dd::LogicalOperator* root = nullptr;
  Fragment fragment;
  bool on_workers = false;
  Output output = Output::kGather;
  std::vector<const dd::Expression*> keys;  // kHash
  // kHash: another stage's rows must land in the same tasks as these for equal keys (the
  // two sides of a join), so each key is hashed as its bound type. Otherwise (the groups of
  // an aggregate, the partitions of a window) whatever type the SQL gives it will do.
  bool agree = false;
  uint64_t limit = 0;  // kPartialLimit: limit + offset
  RuntimeFilterPlan filter_plan;  // kFilter, and a kRows kHash stage whose sink builds one (sink_filter)
  bool sink_filter = false;
  // kRows: the runtime filters the rows are tested against before they leave the tasks: each
  // filter's build (kFilter) and the keys on this side, as the build's keys in order.
  struct Probe {
    PendingPtr filter;
    std::vector<const dd::Expression*> keys;
  };
  std::vector<Probe> probes;
  // Set when the SQL is written.
  int id = -1;
  dd::vector<Field> fields;
  AggregateSplit split;
  std::vector<std::string> combined;  // how a reader combines each state, when not as it is
};

struct Alt {
  Distribution dist;
  // Estimated seconds (cost.hpp): `cost` is work and moving rows, which add up on the nodes that
  // share them; `latency` the stages' fixed costs on the longest chain of stages below.
  double cost = 0;
  double latency = 0;
  // The part of `cost` that is for hash tables and groups over their nodes' memory (Placer::Spill).
  double spill = 0;
  Fragment fragment;
  double Total() const { return cost + latency; }
};

constexpr double kBanned = 1e30;  // on a stage that cannot be written
// A join side DuckDB takes for this many times the rows we estimate or more is made an exchange
// input (Placer::AsInputs) where that costs at most kInputStages stages more, and at most
// kInputShare of the other side's cost.
constexpr double kMisjudged = 4;
constexpr double kInputStages = 2;
constexpr double kInputShare = 0.25;

// What a value of this type loses on its way from one node to another (rows travel as Arrow,
// which has a time without an offset and no field without a name); null when nothing.
const char* LostBetweenNodes(const dd::LogicalType& type) {
  if (dd::TypeVisitor::Contains(type, dd::LogicalTypeId::TIME_TZ)) return "rows sent between the nodes would lose a TIMETZ offset";
  // A BIT arrives as its bytes, which read back as a BIT are another value (one byte longer).
  if (dd::TypeVisitor::Contains(type, dd::LogicalTypeId::BIT)) return "rows sent between the nodes would change a BIT value";
  const bool unnamed = dd::TypeVisitor::Contains(type, [](const dd::LogicalType& child) {
    if (child.id() != dd::LogicalTypeId::STRUCT && child.id() != dd::LogicalTypeId::TUPLE) return false;
    for (const auto& field : dd::StructType::GetChildTypes(child)) {
      if (field.first.empty()) return true;
    }
    return false;
  });
  return unnamed ? "rows sent between the nodes would rename an unnamed STRUCT field" : nullptr;
}

// Whether equal values of this type hash alike, so that a hash of the value can say which task
// has its rows. DuckDB's hash normalizes what compares equal in other bits (-0.0 and 0.0, NaNs,
// intervals of equal length) and hashes nested values by their parts; MAP, UNION and VARIANT
// values are not promised to.
bool HashesByValue(const dd::LogicalType& type) {
  return !dd::TypeVisitor::Contains(type, [](const dd::LogicalType& child) {
    return child.id() == dd::LogicalTypeId::MAP || child.id() == dd::LogicalTypeId::UNION || child.id() == dd::LogicalTypeId::VARIANT;
  });
}

// A binary set operation compares rows using null-safe equality. A collation
// from either child could equate strings with different hashes. Keep nested
// values on the existing route too, since fields may carry collations.
bool BinarySetColumn(const dd::LogicalType& type) {
  return !type.IsNested() && HashesByValue(type) &&
         (type.id() != dd::LogicalTypeId::VARCHAR || dd::StringType::GetCollation(type).empty());
}

double EstimatedRows(const dd::LogicalOperator& op) {
  return op.has_estimated_cardinality ? std::max<double>(1, static_cast<double>(op.estimated_cardinality)) : 1000;
}

void Merge(Fragment& into, const Fragment& from) {
  into.boundaries.insert(into.boundaries.end(), from.boundaries.begin(), from.boundaries.end());
  into.delim = into.delim || from.delim;
  into.whole = into.whole || from.whole;
  into.across = into.across || from.across;
  into.ctes.insert(from.ctes.begin(), from.ctes.end());
}

// The column (and the type it is compared as) an expression carries unchanged: a column, or
// a cast of one.
std::optional<KeyColumn> Carried(const dd::Expression& expression) {
  if (expression.GetExpressionClass() == dd::ExpressionClass::BOUND_COLUMN_REF) {
    return KeyColumn{expression.Cast<dd::BoundColumnRefExpression>().Binding(), expression.GetReturnType().ToString()};
  }
  if (dd::BoundCastExpression::IsCast(expression)) {
    auto& cast = expression.Cast<dd::BoundFunctionExpression>();
    auto& child = dd::BoundCastExpression::Child(cast);
    if (!dd::BoundCastExpression::IsTryCast(cast) && child.GetExpressionClass() == dd::ExpressionClass::BOUND_COLUMN_REF) {
      return KeyColumn{child.Cast<dd::BoundColumnRefExpression>().Binding(), expression.GetReturnType().ToString()};
    }
  }
  return std::nullopt;
}

// Whether a range of the column's values stays a range of the expression's: the column
// itself, or a cast between integer types.
bool KeepsRanges(const dd::Expression& expression) {
  if (expression.GetExpressionClass() == dd::ExpressionClass::BOUND_COLUMN_REF) return true;
  auto& cast = expression.Cast<dd::BoundFunctionExpression>();
  return dd::BoundCastExpression::SourceType(cast).IsIntegral() && dd::BoundCastExpression::TargetType(cast).IsIntegral();
}

// The column an expression is a one-to-one image of: the column itself (exact), or DuckDB's
// compressed-materialization functions over one.
struct Image {
  dd::ColumnBinding binding;
  bool exact = true;
  bool same_number = true;
};

std::optional<Image> ImageOf(const dd::Expression& expression) {
  if (expression.GetExpressionClass() == dd::ExpressionClass::BOUND_COLUMN_REF) {
    return Image{expression.Cast<dd::BoundColumnRefExpression>().Binding(), true};
  }
  if (expression.GetExpressionClass() != dd::ExpressionClass::BOUND_FUNCTION) return std::nullopt;
  auto& call = expression.Cast<dd::BoundFunctionExpression>();
  if (dd::BoundCastExpression::IsCast(expression)) {
    // A cast between integer types gives each value one value, or fails.
    auto& child = dd::BoundCastExpression::Child(call);
    if (dd::BoundCastExpression::IsTryCast(call) || child.GetExpressionClass() != dd::ExpressionClass::BOUND_COLUMN_REF ||
        !dd::BoundCastExpression::SourceType(call).IsIntegral() || !dd::BoundCastExpression::TargetType(call).IsIntegral()) {
      return std::nullopt;
    }
    return Image{child.Cast<dd::BoundColumnRefExpression>().Binding(), false, true};
  }
  const auto& name = call.Function().GetName().GetIdentifierName();
  if (name.rfind("__internal_compress_", 0) != 0 && name.rfind("__internal_decompress_", 0) != 0) return std::nullopt;
  if (call.GetChildren().empty() || call.GetChildren()[0]->GetExpressionClass() != dd::ExpressionClass::BOUND_COLUMN_REF) return std::nullopt;
  return Image{call.GetChildren()[0]->Cast<dd::BoundColumnRefExpression>().Binding(), false, false};
}

const KeyColumn* Find(const std::vector<KeyColumn>& columns, const dd::ColumnBinding& binding) {
  for (const auto& column : columns) {
    if (column.binding == binding) return &column;
  }
  return nullptr;
}

std::string Signature(const Alt& alt) {
  std::string out = std::to_string(static_cast<int>(alt.dist.kind)) + "/" + std::to_string(alt.dist.family) + "/" +
                    (alt.fragment.delim ? "d" : "") + (alt.fragment.across ? "a" : "") + std::to_string(alt.fragment.ctes.size()) +
                    (alt.dist.feed_threads > 0 ? "t" + std::to_string(alt.dist.feed_threads) : "");
  for (const auto& key : alt.dist.keys) {
    std::vector<std::string> columns;
    for (const auto& column : key) {
      columns.push_back(column.binding.ToString() + ":" + column.hashed_as + (column.exact ? "" : column.same_number ? "=" : "~"));
    }
    std::sort(columns.begin(), columns.end());
    out += "[";
    for (const auto& column : columns) out += column + ",";
    out += "]";
  }
  return out;
}

// The cheapest alternative per distribution.
void Keep(std::vector<Alt>& alts, std::optional<Alt> alt) {
  if (!alt) return;
  const auto signature = Signature(*alt);
  for (auto& have : alts) {
    if (Signature(have) != signature) continue;
    if (alt->Total() < have.Total()) have = std::move(*alt);
    return;
  }
  alts.push_back(std::move(*alt));
}

// Text up to this many bytes a row costs a call alone (CostModel::text_call); beyond it, each
// byte made costs CostModel::text_byte.
constexpr double kShortText = 16;

std::optional<double> ConstantNumber(const dd::Expression& expression) {
  if (expression.GetExpressionClass() != dd::ExpressionClass::BOUND_CONSTANT) return std::nullopt;
  const auto& value = expression.Cast<dd::BoundConstantExpression>().GetValue();
  if (value.IsNull() || !value.type().IsNumeric()) return std::nullopt;
  return value.GetValue<double>();
}

// The bytes of text an expression makes a row, as far as the expression itself says: a
// number cast to text is a few bytes, repeat(x, n) n times x, lpad/rpad(x, n) n, || the sum of
// its parts; otherwise as wide as its widest text input, or kShortText for a column.
double TextWidth(const dd::Expression& expression) {
  if (expression.GetReturnType().InternalType() != dd::PhysicalType::VARCHAR) return 8;  // as text
  if (dd::BoundCastExpression::IsCast(expression)) {
    double width = kShortText;
    bool first = true;
    dd::ExpressionIterator::EnumerateChildren(expression, [&](const dd::Expression& child) {
      if (first) width = TextWidth(child);
      first = false;
    });
    return width;
  }
  switch (expression.GetExpressionClass()) {
    case dd::ExpressionClass::BOUND_CONSTANT: {
      const auto& value = expression.Cast<dd::BoundConstantExpression>().GetValue();
      return value.IsNull() ? 0 : static_cast<double>(dd::StringValue::Get(value).size());
    }
    case dd::ExpressionClass::BOUND_FUNCTION: {
      const auto& call = expression.Cast<dd::BoundFunctionExpression>();
      const auto& name = call.Function().GetName().GetIdentifierName();
      const auto& args = call.GetChildren();
      if (name == "repeat" && args.size() == 2) {
        const auto times = ConstantNumber(*args[1]);
        return TextWidth(*args[0]) * std::max(0.0, times.value_or(1));
      }
      if ((name == "lpad" || name == "rpad") && args.size() >= 2) {
        if (const auto width = ConstantNumber(*args[1])) return std::max(0.0, *width);
      }
      double sum = 0, widest = 0;
      for (const auto& arg : args) {
        const double width = TextWidth(*arg);
        sum += width;
        widest = std::max(widest, width);
      }
      if (name == "concat" || name == "||" || name == "concat_ws") return sum;
      return std::max(widest, args.empty() ? kShortText : 0.0);
    }
    default:
      return kShortText;
  }
}

// The seconds evaluating an expression takes a row (EvaluationSeconds).
double Evaluation(const dd::Expression& expression, const CostModel& rates) {
  double seconds = 0;
  const bool text = expression.GetReturnType().InternalType() == dd::PhysicalType::VARCHAR;
  // A call that makes text: the call, and the bytes it writes beyond a short value.
  const auto makes_text = [&] { return rates.text_call + rates.text_byte * std::max(0.0, TextWidth(expression) - kShortText); };
  if (dd::BoundCastExpression::IsCast(expression)) {
    if (text) seconds += makes_text();
  } else if (expression.GetExpressionClass() == dd::ExpressionClass::BOUND_FUNCTION) {
    const auto& name = expression.Cast<dd::BoundFunctionExpression>().Function().GetName().GetIdentifierName();
    if (name == "md5" || name == "md5_number" || name == "md5_number_upper" || name == "md5_number_lower" ||
        name == "sha1" || name == "sha256") {
      seconds += rates.digest_call;
    } else if (text) {
      seconds += makes_text();
    }
  }
  dd::ExpressionIterator::EnumerateChildren(expression, [&](const dd::Expression& child) { seconds += Evaluation(child, rates); });
  return seconds;
}

double BusiestShareOf(double values, int tasks) {
  if (tasks < 2) return 1.0;
  if (values <= 0) return 1.0 / tasks;
  const int balls = static_cast<int>(std::llround(values));
  if (balls < 1) return 1.0 / tasks;
  if (balls > 64) {
    // Many values: about the mean and a spread of its square root (the largest of `tasks`).
    const double mean = values / tasks;
    return std::min(1.0, (mean + std::sqrt(2 * mean * std::log(tasks))) / values);
  }
  static std::mutex mutex;
  static std::map<std::pair<int, int>, double> known;
  std::lock_guard<std::mutex> lock(mutex);
  if (auto found = known.find({balls, tasks}); found != known.end()) return found->second;
  // Each value in a task of its own drawn evenly (a hash): the expected largest count over the
  // tasks, exactly. P(every task holds at most m) by the tasks in turn, each taking a binomial
  // share of the values the ones before left.
  std::vector<std::vector<double>> choose(balls + 1, std::vector<double>(balls + 1, 0));
  for (int n = 0; n <= balls; ++n) {
    choose[n][0] = 1;
    for (int k = 1; k <= n; ++k) choose[n][k] = choose[n - 1][k - 1] + (k <= n - 1 ? choose[n - 1][k] : 0);
  }
  double expected = 0;
  for (int m = 0; m < balls; ++m) {
    // at_most[r]: the chance the tasks still to fill hold r values with none over m.
    std::vector<double> at_most(balls + 1, 0);
    for (int r = 0; r <= balls; ++r) at_most[r] = r <= m ? 1 : 0;  // the last task takes the rest
    for (int left = 2; left <= tasks; ++left) {
      const double q = 1.0 / left;
      std::vector<double> next(balls + 1, 0);
      for (int r = 0; r <= balls; ++r) {
        for (int k = 0; k <= std::min(m, r); ++k) next[r] += choose[r][k] * std::pow(q, k) * std::pow(1 - q, r - k) * at_most[r - k];
      }
      at_most = std::move(next);
    }
    expected += 1 - at_most[balls];  // P(largest > m)
  }
  const double share = std::max(1.0 / tasks, expected / balls);
  known[{balls, tasks}] = share;
  return share;
}

class Placer {
 public:
  Placer(dd::ClientContext& context, const PlacementOptions& options, PlanEstimates estimates = {})
      : context_(context), options_(options), rates_(options.cost), estimates_(std::move(estimates)) {
    threads_ = rates_.threads > 0 ? rates_.threads : std::max<int>(1, static_cast<int>(dd::TaskScheduler::GetScheduler(context).NumberOfThreads()));
  }

  StagePlan Run(OptimizedPlan& plan);

 private:
  const dd::LogicalOperator* UncertainSemiGroups() const;
  // Re-estimate the inputs of exactly one uncertain aggregate.
  // Keep counted filters, other branches and the original memory bounds.
  std::set<const dd::LogicalOperator*> rechecked_;
  bool hashed_input_ = false;
  void Recheck(const dd::LogicalOperator& op);
  bool On(const char* rule) const { return options_.tasks > 1 && !options_.off.count(rule); }
  // The optimizer's estimate of an operator's rows, or the one the placement uses instead (an
  // aggregate whose groups are guessed).
  double Rows(const dd::LogicalOperator& op) const {
    auto found = rows_.find(&op);
    return found == rows_.end() ? EstimatedRows(op) : found->second;
  }
  double Share() const { return 1.0 / options_.tasks; }
  // Where gathered rows are: on the asking node, read on the threads a gather is read on (costed
  // so only while `as_executed_`; otherwise as if on all the node's threads).
  Distribution Gathered() const {
    Distribution dist;
    if (as_executed_) dist.feed_threads = rates_.gather_threads > 0 ? rates_.gather_threads : GatherThreads(threads_);
    return dist;
  }
  // `alt` after an operator that holds its rows: what it gives is read on all the node's threads.
  static Alt AfterHolding(Alt alt) {
    alt.dist.feed_threads = 0;
    return alt;
  }
  // Seconds of work over `rows` rows at `per_row` seconds a row and thread, where `dist` puts
  // them: the busiest node's. Rows spread over the tasks are a task's share each; rows in one
  // place, or the same rows in every task, are all done by one node.
  double Work(const Distribution& dist, double rows, double per_row) const {
    const int threads = dist.kind == Kind::kSingle && dist.feed_threads > 0 ? std::min(threads_, dist.feed_threads) : threads_;
    const double seconds = rows * per_row / threads;
    return dist.Partitioned() ? seconds * std::max(Share(), dist.busiest) : seconds;
  }
  // The busiest task's expected share of rows hashed by keys with `values` distinct values.
  double Busiest(double values) const;
  // The bytes a row of `op` is counted as when it moves.
  double RowBytes(const dd::LogicalOperator& op) const;
  double Bytes(const dd::LogicalOperator& op) const { return Rows(op) * RowBytes(op); }
  // The bytes of a row of `op` in text columns.
  double TextBytes(const dd::LogicalOperator& op) const;
  // The rows of `op` to cost what grows with them on every node (a broadcast, a hash table built
  // in every task): where they are a scan's rows after filters whose selectivity the optimizer
  // guessed (DuckDB takes a filter it cannot judge to keep a fifth of the rows), the mean of its
  // estimate and the scan's rows before them, so a filter that keeps most rows costs what it
  // then costs. Rows counted at plan time are no guess.
  double Hedged(const dd::LogicalOperator& op);
  // The scan rows below a filtered scan (through filters and projections), or 0.
  double Unfiltered(const dd::LogicalOperator& op);
  // Whether the rows of `op` are known rather than estimated: a scan (through projections) with
  // no filter that drops a value, or a filtered scan counted at plan time. A join's or an
  // aggregate's rows, and a scan's under filters whose selectivity was guessed, are estimates.
  bool Counted(const dd::LogicalOperator& op) const;
  // The share of probe rows expected through a runtime filter of `pass` built from `build_op`'s
  // rows. A build side whose rows are an estimate may hold many more keys than the filter is
  // sized for: filled, the filter lets every row through, and the side moves whole after waiting
  // for it. Such a filter is costed as the mean of what it costs as estimated and filled; not
  // where the estimate is already all the rows its scan reads (it cannot be more), nor under
  // RuntimeFilters::always (a test's).
  double FilterPass(double pass, const dd::LogicalOperator& build_op) {
    if (options_.runtime_filters->always || Counted(build_op)) return pass;
    const double most = Unfiltered(build_op);
    return most > 0 && Rows(build_op) >= most ? pass : (pass + 1) / 2;
  }
  // Seconds to move `bytes` (all tasks' rows together) by each kind of exchange, from rows in
  // one place (`from_single`) or spread over the tasks: over the busiest link.
  double GatherSeconds(double bytes) const { return bytes * (options_.tasks - 1) * Share() / rates_.gather_bytes_per_s; }
  double HashSeconds(double bytes, bool from_single) const {
    const double moved = bytes * (options_.tasks - 1) * Share();  // what leaves its node
    return (from_single ? moved : moved * Share()) / rates_.exchange_bytes_per_s;
  }
  // Seconds for what a join's hash table or an aggregate's groups of `rows` rows of `row_bytes`
  // (all tasks' together) are over the memory of the node that holds them, where `dist` puts
  // them (cost.hpp): rows in one place are all on the asking node, rows every task has are all
  // on every node, rows spread over the tasks a share on each. 0 where they fit, or the node's
  // memory is not known.
  double Spill(const Distribution& dist, double rows, double row_bytes) const {
    const double memory = dist.kind == Kind::kSingle ? options_.single_memory_bytes : options_.task_memory_bytes;
    if (memory <= 0) return 0;
    const double held = rows * (row_bytes + rates_.table_entry_bytes) * (dist.Partitioned() ? std::max(Share(), dist.busiest) : 1);
    // A node that cannot write to disk what is over its memory holds less than all of it.
    const bool spills = memory >= rates_.spill_floor_bytes;
    const double room = spills ? memory : memory * rates_.no_spill_share;
    if (held <= room) return 0;
    return (held - room) / rates_.spill_bytes_per_s + (spills ? 0 : rates_.no_spill_seconds);
  }
  static void Hold(Alt& alt, double seconds) {
    alt.cost += seconds;
    alt.spill += seconds;
  }
  double BroadcastSeconds(double bytes, bool from_single) const {
    // From one node: it sends every row to every other node. From every node: each sends its
    // share to the others and receives the rest.
    const double moved = from_single ? bytes * (options_.tasks - 1) : bytes * (options_.tasks - 1) * Share();
    return moved / rates_.exchange_bytes_per_s;
  }

  std::vector<Alt> Place(dd::LogicalOperator& op, bool align_distinct = false);
  std::vector<Alt> Scan(dd::LogicalGet& get);
  std::vector<Alt> RowLocal(dd::LogicalOperator& op, bool align_distinct);
  std::vector<Alt> Aggregate(dd::LogicalAggregate& aggregate);
  std::vector<Alt> Join(dd::LogicalOperator& op);
  // A join side's alternatives, as exchange inputs only where DuckDB misjudges its rows and an
  // input costs little more, next to the other side's work (Placer::AsInputs).
  std::vector<Alt> AsInputs(dd::LogicalOperator& side_op, std::vector<Alt> alts, const std::vector<Alt>& others);
  std::vector<Alt> Limit(dd::LogicalOperator& op);
  std::vector<Alt> Window(dd::LogicalWindow& window);
  std::vector<Alt> Distinct(dd::LogicalDistinct& distinct, bool align_distinct);
  std::vector<Alt> Except(dd::LogicalOperator& op);
  std::vector<Alt> Union(dd::LogicalOperator& op);
  std::vector<Alt> Values(dd::LogicalOperator& op);
  std::vector<Alt> AllSingle(dd::LogicalOperator& op, const std::vector<std::vector<Alt>>& inputs = {});

  // Enforcers: the alternative `alt` of `op` under another distribution, when it can be had.
  std::optional<Alt> ToSingle(const Alt& alt, dd::LogicalOperator& op);
  std::optional<Alt> ToHash(const Alt& alt, dd::LogicalOperator& op, const std::vector<const dd::Expression*>& keys, bool agree);
  // The boundary (an index into alt's fragment) of the hash exchange on the same `keys` (as
  // each is hashed) whose rows hold every key `op` gives, read through the operators above it.
  std::optional<size_t> KeySource(const Alt& alt, const dd::LogicalOperator& op, const std::vector<KeyColumn>& keys) const;
  std::optional<Alt> ToReplicated(const Alt& alt, dd::LogicalOperator& op);
  Alt Closed(const Alt& alt, dd::LogicalOperator& op, Output output, Pending::What what = Pending::What::kRows);
  std::optional<Alt> BestSingle(const std::vector<Alt>& alts, dd::LogicalOperator& op);
  // The cheapest of `alts` of the statement's root as its result: gathered to the asking node,
  // or, for a write's source (PlacementOptions::written_byte_seconds), written where its rows are.
  std::optional<Alt> BestResult(const std::vector<Alt>& alts, dd::LogicalOperator& root);

  std::optional<Alt> Joined(const dd::LogicalOperator& op, dd::JoinType type, const Alt& left, const Alt& right,
                            const std::vector<std::pair<const dd::Expression*, const dd::Expression*>>& equalities);
  // `moved` (a side of the join `op` closed into a stage that moves its rows, from `before`)
  // tested against a runtime filter of the other side `build` (an alternative of `build_op`)
  // on `keys` (this side's, the build side's), when the join allows it and the filter pays.
  std::optional<Alt> Filtered(const std::optional<Alt>& moved, const Alt& before, dd::LogicalOperator& side_op,
                              const dd::LogicalOperator& op, const Alt& build, dd::LogicalOperator& build_op,
                              const std::vector<const dd::Expression*>& side_keys,
                              const std::vector<const dd::Expression*>& build_keys);
  // `moved` (a side of the join `op` hashed by the join's keys into a stage just closed, from
  // `before`) tested against a runtime filter that the other side's hash exchange `build` (just
  // closed too, from an alternative of `build_op`) builds of the keys it sends: the two, filter
  // in place, when the join allows it and the filter pays.
  std::optional<std::pair<Alt, Alt>> SinkFiltered(const Alt& moved, const Alt& before, dd::LogicalOperator& side_op,
                                                  const dd::LogicalOperator& op, const Alt& build, dd::LogicalOperator& build_op,
                                                  const std::vector<const dd::Expression*>& side_keys,
                                                  const std::vector<const dd::Expression*>& build_keys);
  // The rows that pass a filter of the other side's keys, of the `probe_rows` rows of `side_op`.
  double BuildKeys(const dd::LogicalOperator& op, const dd::LogicalOperator& build_op) const;
  double Passing(const dd::LogicalOperator& op, const dd::LogicalOperator& side_op, double probe_rows) const;
  // A key of the stage's rows as SQL over its columns (c0, c1, ...), cast to `cast` when given;
  // nullopt when it cannot be written, or the plan's type of a column is not its SQL type.
  std::optional<std::string> KeySql(const Pending& pending, const dd::Expression& key, const dd::LogicalType* cast, std::string* why);

  int Write(const PendingPtr& pending);
  void WriteTasks(const PendingPtr& pending, Stage& stage);
  // Binds SQL written for a stage, for its columns alone (PlacementOptions::shape_bind).
  void BindShape(const std::string& sql, dd::Planner& bound);
  // Before `reader`'s SQL is bound: the gathered stages of the tasks it reads, each bound for
  // its columns (once) and handed to PlacementOptions::declare_gathered.
  void DeclareGathered(const Stage& reader);
  StagePlan Once(OptimizedPlan& plan);
  Replacements Replace(dd::LogicalOperator& root, const Fragment& fragment, int task);
  int TaskStatements(bool on_workers) const { return on_workers && options_.task_names.empty() ? options_.tasks : 1; }
  std::string InputSql(const PendingPtr& stage, int task);

  // A stage whose SQL could not be written, as (root, output and kind): planned around next time.
  using StageKey = std::pair<const dd::LogicalOperator*, int>;
  static StageKey KeyOf(const dd::LogicalOperator& root, Output output, Pending::What what) {
    return {&root, static_cast<int>(output) * 10 + static_cast<int>(what)};
  }
  struct StageFailed {
    StageKey key;
    std::string why;
  };

  dd::ClientContext& context_;
  const PlacementOptions& options_;
  const CostModel& rates_;
  int threads_ = 1;
  std::map<const dd::LogicalOperator*, double> rows_;
  // Bytes a text column's value is counted as, where its scan's statistics give its longest
  // value (by binding, carried through projections and group keys).
  dd::column_binding_map_t<double> widths_;
  void CarryWidth(const dd::ColumnBinding& to, const dd::Expression& from) {
    if (from.GetExpressionClass() != dd::ExpressionClass::BOUND_COLUMN_REF) return;
    auto found = widths_.find(from.Cast<dd::BoundColumnRefExpression>().Binding());
    if (found != widths_.end()) widths_[to] = found->second;
  }
  PlanEstimates estimates_;
  int delim_joins_ = 0;
  // Costs as the plan executes: what a gather feeds on the threads that read it, and each input row
  // of a grouping-sets aggregate once per set. Only for PlacementOptions::one_node_margin's
  // decision: plans are chosen as before (the model these costs refine was tuned without them, and
  // they move plans whose groups are guessed: TPC-H Q9 at SF1000 went from 8 s across the nodes to
  // 52 s on the asking node).
  bool as_executed_ = false;
  std::set<StageKey> banned_;
  std::string held_back_;  // why a stage's rows cannot leave their tasks, when a type is why
  std::string written_;    // a write's source: its two ways of writing, as BestResult found them
  StagePlan out_;
};

bool Volatile(const dd::LogicalOperator& op) {
  for (const auto& expression : op.expressions) {
    if (expression->IsVolatile()) return true;
  }
  return false;
}

// ---------------------------------------------------------------------------------------------
// Enforcers

Alt Placer::Closed(const Alt& alt, dd::LogicalOperator& op, Output output, Pending::What what) {
  auto stage = std::make_shared<Pending>();
  stage->what = what;
  stage->root = &op;
  stage->fragment = alt.fragment;
  stage->on_workers = alt.dist.Partitioned();
  stage->output = output;
  Alt out;
  out.cost = alt.cost + (banned_.count(KeyOf(op, output, what)) ? kBanned : 0);
  out.spill = alt.spill;
  // Every column the stage gives, and for states of aggregates what they are states of.
  const char* lost = nullptr;
  op.ResolveOperatorTypes();
  for (const auto& type : op.types) lost = lost ? lost : LostBetweenNodes(type);
  if (what == Pending::What::kPartialAggregate) {
    for (const auto& expression : op.expressions) {
      if (expression->GetExpressionClass() != dd::ExpressionClass::BOUND_AGGREGATE) continue;
      for (const auto& child : expression->Cast<dd::BoundAggregateExpression>().GetChildren()) {
        lost = lost ? lost : LostBetweenNodes(child->GetReturnType());
      }
    }
  }
  if (lost) {
    out.cost += kBanned;
    held_back_ = lost;
  }
  // The stage's own fixed cost: in full for the first on a chain, a hop's after another's.
  out.latency = alt.latency + (alt.latency > 0 ? rates_.hop_seconds : rates_.stage_seconds);
  Boundary boundary;
  boundary.what = Boundary::What::kInput;
  boundary.op = &op;
  boundary.stage = std::move(stage);
  out.fragment.boundaries.push_back(std::move(boundary));
  out.fragment.across = alt.fragment.across || alt.dist.Partitioned();
  return out;
}

std::optional<Alt> Placer::ToSingle(const Alt& alt, dd::LogicalOperator& op) {
  if (alt.dist.kind == Kind::kSingle) return alt;
  if (alt.dist.kind == Kind::kReplicated) {
    // Rows every task could compute, computed once on the asking node: only when nothing
    // was sent to the tasks for them.
    if (!alt.fragment.boundaries.empty()) return std::nullopt;
    if (alt.fragment.whole && options_.off.count("single-scan")) return std::nullopt;
    Alt out = alt;
    out.dist = Distribution{};
    return out;
  }
  if (alt.fragment.Pinned()) return std::nullopt;
  Alt out = Closed(alt, op, Output::kGather);
  out.dist = Gathered();
  out.cost += GatherSeconds(Bytes(op)) + Work(out.dist, Rows(op), rates_.row);
  return out;
}

std::optional<size_t> Placer::KeySource(const Alt& alt, const dd::LogicalOperator& op, const std::vector<KeyColumn>& keys) const {
  for (size_t i = 0; i < alt.fragment.boundaries.size(); ++i) {
    const auto& boundary = alt.fragment.boundaries[i];
    if (boundary.op != &op) continue;
    const auto& stage = boundary.stage;
    if (boundary.what != Boundary::What::kInput || !stage || stage->what != Pending::What::kRows || !stage->on_workers ||
        stage->id >= 0 || stage->output != Output::kHash || !stage->agree || stage->keys.size() != keys.size()) {
      return std::nullopt;
    }
    for (size_t k = 0; k < keys.size(); ++k) {
      const auto sent = Carried(*stage->keys[k]);
      if (!sent || sent->binding != keys[k].binding || sent->hashed_as != keys[k].hashed_as) return std::nullopt;
    }
    return i;
  }
  switch (op.type) {
    case dd::LogicalOperatorType::LOGICAL_PROJECTION: {
      auto& projection = op.Cast<dd::LogicalProjection>();
      std::vector<KeyColumn> below = keys;
      for (auto& key : below) {
        if (key.binding.table_index != projection.table_index || key.binding.column_index >= projection.expressions.size()) return std::nullopt;
        const auto& expression = *projection.expressions[key.binding.column_index];
        if (expression.GetExpressionClass() != dd::ExpressionClass::BOUND_COLUMN_REF) return std::nullopt;
        key.binding = expression.Cast<dd::BoundColumnRefExpression>().Binding();
      }
      return KeySource(alt, *op.children[0], below);
    }
    case dd::LogicalOperatorType::LOGICAL_FILTER:
      return KeySource(alt, *op.children[0], keys);
    case dd::LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
      // The keys' values are those of the child whose columns they are (or, under an equality an
      // inner or semi join keeps rows by, of the other child's column they equal).
      auto& join = op.Cast<dd::LogicalComparisonJoin>();
      const auto holds = [](const dd::LogicalOperator& child, const std::vector<KeyColumn>& columns) {
        auto bindings = const_cast<dd::LogicalOperator&>(child).GetColumnBindings();
        for (const auto& column : columns) {
          if (std::find(bindings.begin(), bindings.end(), column.binding) == bindings.end()) return false;
        }
        return true;
      };
      for (size_t c = 0; c < op.children.size(); ++c) {
        if (holds(*op.children[c], keys)) {
          if (auto found = KeySource(alt, *op.children[c], keys)) return found;
          if (join.join_type != dd::JoinType::INNER && join.join_type != dd::JoinType::SEMI) return std::nullopt;
          std::vector<KeyColumn> across = keys;
          for (auto& key : across) {
            bool mapped = false;
            for (const auto& condition : join.conditions) {
              if (!condition.IsComparison() || condition.GetComparisonType() != dd::ExpressionType::COMPARE_EQUAL) continue;
              const auto& left = condition.GetLHS();
              const auto& right = condition.GetRHS();
              auto mine = Carried(c == 0 ? left : right);
              auto other = Carried(c == 0 ? right : left);
              if (mine && other && mine->binding == key.binding && mine->hashed_as == other->hashed_as &&
                  left.GetExpressionClass() == dd::ExpressionClass::BOUND_COLUMN_REF &&
                  right.GetExpressionClass() == dd::ExpressionClass::BOUND_COLUMN_REF) {
                key.binding = other->binding;
                mapped = true;
                break;
              }
            }
            if (!mapped) return std::nullopt;
          }
          return KeySource(alt, *op.children[1 - c], across);
        }
      }
      return std::nullopt;
    }
    default:
      return std::nullopt;
  }
}

std::optional<Alt> Placer::ToHash(const Alt& alt, dd::LogicalOperator& op, const std::vector<const dd::Expression*>& keys,
                                  bool agree) {
  if (keys.empty() || !On("hash")) return std::nullopt;
  for (const auto* key : keys) {
    if (!HashesByValue(key->GetReturnType())) return std::nullopt;
  }
  std::vector<std::optional<KeyColumn>> carried;
  for (const auto* key : keys) carried.push_back(Carried(*key));
  if (alt.dist.kind == Kind::kHash && alt.dist.keys.size() == keys.size()) {
    // Already there?
    bool same = true;
    for (size_t i = 0; i < keys.size() && same; ++i) {
      const auto* have = carried[i] ? Find(alt.dist.keys[i], carried[i]->binding) : nullptr;
      same = have && (!agree || (have->exact && have->hashed_as == carried[i]->hashed_as));
    }
    if (same) return alt;
  }
  auto source = alt.dist.kind == Kind::kReplicated ? ToSingle(alt, op) : std::optional<Alt>(alt);
  if (!source || source->fragment.Pinned()) return std::nullopt;
  Alt out = Closed(*source, op, Output::kHash);
  out.dist.busiest = 0;
  out.fragment.boundaries[0].stage->keys = keys;
  out.fragment.boundaries[0].stage->agree = agree;
  out.dist.kind = Kind::kHash;
  for (auto& column : carried) {
    // Without `agree` the hashed type is whatever the SQL gave: no other side can match it.
    if (column) column->exact = agree;
    out.dist.keys.push_back(column ? std::vector<KeyColumn>{*column} : std::vector<KeyColumn>{});
  }
  // Hashing the keys where the rows are, then sending each row to its task.
  out.cost += Work(source->dist, Rows(op), rates_.row) + HashSeconds(Bytes(op), !source->dist.Partitioned());
  return out;
}

std::optional<Alt> Placer::ToReplicated(const Alt& alt, dd::LogicalOperator& op) {
  if (alt.dist.kind == Kind::kReplicated) return alt;
  if (!On("broadcast") || alt.fragment.Pinned()) return std::nullopt;
  Alt out = Closed(alt, op, Output::kBroadcast);
  out.dist.kind = Kind::kReplicated;
  out.cost += BroadcastSeconds(Hedged(op) * RowBytes(op), !alt.dist.Partitioned());
  return out;
}

std::optional<Alt> Placer::BestSingle(const std::vector<Alt>& alts, dd::LogicalOperator& op) {
  std::optional<Alt> best;
  for (const auto& alt : alts) {
    auto single = ToSingle(alt, op);
    if (single && (!best || single->Total() < best->Total())) best = std::move(single);
  }
  return best;
}

std::optional<Alt> Placer::BestResult(const std::vector<Alt>& alts, dd::LogicalOperator& root) {
  auto seconds = [](double s) {
    if (s >= kBanned) return std::string("not possible");
    if (s == std::numeric_limits<double>::infinity()) return std::string("no such plan");
    char text[32];
    std::snprintf(text, sizeof(text), "%.3f s", s);
    return std::string(text);
  };
  const std::string rows = "about " + std::to_string(static_cast<int64_t>(Rows(root))) + " rows";
  double spread = std::numeric_limits<double>::infinity(), here = spread;
  if (options_.applied_by_row_id > 0) {
    std::optional<Alt> best;
    for (const auto& alt : alts) {
      auto result = ToSingle(alt, root);
      if (!result) continue;
      if (result->fragment.across) {
        // Found on the tasks: the change by row id here reads the table's row ids again, builds
        // the rows found into a table and looks every row id up in it.
        result->cost += Work(Distribution{}, options_.applied_by_row_id, rates_.scan_row + rates_.probe_row) +
                        Work(Distribution{}, Rows(root), rates_.build_row);
        spread = std::min(spread, result->Total());
      } else {
        here = std::min(here, result->Total());
      }
      if (!best || result->Total() < best->Total()) best = std::move(result);
    }
    written_ = rows + " to change; found on the nodes, then changed here by row id (" +
               std::to_string(static_cast<int64_t>(options_.applied_by_row_id)) + " rows read again): " + seconds(spread) +
               "; the statement on the asking node: " + seconds(here);
    return best;
  }
  const double rate = options_.written_byte_seconds;
  if (rate <= 0) return BestSingle(alts, root);
  const double bytes = Bytes(root);
  std::optional<Alt> best;
  for (const auto& alt : alts) {
    auto result = ToSingle(alt, root);
    if (!result) continue;
    if (alt.dist.Partitioned()) {
      // Closed into a stage of the tasks, each writing its own rows: what ToSingle added for
      // gathering them and passing them on here is not spent.
      result->cost += Work(alt.dist, bytes, rate) - GatherSeconds(bytes) - Work(Distribution{}, Rows(root), rates_.row);
      spread = std::min(spread, result->Total());
    } else {
      result->cost += Work(Distribution{}, bytes, rate);  // all of them written here
      here = std::min(here, result->Total());
    }
    if (!best || result->Total() < best->Total()) best = std::move(result);
  }
  written_ = rows + "; written by the nodes, each its own: " + seconds(spread) + "; written on the asking node: " + seconds(here);
  return best;
}

// ---------------------------------------------------------------------------------------------
// Operators

std::vector<Alt> Placer::AllSingle(dd::LogicalOperator& op, const std::vector<std::vector<Alt>>& inputs) {
  Alt out;
  // For a caller that insists on the tasks (PlacementOptions::across): when the cheapest
  // inputs leave all the work here, the same with the one input whose work on the tasks
  // costs least more is kept beside it.
  std::vector<Alt> cheapest;
  std::optional<Alt> swap;
  size_t swap_at = 0;
  double swap_more = 0;
  for (size_t i = 0; i < op.children.size(); i++) {
    auto& child = *op.children[i];
    const auto placed = inputs.empty() ? Place(child) : std::vector<Alt>{};
    const auto& alts = inputs.empty() ? placed : inputs[i];
    auto single = BestSingle(alts, child);
    if (!single) throw NotPlaced("no placement for " + dd::LogicalOperatorToString(child.type));
    if (options_.across && !single->fragment.across) {
      std::vector<Alt> across;
      for (const auto& alt : alts) {
        if (alt.fragment.across) across.push_back(alt);
      }
      auto other = BestSingle(across, child);
      if (other && other->Total() < kBanned && (!swap || other->Total() - single->Total() < swap_more)) {
        swap_more = other->Total() - single->Total();
        swap_at = i;
        swap = std::move(other);
      }
    }
    cheapest.push_back(std::move(*single));
  }
  auto combined = [&](const std::optional<Alt>& instead) {
    Alt alt;
    for (size_t i = 0; i < cheapest.size(); i++) {
      const Alt& input = instead && i == swap_at ? *instead : cheapest[i];
      // Whatever the operator is (a sort, a set operation), its inputs' rows go through it here.
      alt.cost += input.cost + Work(input.dist.kind == Kind::kSingle ? input.dist : alt.dist, Rows(*op.children[i]), rates_.build_row);
      alt.spill += input.spill;
      alt.latency = std::max(alt.latency, input.latency);
      Merge(alt.fragment, input.fragment);
    }
    if (op.children.empty()) alt.cost = Work(alt.dist, Rows(op), rates_.row);
    return alt;
  };
  std::vector<Alt> alts = {combined(std::nullopt)};
  if (swap && !alts[0].fragment.across) alts.push_back(combined(swap));
  return alts;
}

namespace {

// Whether a scan's filter keeps every row with a value: IS NOT NULL (what the optimizer adds on a
// join's keys) and the filters a scan may skip (optional, dynamic: a join's own filters, which
// the join applies anyway).
bool KeepsEveryValue(const dd::Expression& expr) {
  if (expr.GetExpressionType() == dd::ExpressionType::OPERATOR_IS_NOT_NULL) return true;
  if (expr.GetExpressionType() == dd::ExpressionType::CONJUNCTION_AND) {
    for (const auto& child : expr.Cast<dd::BoundConjunctionExpression>().GetChildren()) {
      if (!KeepsEveryValue(*child)) return false;
    }
    return true;
  }
  return false;
}
bool KeepsEveryValue(const dd::TableFilter& filter) {
  switch (filter.filter_type) {
    case dd::TableFilterType::LEGACY_IS_NOT_NULL:
    case dd::TableFilterType::LEGACY_OPTIONAL_FILTER:
    case dd::TableFilterType::LEGACY_DYNAMIC_FILTER:
    case dd::TableFilterType::LEGACY_BLOOM_FILTER:
    case dd::TableFilterType::LEGACY_PREFIX_RANGE_FILTER:
      return true;
    case dd::TableFilterType::EXPRESSION_FILTER:
      return KeepsEveryValue(*filter.Cast<dd::ExpressionFilter>().expr);
    default:
      return false;
  }
}

// The comparisons a pushed-down filter tests on each row a scan reads, beyond what reading it
// costs: those of an OR (TPC-H Q19's brands, derived from its OR of three conjunctions, are an OR
// of equalities). A comparison with a constant, an IN list, or an AND of them costs about the
// read alone (SF10 part, one node of 2 threads: 2M rows' key and a column 10-13 ms with one such
// filter, 14.7 ms with three; Q19's two ORs of six comparisons 29 ms: about 2 ns a comparison
// and row on a thread, a row's pass).
double Comparisons(const dd::Expression& expr) {
  if (expr.GetExpressionClass() != dd::ExpressionClass::BOUND_CONJUNCTION) return 1;
  double sum = 0;
  for (const auto& child : expr.Cast<dd::BoundConjunctionExpression>().GetChildren()) sum += Comparisons(*child);
  return sum;
}
double OrComparisons(const dd::Expression& expr) {
  if (expr.GetExpressionType() == dd::ExpressionType::CONJUNCTION_OR) return Comparisons(expr);
  if (expr.GetExpressionType() != dd::ExpressionType::CONJUNCTION_AND) return 0;
  double sum = 0;
  for (const auto& child : expr.Cast<dd::BoundConjunctionExpression>().GetChildren()) sum += OrComparisons(*child);
  return sum;
}
double OrComparisons(const dd::TableFilter& filter) {
  switch (filter.filter_type) {
    case dd::TableFilterType::EXPRESSION_FILTER:
      return OrComparisons(*filter.Cast<dd::ExpressionFilter>().expr);
    case dd::TableFilterType::LEGACY_CONJUNCTION_OR:
      return static_cast<double>(filter.Cast<dd::LegacyConjunctionOrFilter>().child_filters.size());
    default:
      return 0;
  }
}

}  // namespace

std::vector<Alt> Placer::Scan(dd::LogicalGet& get) {
  ScanInfo info;
  if (options_.scan) info = options_.scan(get, options_.tasks);
  // A scan reads its table's rows (before its filters), each projected column of them.
  double read = Rows(get);
  if (get.function.cardinality) {
    if (auto stats = get.function.cardinality(context_, get.bind_data.get()); stats && stats->has_estimated_cardinality) {
      read = std::max(read, static_cast<double>(stats->estimated_cardinality));
    }
  }
  const double values = read * static_cast<double>(std::max<size_t>(1, get.GetColumnIds().size()));
  // Its ORs' comparisons, tested on every row it reads (OrComparisons).
  double tests = 0;
  for (const auto& entry : get.table_filters) tests += OrComparisons(entry.Filter());
  const auto read_cost = [&](const Distribution& dist) { return Work(dist, values, rates_.scan_row) + Work(dist, read * tests, rates_.row); };
  // Text columns: about two thirds of their longest value (TPC-H's comments, addresses and names
  // average 60-100% of their maximum), plus the 4 bytes of its length.
  for (size_t i = 0; i < get.GetColumnIds().size(); ++i) {
    const auto& id = get.GetColumnIds()[i];
    if (id.IsVirtualColumn() || id.GetPrimaryIndex() >= get.returned_types.size()) continue;
    if (get.returned_types[id.GetPrimaryIndex()].InternalType() != dd::PhysicalType::VARCHAR) continue;
    try {
      dd::unique_ptr<dd::BaseStatistics> stats;
      if (get.function.statistics_extended) {
        dd::TableFunctionGetStatisticsInput input(get.bind_data.get(), id);
        stats = get.function.statistics_extended(context_, input);
      } else if (get.function.statistics) {
        stats = get.function.statistics(context_, get.bind_data.get(), id.GetPrimaryIndex());
      }
      if (stats && stats->GetStatsType() == dd::StatisticsType::STRING_STATS && dd::StringStats::HasMaxStringLength(*stats)) {
        widths_[dd::ColumnBinding(get.table_index, dd::ProjectionIndex(i))] = 4 + dd::StringStats::MaxStringLength(*stats) * 2.0 / 3.0;
      }
    } catch (const std::exception&) {
      // No statistics: the default width.
    }
  }
  // A scan whose filters keep every value (IS NOT NULL on join keys, a join's own optional
  // filters) gives its table's rows, whatever the optimizer took each such filter to keep (a
  // fifth: TPC-H Q21's lineitem, 6M rows, was costed as 1.2M where it moves by hash).
  if (read > Rows(get) && !estimates_.counted_rows.count(&get) && get.table_filters.GetMultiColumnFilters().empty()) {
    bool keeps = true;
    for (const auto& entry : get.table_filters) keeps = keeps && KeepsEveryValue(entry.Filter());
    if (keeps) rows_[&get] = read;
  }
  std::vector<Alt> alts;
  const bool split = info.split && options_.tasks > 1 && info.split->predicates.size() == static_cast<size_t>(options_.tasks);
  if (!split || !options_.off.count("single-scan")) {
    Alt single;
    single.cost = read_cost(single.dist);
    alts.push_back(single);
  }
  if (info.shared && On("replicated")) {
    Alt replicated;
    replicated.dist.kind = Kind::kReplicated;
    replicated.fragment.whole = split;
    replicated.cost = read_cost(replicated.dist);
    alts.push_back(replicated);
  }
  auto share = [&](const ScanSplit& by) {
    Alt shared;
    shared.dist.kind = by.kind;
    shared.dist.family = by.family;
    if (shared.dist.kind == Kind::kRange) {
      std::vector<KeyColumn> columns;
      const auto& ids = get.GetColumnIds();
      const auto bindings = get.GetColumnBindings();
      for (size_t i = 0; i < ids.size(); ++i) {
        if (ids[i].IsVirtualColumn() || ids[i].GetPrimaryIndex() >= get.names.size()) continue;
        if (get.names[ids[i].GetPrimaryIndex()].GetIdentifierName() != by.key) continue;
        const dd::ColumnBinding binding(get.table_index, dd::ProjectionIndex(i));
        if (std::find(bindings.begin(), bindings.end(), binding) != bindings.end()) columns.push_back(KeyColumn{binding, ""});
      }
      shared.dist.keys.push_back(std::move(columns));
    }
    shared.cost = read_cost(shared.dist);
    Boundary boundary;
    boundary.what = Boundary::What::kScan;
    boundary.op = &get;
    boundary.split = by;
    shared.fragment.boundaries.push_back(std::move(boundary));
    shared.fragment.across = true;
    alts.push_back(std::move(shared));
  };
  if (split) {
    share(*info.split);
    // The same rows cut another way: by ranges of a key, which a join on the key can use.
    for (const auto& by : info.more) {
      if (by.predicates.size() == static_cast<size_t>(options_.tasks)) share(by);
    }
  }
  return alts;
}

// Filters and projections: each row on its own, wherever it is.
std::vector<Alt> Placer::RowLocal(dd::LogicalOperator& op, bool align_distinct) {
  std::vector<Alt> alts;
  const bool is_volatile = Volatile(op);
  auto placed = Place(*op.children[0], align_distinct);
  if (op.type == dd::LogicalOperatorType::LOGICAL_PROJECTION) {
    auto& projection = op.Cast<dd::LogicalProjection>();
    for (size_t i = 0; i < projection.expressions.size(); ++i) {
      CarryWidth(dd::ColumnBinding(projection.table_index, dd::ProjectionIndex(i)), *projection.expressions[i]);
    }
  }
  // Rows the placement counts otherwise below (a guessed aggregate's) are counted so here too.
  if (auto below = rows_.find(op.children[0].get()); below != rows_.end()) {
    rows_[&op] = EstimatedRows(op) * below->second / EstimatedRows(*op.children[0]);
  }
  // Each row's expressions (a projection's values, a filter's conditions) are evaluated where it is.
  double evaluated = 0;
  for (const auto& expression : op.expressions) evaluated += Evaluation(*expression, rates_);
  for (auto& alt : placed) {
    if (alt.dist.kind == Kind::kReplicated && is_volatile) {
      // Tasks would not compute the same rows.
      auto single = ToSingle(alt, *op.children[0]);
      if (!single) continue;
      alt = std::move(*single);
    }
    if (op.type == dd::LogicalOperatorType::LOGICAL_PROJECTION) {
      auto& projection = op.Cast<dd::LogicalProjection>();
      for (auto& key : alt.dist.keys) {
        std::vector<KeyColumn> columns;
        for (size_t i = 0; i < projection.expressions.size(); ++i) {
          const auto image = ImageOf(*projection.expressions[i]);
          const auto* have = image ? Find(key, image->binding) : nullptr;
          if (have) {
            columns.push_back(KeyColumn{dd::ColumnBinding(projection.table_index, dd::ProjectionIndex(i)), have->hashed_as,
                                        have->exact && image->exact, have->same_number && image->same_number});
          }
        }
        key = std::move(columns);
      }
    }
    alt.cost += Work(alt.dist, Rows(*op.children[0]), rates_.row + evaluated);
    Keep(alts, std::move(alt));
  }
  return alts;
}

// Whether every partitioning key of `dist` is among `columns` (one per expression; none where
// the expression is no image of a column): rows equal in `columns` are then all in one task.
// `mapped`, when given, gets each key's places among them.
bool KeysWithin(const Distribution& dist, const std::vector<std::optional<Image>>& columns,
                std::vector<std::vector<KeyColumn>>* mapped = nullptr) {
  if ((dist.kind != Kind::kHash && dist.kind != Kind::kRange) || dist.keys.empty()) return false;
  for (const auto& key : dist.keys) {
    std::vector<KeyColumn> found;
    for (size_t i = 0; i < columns.size(); ++i) {
      const auto* have = columns[i] ? Find(key, columns[i]->binding) : nullptr;
      // The binding here is the place in `columns`; the caller gives it its table.
      if (have) found.push_back(KeyColumn{dd::ColumnBinding(dd::TableIndex(0), dd::ProjectionIndex(i)), have->hashed_as, have->exact && columns[i]->exact,
                                        have->same_number && columns[i]->same_number});
    }
    if (found.empty()) return false;
    if (mapped) mapped->push_back(std::move(found));
  }
  return true;
}

std::vector<std::optional<Image>> Images(const dd::vector<dd::unique_ptr<dd::Expression>>& expressions) {
  std::vector<std::optional<Image>> columns;
  for (const auto& expression : expressions) columns.push_back(ImageOf(*expression));
  return columns;
}

std::vector<const dd::Expression*> Pointers(const dd::vector<dd::unique_ptr<dd::Expression>>& expressions) {
  std::vector<const dd::Expression*> out;
  for (const auto& expression : expressions) out.push_back(expression.get());
  return out;
}

std::vector<Alt> Placer::Aggregate(dd::LogicalAggregate& aggregate) {
  auto& child = *aggregate.children[0];
  const bool one_set = aggregate.grouping_sets.size() <= 1 && aggregate.grouping_functions.empty();
  bool splittable = one_set;
  for (const auto& expression : aggregate.expressions) {
    if (expression->GetExpressionClass() != dd::ExpressionClass::BOUND_AGGREGATE) {
      splittable = false;
      continue;
    }
    auto& call = expression->Cast<dd::BoundAggregateExpression>();
    // combine_aggr (DuckDB's own partial-aggregate pushdown) is its own partial half.
    const bool exports = call.Function().HasGetStateTypeCallback() || call.Function().GetName() == "combine_aggr";
    if (call.IsDistinct() || call.GetOrderBys() || !exports) splittable = false;
  }
  const auto group_columns = Images(aggregate.groups);
  for (size_t i = 0; i < aggregate.groups.size(); ++i) {
    CarryWidth(dd::ColumnBinding(aggregate.group_index, dd::ProjectionIndex(i)), *aggregate.groups[i]);
  }
  const double in = Rows(child);
  // The groups: counted from distinct counts (PlacementOptions::ndv), or the optimizer's guess.
  // Where it knows no distinct count of the group columns (files, a lake, the output of a join,
  // an expression, a column still being sketched) DuckDB says a share of the input's rows, up to
  // all of them; the truth can be a handful. A plan whose cost depends on the groups (states per
  // task, gathered or exchanged) is then costed under both, as their mean: rows are not gathered
  // to one node on the guess that the groups are few, nor sent between the nodes on the guess
  // that they are many. Where the guess is no more than the input's rows (half or more of them:
  // DuckDB's placeholder, no information) of an input ten times the states few groups would
  // make, the groups are taken to be few: the rows are aggregated where they are, and the asking node
  // gets states. Measured (SF1 lineitem JOIN orders, 1.2M rows): 5 groups' states gathered
  // 72-78 ms against the rows gathered 134-138 ms; at worst (100,000 groups, 300,000 states of
  // two sums) 163-175 ms against 96-101 ms. Where some group column's distinct count is known,
  // the groups are at least as many as it gives alone (TPC-H Q10: the customer key among text
  // columns), and that is the fewer of the two.
  const double estimated = rechecked_.count(&aggregate) && estimates_.optimizer_rows.count(&aggregate)
                               ? estimates_.optimizer_rows.at(&aggregate)
                               : EstimatedRows(aggregate);
  const bool guessed = !aggregate.groups.empty() && !estimates_.counted_groups.count(&aggregate);
  std::vector<double> scenarios = {estimated};
  // At least as many groups as a group column whose distinct count is known gives alone.
  const auto floor = estimates_.group_floor.find(&aggregate);
  const double fewest = floor == estimates_.group_floor.end() ? rates_.guessed_few_groups
                                                               : std::max(rates_.guessed_few_groups, floor->second);
  if (guessed && fewest < estimated) {
    const bool placeholder = floor == estimates_.group_floor.end() &&
                             (estimated * 2 >= in || estimates_.placeholder_groups.count(&aggregate)) &&
                             in > 10 * rates_.guessed_few_groups * options_.tasks;
    if (placeholder) scenarios.clear();
    scenarios.push_back(fewest);
    // What follows the aggregate (its rows gathered, joined, sorted) costs about linearly in
    // its rows: their mean is its cost's mean over both.
    rows_[&aggregate] = (estimated + fewest) / 2;
  }
  auto mean = [&](const std::function<double(double)>& cost) {
    double sum = 0;
    for (double groups : scenarios) sum += cost(groups);
    return sum / static_cast<double>(scenarios.size());
  };
  // A group's row as it moves: its groups and states (about as wide as the finished values).
  const double group_bytes = RowBytes(aggregate);
  // States all tasks give together: each task holds at most its rows' groups.
  auto states = [&](double groups) { return options_.tasks * std::min(groups, in * Share()); };
  // A row's cost into the groups one task holds: less while they fit a core's cache.
  // Text group keys are hashed, compared and copied byte by byte.
  double text_bytes = 0;
  for (size_t i = 0; i < aggregate.groups.size(); ++i) {
    if (aggregate.groups[i]->GetReturnType().InternalType() != dd::PhysicalType::VARCHAR) continue;
    auto found = widths_.find(dd::ColumnBinding(aggregate.group_index, dd::ProjectionIndex(i)));
    text_bytes += found != widths_.end() ? found->second : rates_.variable_bytes;
  }
  const double text_seconds = text_bytes * rates_.build_byte;
  auto per_row = [&](double groups) { return (groups <= rates_.few_groups ? rates_.few_groups_row : rates_.build_row) + text_seconds; };
  // An input row's group keys and the aggregates' arguments are evaluated where it is aggregated.
  double evaluated = 0;
  for (const auto& group : aggregate.groups) evaluated += Evaluation(*group, rates_);
  for (const auto& expression : aggregate.expressions) evaluated += Evaluation(*expression, rates_);
  // With grouping sets (ROLLUP, CUBE) each input row goes into every set's groups.
  const double sets = as_executed_ ? static_cast<double>(std::max<size_t>(1, aggregate.grouping_sets.size())) : 1.0;
  auto per_input_row = [&](double groups) { return per_row(groups) * sets + evaluated; };
  const double per_task = Share();
  // What the groups held where `dist` puts them are over the node's memory (one state, with no
  // groups, is nothing). With as many groups as the optimizer says, guessed or not: taking them
  // to be few is a bet on time, and a node that cannot hold them fails the statement.
  auto held = [&](const Distribution& dist, bool partial = false) {
    if (aggregate.groups.empty()) return 0.0;
    // A less expensive estimate must not suppress an expected spill. A
    // partial group fits at most once per task and once per input row.
    const double groups = std::max(estimated, EstimatedRows(aggregate));
    const double input = rechecked_.empty() ? in : std::max(in, EstimatedRows(child));
    return Spill(dist, partial ? options_.tasks * std::min(groups, input * Share()) : groups, group_bytes);
  };
  std::vector<Alt> alts;
  // Complete in each task: rows of a group are all in one task.
  auto local = [&](Alt alt) -> std::optional<Alt> {
    std::vector<std::vector<KeyColumn>> mapped;
    if (!one_set || !On("local") || !KeysWithin(alt.dist, group_columns, &mapped)) return std::nullopt;
    for (auto& key : mapped) {
      for (auto& column : key) column.binding.table_index = aggregate.group_index;
    }
    alt.dist.keys = std::move(mapped);
    alt.cost += mean([&](double groups) { return Work(alt.dist, in, per_input_row(groups * per_task)); });
    Hold(alt, held(alt.dist));
    return alt;
  };
  // After an exchange by the groups the keys are the groups themselves, plain columns or not.
  auto by_groups = [&](Alt& alt) {
    alt.dist.kind = Kind::kHash;
    alt.dist.keys.clear();
    for (size_t i = 0; i < aggregate.groups.size(); ++i) {
      alt.dist.keys.push_back({KeyColumn{dd::ColumnBinding(aggregate.group_index, dd::ProjectionIndex(i)),
                                         aggregate.groups[i]->GetReturnType().ToString(), false}});
    }
  };
  for (const auto& alt : Place(child)) {
    if (!alt.dist.Partitioned()) {
      // Whole in one place, or the same rows in every task.
      Alt out = alt;
      if (out.dist.kind == Kind::kReplicated && Volatile(aggregate)) continue;
      out.cost += mean([&](double groups) { return Work(out.dist, in, per_input_row(groups)); });
      Hold(out, held(out.dist));
      Keep(alts, AfterHolding(std::move(out)));
      continue;
    }
    Keep(alts, local(alt));
    if (splittable && On("partial") && !alt.fragment.Pinned()) {
      // Each task aggregates its rows into states; the asking node combines and finishes them.
      Alt partial = alt;
      partial.cost += mean([&](double groups) { return Work(alt.dist, in, per_input_row(std::min(groups, in * per_task))); });
      // Each task holds its rows' groups; then the asking node, or the tasks again, all of them.
      Hold(partial, held(alt.dist, true));
      Alt out = Closed(partial, aggregate, Output::kGather, Pending::What::kPartialAggregate);
      out.fragment.boundaries[0].what = Boundary::What::kFinal;
      out.cost += mean([&](double groups) {
        return GatherSeconds(states(groups) * group_bytes) + (options_.combine_states ? states(groups) * rates_.gathered_state : 0) +
               Work(Gathered(), states(groups), per_row(groups));
      });
      Hold(out, held(Distribution{}));
      Keep(alts, std::move(out));
      // In two phases: the states go to the task of their groups (they cross an exchange as
      // they are), each task finishes its groups. Bounded whatever the groups: few groups are
      // few states; as many groups as rows cost one pass more than sending the rows.
      if (!aggregate.groups.empty() && one_set && On("hash") && On("local")) {
        Alt hashed = Closed(partial, aggregate, Output::kHash, Pending::What::kPartialAggregate);
        hashed.fragment.boundaries[0].what = Boundary::What::kFinal;
        by_groups(hashed);
        hashed.cost += mean([&](double groups) {
          return HashSeconds(states(groups) * group_bytes, false) + Work(hashed.dist, states(groups), per_row(groups * per_task));
        });
        Hold(hashed, held(hashed.dist));
        Keep(alts, std::move(hashed));
      }
    }
    // Every input row to the task of its group, aggregated there.
    if (!aggregate.groups.empty() && one_set && On("local")) {
      if (auto hashed = ToHash(alt, child, Pointers(aggregate.groups), false)) {
        by_groups(*hashed);
        hashed->cost += mean([&](double groups) { return Work(hashed->dist, in, per_input_row(groups * per_task)); });
        Hold(*hashed, held(hashed->dist));
        Keep(alts, std::move(hashed));
      }
    }
    if (auto single = ToSingle(alt, child)) {
      single->cost += mean([&](double groups) { return Work(single->dist, in, per_input_row(groups)); });
      Hold(*single, held(single->dist));
      Keep(alts, AfterHolding(std::move(*single)));
    }
  }
  return alts;
}

bool KeepsLeft(dd::JoinType type) {
  return type == dd::JoinType::INNER || type == dd::JoinType::LEFT || type == dd::JoinType::SEMI ||
         type == dd::JoinType::ANTI || type == dd::JoinType::MARK || type == dd::JoinType::SINGLE;
}

bool KeepsRight(dd::JoinType type) {
  return type == dd::JoinType::INNER || type == dd::JoinType::RIGHT || type == dd::JoinType::RIGHT_SEMI ||
         type == dd::JoinType::RIGHT_ANTI;
}

bool DropsUnmatched(dd::JoinType type, bool left);

// One join over these two alternatives as they are, when that gives the join's rows once.
std::optional<Alt> Placer::Joined(const dd::LogicalOperator& op, dd::JoinType type, const Alt& left, const Alt& right,
                                  const std::vector<std::pair<const dd::Expression*, const dd::Expression*>>& equalities) {
  Alt out;
  const auto l = left.dist.kind, r = right.dist.kind;
  if (l == Kind::kSingle && r == Kind::kSingle) {
    // The probe side's rows go on through the join on the threads that read them.
    out.dist.feed_threads = left.dist.feed_threads;
  } else if (l == Kind::kReplicated && r == Kind::kReplicated) {
    if (Volatile(op)) return std::nullopt;
    out.dist.kind = Kind::kReplicated;
  } else if (left.dist.Partitioned() && r == Kind::kReplicated) {
    // Each task joins its share with all of the other side: right for joins that give each
    // left row once and no unmatched right rows.
    if (!KeepsLeft(type)) return std::nullopt;
    out.dist = left.dist;
  } else if (l == Kind::kReplicated && right.dist.Partitioned()) {
    if (!KeepsRight(type)) return std::nullopt;
    out.dist = right.dist;
  } else if (left.dist.Partitioned() && right.dist.Partitioned()) {
    // Co-located: rows that can match are in the same task on both sides.
    if (!On("colocated") || l != r || left.dist.keys.size() != right.dist.keys.size() || left.dist.keys.empty()) return std::nullopt;
    if (l == Kind::kArbitrary || (l == Kind::kRange && left.dist.family != right.dist.family)) return std::nullopt;
    for (size_t i = 0; i < left.dist.keys.size(); ++i) {
      bool matched = false;
      for (const auto& [le, re] : equalities) {
        const auto lc = Carried(*le), rc = Carried(*re);
        if (!lc || !rc) continue;
        const auto* lk = Find(left.dist.keys[i], lc->binding);
        const auto* rk = Find(right.dist.keys[i], rc->binding);
        if (!lk || !rk) continue;
        if (l == Kind::kHash) {
          matched = lk->exact && rk->exact && lk->hashed_as == lc->hashed_as && rk->hashed_as == rc->hashed_as && lc->hashed_as == rc->hashed_as;
        } else {
          // Ranges of the keys' numbers: the columns may hold them in other integer types.
          matched = lk->same_number && rk->same_number && KeepsRanges(*le) && KeepsRanges(*re);
        }
        if (matched) break;
      }
      if (!matched) return std::nullopt;
    }
    if (type == dd::JoinType::INNER) {
      out.dist = left.dist;
      for (size_t i = 0; i < out.dist.keys.size(); ++i) {
        out.dist.keys[i].insert(out.dist.keys[i].end(), right.dist.keys[i].begin(), right.dist.keys[i].end());
      }
    } else if (KeepsLeft(type)) {
      out.dist = left.dist;
    } else if (KeepsRight(type)) {
      out.dist = right.dist;
    } else {
      out.dist.kind = Kind::kArbitrary;  // a full outer join's keys are NULL on unmatched rows
    }
    if (l == Kind::kHash && out.dist.kind == Kind::kHash) {
      // The rows that join have at most the keys of the side with fewer (the distinct counts
      // where known, else its rows): too few of them, and most rows are in a few tasks.
      double values = std::min(Rows(*op.children[0]), Rows(*op.children[1]));
      if (auto keys = estimates_.keys.find(&op); keys != estimates_.keys.end()) {
        values = std::min({values, keys->second.first, keys->second.second});
      }
      out.dist.busiest = std::max({left.dist.busiest, right.dist.busiest, Busiest(values)});
    }
  } else {
    return std::nullopt;
  }
  out.fragment = left.fragment;
  Merge(out.fragment, right.fragment);
  // DuckDB builds its hash table of the right side and probes it with the left side's rows,
  // each where its side's rows are: a side every task holds whole is built (or probed) whole in
  // every task.
  const double build_rows = r == Kind::kReplicated ? Hedged(*op.children[1]) : Rows(*op.children[1]);
  // A probe row with no match costs about a filter's test: DuckDB pushes the build side's keys
  // (a range, a Bloom filter) into the probe side's scan, and a miss leaves the hash table
  // early. TPC-H Q2 (SF10): partsupp joined to part's 0.4% where it is, 0.11 s, against 0.18-
  // 0.23 s with our runtime filter that priced every probe row a whole probe.
  // That holds while a task's hash table stays in a core's cache (as an aggregate's few groups
  // do); past that a miss costs a lookup too. Probing partsupp's 8M rows (Parquet, 2 threads),
  // 1% to 15% of them matching: 1.4 ns a probe and thread against 100 build rows, 4.8 against
  // 10,000, 7.5 against 99,000 to 297,000, 14 against 2,000,000. TPC-H Q16 (SF10) read partsupp
  // whole on every node to probe a third of part's 297,000 there, priced as 8M filter tests:
  // 0.21 s, against 0.17-0.18 s now.
  const double probe_rows = Rows(*op.children[0]);
  const double matching = DropsUnmatched(type, true) ? std::min(probe_rows, Passing(op, *op.children[0], probe_rows)) : probe_rows;
  const double task_build_rows = right.dist.Partitioned() ? build_rows * std::max(Share(), right.dist.busiest) : build_rows;
  const double missing = task_build_rows <= rates_.few_groups ? rates_.row : rates_.probe_row;
  out.cost = left.cost + right.cost + Work(right.dist, build_rows, rates_.build_row + TextBytes(*op.children[1]) * rates_.build_byte) +
             Work(left.dist, matching, rates_.probe_row) + Work(left.dist, probe_rows - matching, missing) +
             Work(out.dist, Rows(op), rates_.row);
  // The hash table is held where the right side's rows are.
  out.spill = left.spill + right.spill;
  const double held = rechecked_.empty() ? build_rows : std::max(build_rows, EstimatedRows(*op.children[1]));
  Hold(out, Spill(right.dist, held, RowBytes(*op.children[1])));
  // The two sides' stages run at once.
  out.latency = std::max(left.latency, right.latency);
  return out;
}

std::vector<Alt> Placer::Join(dd::LogicalOperator& op) {
  auto& join = op.Cast<dd::LogicalJoin>();
  auto& left_op = *op.children[0];
  auto& right_op = *op.children[1];
  std::vector<std::pair<const dd::Expression*, const dd::Expression*>> equalities;
  const bool comparison = op.type == dd::LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
                          op.type == dd::LogicalOperatorType::LOGICAL_DELIM_JOIN ||
                          op.type == dd::LogicalOperatorType::LOGICAL_ASOF_JOIN;
  if (comparison) {
    for (const auto& condition : op.Cast<dd::LogicalComparisonJoin>().conditions) {
      if (!condition.IsComparison()) continue;
      const auto type = condition.GetComparisonType();
      if (type != dd::ExpressionType::COMPARE_EQUAL && type != dd::ExpressionType::COMPARE_NOT_DISTINCT_FROM) continue;
      equalities.emplace_back(&condition.GetLHS(), &condition.GetRHS());
    }
  }
  const bool delim = op.type == dd::LogicalOperatorType::LOGICAL_DELIM_JOIN;
  if (delim) ++delim_joins_;
  auto lefts = Place(left_op);
  auto rights = Place(right_op);
  if (delim) --delim_joins_;
  {
    auto left_inputs = AsInputs(left_op, lefts, rights);
    rights = AsInputs(right_op, std::move(rights), lefts);
    lefts = std::move(left_inputs);
  }
  std::vector<const dd::Expression*> left_keys, right_keys;
  for (const auto& [l, r] : equalities) {
    left_keys.push_back(l);
    right_keys.push_back(r);
  }
  std::vector<Alt> alts;
  auto both = [&](const std::optional<Alt>& l, const std::optional<Alt>& r) {
    if (!l || !r) return;
    auto out = Joined(op, join.join_type, *l, *r, equalities);
    // The outermost DELIM_JOIN has its DELIM_GETs below it.
    if (out && delim && delim_joins_ == 0) out->fragment.delim = false;
    Keep(alts, std::move(out));
  };
  // The other side's keys in the order of this side's hash keys, when a join equality
  // carries each of them.
  auto partner = [&](const Alt& have, bool have_is_left) {
    std::vector<const dd::Expression*> keys;
    if (have.dist.kind != Kind::kHash) return keys;
    for (const auto& key : have.dist.keys) {
      const dd::Expression* found = nullptr;
      for (const auto& [l, r] : equalities) {
        const auto carried = Carried(have_is_left ? *l : *r);
        const auto* column = carried ? Find(key, carried->binding) : nullptr;
        if (column && column->exact && column->hashed_as == carried->hashed_as) found = have_is_left ? r : l;
      }
      if (!found) return std::vector<const dd::Expression*>{};
      keys.push_back(found);
    }
    return keys;
  };
  // Runtime filters: on equalities only (`=`: a NULL key matches nothing), compared in one type.
  std::vector<const dd::Expression*> left_filter_keys, right_filter_keys;
  if (options_.runtime_filters && On("runtime-filter") && op.type == dd::LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
    for (const auto& condition : op.Cast<dd::LogicalComparisonJoin>().conditions) {
      if (!condition.IsComparison() || condition.GetComparisonType() != dd::ExpressionType::COMPARE_EQUAL) continue;
      if (condition.GetLHS().GetReturnType() != condition.GetRHS().GetReturnType()) continue;
      left_filter_keys.push_back(&condition.GetLHS());
      right_filter_keys.push_back(&condition.GetRHS());
    }
  }
  // Both ways round: as the alternatives are, and with each moving side tested against a
  // filter of the other.
  auto both_filtered = [&](const Alt& l, const Alt& r, const std::optional<Alt>& lx, const std::optional<Alt>& rx) {
    both(lx, rx);
    if (left_filter_keys.empty()) return;
    both(Filtered(lx, l, left_op, op, r, right_op, left_filter_keys, right_filter_keys), rx);
    both(lx, Filtered(rx, r, right_op, op, l, left_op, right_filter_keys, left_filter_keys));
    if (!lx || !rx) return;
    // Both sides hashed by the join's keys: one side's sink builds the filter the other's tests.
    if (auto pair = SinkFiltered(*lx, l, left_op, op, *rx, right_op, left_filter_keys, right_filter_keys)) both(pair->first, pair->second);
    if (auto pair = SinkFiltered(*rx, r, right_op, op, *lx, left_op, right_filter_keys, left_filter_keys)) both(pair->second, pair->first);
  };
  for (const auto& l : lefts) {
    for (const auto& r : rights) {
      both(l, r);
      both_filtered(l, r, ToHash(l, left_op, left_keys, true), ToHash(r, right_op, right_keys, true));
      both_filtered(l, r, l, ToHash(r, right_op, partner(l, true), true));
      both_filtered(l, r, ToHash(l, left_op, partner(r, false), true), r);
      both(l, ToReplicated(r, right_op));
      both(ToReplicated(l, left_op), r);
      both_filtered(l, r, ToSingle(l, left_op), ToSingle(r, right_op));
    }
  }
  if (alts.empty()) throw NotPlaced("no placement for a join");
  return alts;
}

// DuckDB on each node orders a stage's joins (and picks each join's build side) from its own
// estimates: of an exchange input it has ours (the row count its scan is given), of a subtree
// the stage computes itself only its own. Where it takes a side for far more rows than we know
// it has (filters it guesses, keys it has no distinct counts of), it may join it last, after a
// big join it could have cut short: TPC-H Q21 at SF10 joins its 4,000 suppliers of one nation
// (20,000 to DuckDB) after orders and lineitem's 6.3M rows when they are computed in its stage
// (464-515 ms a node), first when they come as an input (325-359 ms). Making the side an input is
// the one way to give DuckDB our count: done where it costs at most a stage or two more, and
// little next to the other side's work (which a join done in the wrong order may multiply).
std::vector<Alt> Placer::AsInputs(dd::LogicalOperator& side_op, std::vector<Alt> alts, const std::vector<Alt>& others) {
  if (!On("broadcast") || side_op.type == dd::LogicalOperatorType::LOGICAL_DELIM_GET) return alts;
  auto optimizer = estimates_.optimizer_rows.find(&side_op);
  if (optimizer == estimates_.optimizer_rows.end() || optimizer->second < kMisjudged * Rows(side_op)) return alts;
  // An input: the side's rows sent by a stage of their own.
  auto input = [&side_op](const Alt& alt) {
    return alt.fragment.boundaries.size() == 1 && alt.fragment.boundaries[0].op == &side_op && alt.fragment.boundaries[0].stage;
  };
  std::vector<Alt> inputs;
  std::optional<double> local;
  for (const auto& alt : alts) {
    if (input(alt)) {
      Keep(inputs, alt);
      continue;
    }
    local = std::min(local.value_or(alt.Total()), alt.Total());
    // Computed once and sent to every task (rows every task computes alike are computed on the
    // asking node first).
    auto sent = alt.dist.kind == Kind::kReplicated ? ToSingle(alt, side_op) : std::optional<Alt>(alt);
    if (sent) Keep(inputs, ToReplicated(*sent, side_op));
  }
  if (!local || inputs.empty() || others.empty()) return alts;
  double best = inputs[0].Total();
  for (const auto& alt : inputs) best = std::min(best, alt.Total());
  double other = others[0].Total();
  for (const auto& alt : others) other = std::min(other, alt.Total());
  if (best - *local > std::min(kInputStages * rates_.stage_seconds, kInputShare * other)) return alts;
  // The inputs, and the side computed in the stage priced just above them: kept for where no
  // input can be had above (a join whose other side must see the rows where they are).
  for (auto& alt : alts) {
    if (input(alt)) continue;
    alt.cost += best - *local + rates_.stage_seconds;
    Keep(inputs, alt);
  }
  return inputs;
}

// Whether the join drops the rows of a side that match nothing on the other, and nothing else
// it gives depends on them: that side may lose such rows before the join.
bool DropsUnmatched(dd::JoinType type, bool left) {
  switch (type) {
    case dd::JoinType::INNER:
    case dd::JoinType::SEMI:
    case dd::JoinType::RIGHT_SEMI:
      return true;
    case dd::JoinType::RIGHT:
      return left;
    case dd::JoinType::LEFT:
    case dd::JoinType::SINGLE:
      return !left;
    default:
      // ANTI and MARK joins answer for the unmatched rows themselves (and NULL-aware ones for a
      // NULL key on either side); OUTER keeps them.
      return false;
  }
}

std::optional<Alt> Placer::Filtered(const std::optional<Alt>& moved, const Alt& before, dd::LogicalOperator& side_op,
                                    const dd::LogicalOperator& op, const Alt& build, dd::LogicalOperator& build_op,
                                    const std::vector<const dd::Expression*>& side_keys,
                                    const std::vector<const dd::Expression*>& build_keys) {
  if (!moved || side_keys.empty() || moved->cost >= kBanned || !options_.runtime_filters->scan_builds) return std::nullopt;
  // Only a stage this join's enforcer just closed, whose rows leave the tasks they are made in.
  if (moved->fragment.boundaries.size() != 1) return std::nullopt;
  const auto& boundary = moved->fragment.boundaries[0];
  if (boundary.what != Boundary::What::kInput || boundary.op != &side_op || !boundary.stage ||
      boundary.stage->what != Pending::What::kRows || !boundary.stage->on_workers || boundary.stage->id >= 0) {
    return std::nullopt;
  }
  if (!DropsUnmatched(op.Cast<dd::LogicalJoin>().join_type, &side_op == op.children[0].get())) return std::nullopt;
  // The build reads its own rows again, as a stage of its own: only rows it makes from scans,
  // never another stage's (which has one reader).
  if (build.fragment.Pinned()) return std::nullopt;
  for (const auto& b : build.fragment.boundaries) {
    if (b.what != Boundary::What::kScan) return std::nullopt;
  }
  const double probe_rows = Rows(side_op);
  // Priced against the exchange the side takes without the filter: a hash exchange moves each
  // row for less on the statement's critical path than a gather does.
  const double moving = moved->cost - before.cost;
  if (moving <= 0 || moving >= kBanned) return std::nullopt;
  const auto plan = options_.runtime_filters->choose(probe_rows, Passing(op, side_op, probe_rows), Rows(build_op), true,
                                                     moving / probe_rows, BuildKeys(op, build_op), build.dist.Partitioned());
  if (!plan) return std::nullopt;
  auto filter = std::make_shared<Pending>();
  filter->what = Pending::What::kFilter;
  filter->root = &build_op;
  filter->fragment = build.fragment;
  filter->on_workers = build.dist.Partitioned();
  filter->output = Output::kGather;
  filter->keys = build_keys;
  filter->filter_plan = *plan;
  Alt out = *moved;
  auto stage = std::make_shared<Pending>(*boundary.stage);  // the unfiltered alternative keeps its own
  stage->probes.push_back(Pending::Probe{filter, side_keys});
  out.fragment.boundaries[0].stage = std::move(stage);
  // The moving rows cost less by those that fail (FilterPass), each tested where it is; the
  // build costs its side's work again and each of its rows set in the filter, and its filters
  // go to the asking node, the merged one to every node.
  const double filter_bytes = static_cast<double>(std::max<int64_t>(plan->bytes, 0));
  out.spill = before.spill + build.spill;
  out.cost = before.cost + moving * FilterPass(plan->pass, build_op) +
             Work(before.dist, probe_rows, rates_.filter_row) + build.cost +
             Work(build.dist, Rows(build_op), rates_.filter_row) +
             filter_bytes * (filter->on_workers ? options_.tasks : 1) / rates_.gather_bytes_per_s +
             filter_bytes * (options_.tasks - 1) / rates_.exchange_bytes_per_s;
  // The filter's stage runs before the stage that tests it: on the nodes, with a stage's fixed
  // cost; on the asking node, as a statement of its own there.
  const double filter_stage = filter->on_workers ? rates_.stage_seconds : 0.0;
  out.latency = std::max(before.latency, build.latency + filter_stage) + rates_.stage_seconds;
  if (options_.runtime_filters->always && out.Total() >= moved->Total()) out.cost -= out.Total() - moved->Total() * 0.999;
  if (banned_.count(KeyOf(build_op, Output::kGather, Pending::What::kFilter))) out.cost += kBanned;
  return out;
}

double Placer::BuildKeys(const dd::LogicalOperator& op, const dd::LogicalOperator& build_op) const {
  // The distinct keys the estimates found on the build side of a one-key join (0: unknown).
  if (auto keys = estimates_.keys.find(&op); keys != estimates_.keys.end()) {
    return &build_op == op.children[0].get() ? keys->second.first : keys->second.second;
  }
  return 0;
}

double Placer::Passing(const dd::LogicalOperator& op, const dd::LogicalOperator& side_op, double probe_rows) const {
  // From the distinct counts when they gave this join's share of probe keys on the build side,
  // otherwise at most the join's rows.
  if (auto kept = estimates_.kept.find(&op); kept != estimates_.kept.end()) {
    return probe_rows * (&side_op == op.children[0].get() ? kept->second.first : kept->second.second);
  }
  return std::min(probe_rows, Rows(op));
}

std::optional<std::pair<Alt, Alt>> Placer::SinkFiltered(const Alt& moved, const Alt& before, dd::LogicalOperator& side_op,
                                                        const dd::LogicalOperator& op, const Alt& build, dd::LogicalOperator& build_op,
                                                        const std::vector<const dd::Expression*>& side_keys,
                                                        const std::vector<const dd::Expression*>& build_keys) {
  if (side_keys.empty()) return std::nullopt;
  // A hash exchange of the side's rows on the nodes that this join's enforcer just closed.
  const auto closed = [](const Alt& alt, const dd::LogicalOperator& root) -> const Boundary* {
    if (alt.fragment.boundaries.size() != 1) return nullptr;
    const auto& boundary = alt.fragment.boundaries[0];
    if (boundary.what != Boundary::What::kInput || boundary.op != &root || !boundary.stage) return nullptr;
    const auto& stage = *boundary.stage;
    if (stage.what != Pending::What::kRows || !stage.on_workers || stage.id >= 0 || stage.output != Output::kHash) return nullptr;
    return &boundary;
  };
  const auto* probe = closed(moved, side_op);
  // The build side's keys come from a hash exchange below it on the same keys: this join's own
  // enforcer's, or an earlier one's the build side reads as it is, through operators that only
  // keep or drop rows of it (projections, filters, joins), so every key the build side holds was
  // one that exchange's sink sent, and a filter of what it sent passes every row that joins.
  size_t sink_at = 0;
  const Boundary* sink = closed(build, build_op);
  bool sink_keys = sink && sink->stage->keys == build_keys;
  if (!sink) {
    std::vector<KeyColumn> wanted;
    for (const auto* key : build_keys) {
      auto carried = Carried(*key);
      if (!carried) return std::nullopt;
      wanted.push_back(*carried);
    }
    if (auto found = KeySource(build, build_op, wanted)) {
      sink_at = *found;
      sink = &build.fragment.boundaries[sink_at];
      sink_keys = true;
    }
  }
  if (!probe || !sink) return std::nullopt;
  if (!DropsUnmatched(op.Cast<dd::LogicalJoin>().join_type, &side_op == op.children[0].get())) return std::nullopt;
  // The sink hashes its keys as it partitions them: exactly the filter's keys, in the filter's
  // order, each in the type the join compares it in (as the probe hashes its side's).
  if (!sink->stage->agree || sink->stage->sink_filter || !sink_keys) return std::nullopt;
  // The tested stage starts (and opens what it reads) only once the build's stage has ended: no
  // stage the build needs may also send to it, or that stage would wait for a reader that waits.
  std::set<const Pending*> below_build;
  std::function<void(const Pending&, std::set<const Pending*>&)> collect = [&](const Pending& stage, std::set<const Pending*>& into) {
    for (const auto& boundary : stage.fragment.boundaries) {
      if (boundary.stage && into.insert(boundary.stage.get()).second) collect(*boundary.stage, into);
    }
  };
  collect(*sink->stage, below_build);
  std::set<const Pending*> below_probe;
  collect(*probe->stage, below_probe);
  for (const auto* stage : below_probe) {
    if (below_build.count(stage)) return std::nullopt;
  }
  const double probe_rows = Rows(side_op);
  const double moving = moved.cost - before.cost;
  if (moving <= 0 || moving >= kBanned) return std::nullopt;
  // The filter holds every key the sink sends: the build side's own, or (an earlier exchange's)
  // those of the rows it sent, of which the build side kept some. Sized for those, and it lets
  // through the probe rows whose key is among them: as many more as the sink's rows are.
  double passing = Passing(op, side_op, probe_rows);
  double sent = Rows(build_op), keys = BuildKeys(op, build_op);
  if (sink->op != &build_op) {
    sent = std::max(sent, Rows(*sink->op));
    passing = std::min(probe_rows, passing * sent / std::max(1.0, Rows(build_op)));
    keys = 0;  // not counted: as many as the rows sent
  }
  const auto plan = options_.runtime_filters->choose(probe_rows, passing, sent, false, moving / probe_rows, keys, true);
  if (!plan) return std::nullopt;
  auto builds = std::make_shared<Pending>(*sink->stage);  // the alternatives without keep their own
  builds->sink_filter = true;
  builds->filter_plan = *plan;
  auto tests = std::make_shared<Pending>(*probe->stage);
  tests->probes.push_back(Pending::Probe{builds, side_keys});
  Alt build_out = build;
  build_out.fragment.boundaries[sink_at].stage = builds;
  Alt probe_out = moved;
  probe_out.fragment.boundaries[0].stage = std::move(tests);
  // The moving rows cost less by those that fail (FilterPass: the sink's rows estimated or not),
  // each tested where it is, and the sink sets each row it sends in its filter; the tasks'
  // filters go to the asking node and the merged one to every task. The stage that
  // tests them starts only when the build side's stage has sent its last row: its fixed cost
  // follows that stage's on the critical path (the work of both sides already adds up).
  const double filter_bytes = static_cast<double>(std::max<int64_t>(plan->bytes, 0));
  probe_out.spill = before.spill;
  probe_out.cost = before.cost + moving * FilterPass(plan->pass, *sink->op) +
                   Work(before.dist, probe_rows, rates_.filter_row) + Work(build.dist, sent, rates_.filter_row) +
                   filter_bytes * options_.tasks / rates_.gather_bytes_per_s +
                   filter_bytes * (options_.tasks - 1) / rates_.exchange_bytes_per_s;
  // Two hops on the critical path: the tasks' filters to the asking node once the build's stage
  // ends, the merged one back to every task before the tested stage opens. Measured (TPC-H Q2,
  // SF10, 3 nodes): the sink-filtered plan 0.18 s against 0.11 s for the one with no exchange,
  // which one hop priced 5 ms dearer.
  probe_out.latency = std::max(moved.latency, build.latency + 2 * rates_.stage_seconds);
  if (options_.runtime_filters->always && probe_out.Total() >= moved.Total()) {
    probe_out.cost -= probe_out.Total() - moved.Total() * 0.999;
  }
  return std::make_pair(std::move(probe_out), std::move(build_out));
}

std::vector<Alt> Placer::Limit(dd::LogicalOperator& op) {
  auto& child = *op.children[0];
  uint64_t keep = 0;
  bool constant = false;
  if (op.type == dd::LogicalOperatorType::LOGICAL_TOP_N) {
    auto& top = op.Cast<dd::LogicalTopN>();
    keep = top.limit + top.offset;
    constant = true;
  } else {
    auto& limit = op.Cast<dd::LogicalLimit>();
    const auto offset = limit.offset_val.Type();
    if (limit.limit_val.Type() == dd::LimitNodeType::CONSTANT_VALUE &&
        (offset == dd::LimitNodeType::UNSET || offset == dd::LimitNodeType::CONSTANT_VALUE)) {
      keep = limit.limit_val.GetConstantValue() + (offset == dd::LimitNodeType::UNSET ? 0 : limit.offset_val.GetConstantValue());
      constant = true;
    }
  }
  // A top-N compares each row with the few it keeps: about a row's pass through a filter.
  const double per_row = rates_.row;
  std::vector<Alt> alts;
  for (const auto& alt : Place(child)) {
    if (alt.dist.Partitioned() && constant && On("partial") && !alt.fragment.Pinned()) {
      // Each task keeps its first limit + offset rows; the asking node takes its rows from those.
      Alt partial = alt;
      partial.cost += Work(alt.dist, Rows(child), per_row);
      Alt out = Closed(partial, op, Output::kGather, Pending::What::kPartialLimit);
      out.fragment.boundaries[0].stage->limit = keep;
      out.fragment.boundaries[0].op = &child;
      const double sent = std::min<double>(static_cast<double>(keep) * options_.tasks, Rows(child));
      out.cost += GatherSeconds(sent * RowBytes(child)) + Work(Gathered(), sent, per_row);
      Keep(alts, std::move(out));
    }
    if (auto single = ToSingle(alt, child)) {
      single->cost += Work(single->dist, Rows(child), per_row);
      // A top-N holds the rows it keeps; a LIMIT passes them on.
      Keep(alts, op.type == dd::LogicalOperatorType::LOGICAL_TOP_N ? AfterHolding(std::move(*single)) : std::move(*single));
    }
  }
  if (alts.empty()) throw NotPlaced("no placement for a LIMIT");
  return alts;
}

std::vector<Alt> Placer::Window(dd::LogicalWindow& window) {
  auto& child = *window.children[0];
  std::vector<Alt> alts;
  bool same_partitions = !window.expressions.empty();
  std::string first;
  for (const auto& expression : window.expressions) {
    if (expression->GetExpressionClass() != dd::ExpressionClass::BOUND_WINDOW) return AllSingle(window);
    std::string partitions;
    for (const auto& partition : expression->Cast<dd::BoundWindowExpression>().Partitions()) partitions += partition->ToString() + ",";
    if (&expression == &window.expressions[0]) first = partitions;
    if (partitions.empty() || partitions != first) same_partitions = false;
  }
  for (const auto& alt : Place(child)) {
    if (alt.dist.Partitioned()) {
      // Complete in each task: every window's partitions are whole in one task.
      bool local = On("local");
      for (const auto& expression : window.expressions) {
        local = local && KeysWithin(alt.dist, Images(expression->Cast<dd::BoundWindowExpression>().Partitions()));
      }
      if (local) {
        Alt out = alt;
        out.cost += Work(out.dist, Rows(child), rates_.sort_row);
        Keep(alts, std::move(out));
      } else if (same_partitions && On("local")) {
        auto hashed = ToHash(alt, child, Pointers(window.expressions[0]->Cast<dd::BoundWindowExpression>().Partitions()), false);
        if (hashed) hashed->cost += Work(hashed->dist, Rows(child), rates_.sort_row);
        Keep(alts, std::move(hashed));
      }
    }
    if (auto single = ToSingle(alt, child)) {
      single->cost += Work(single->dist, Rows(child), rates_.sort_row);
      Keep(alts, AfterHolding(std::move(*single)));
    }
  }
  if (alts.empty()) throw NotPlaced("no placement for a window");
  return alts;
}

std::vector<Alt> Placer::Distinct(dd::LogicalDistinct& distinct, bool align_distinct) {
  auto& child = *distinct.children[0];
  const bool plain = distinct.distinct_type == dd::DistinctType::DISTINCT && !distinct.order_by;
  // EXCEPT may need the DISTINCT rows on the same task as matching rows
  // from its other side. Repartition before dropping duplicates. Each task
  // then has every occurrence of a row, including any NULLs in that row.
  const bool align =
      align_distinct && plain && On("local") &&
      std::all_of(distinct.distinct_targets.begin(), distinct.distinct_targets.end(), [](const auto& target) {
        return target->GetExpressionClass() == dd::ExpressionClass::BOUND_COLUMN_REF &&
               BinarySetColumn(target->GetReturnType());
      });
  std::vector<Alt> alts;
  for (const auto& alt : Place(child)) {
    if (alt.dist.Partitioned()) {
      if (align) {
        if (auto hashed = ToHash(alt, child, Pointers(distinct.distinct_targets), true)) {
          hashed->cost += Work(hashed->dist, Rows(child), rates_.build_row);
          Hold(*hashed, Spill(hashed->dist, Rows(distinct), RowBytes(distinct)));
          Keep(alts, std::move(*hashed));
        }
      }
      if (On("local") && KeysWithin(alt.dist, Images(distinct.distinct_targets))) {
        Alt out = alt;
        out.cost += Work(out.dist, Rows(child), rates_.build_row);
        Hold(out, Spill(out.dist, Rows(distinct), RowBytes(distinct)));
        Keep(alts, std::move(out));
      } else if (plain && On("partial") && !alt.fragment.Pinned()) {
        // Each task drops its own duplicates; the asking node drops the rest.
        Alt partial = alt;
        partial.cost += Work(alt.dist, Rows(child), rates_.build_row);
        const double sent = std::min(Rows(distinct) * options_.tasks, Rows(child));
        const double held =
            rechecked_.empty()
                ? sent
                : std::max(sent, std::min(EstimatedRows(distinct) * options_.tasks, EstimatedRows(child)));
        Hold(partial, Spill(alt.dist, held, RowBytes(distinct)));
        Alt out = Closed(partial, distinct, Output::kGather);
        out.fragment.boundaries[0].op = &child;
        out.cost += GatherSeconds(sent * RowBytes(distinct)) + Work(Gathered(), sent, rates_.build_row);
        Hold(out, Spill(Distribution{}, Rows(distinct), RowBytes(distinct)));
        Keep(alts, std::move(out));
      }
    } else if (alt.dist.kind == Kind::kReplicated && !Volatile(distinct) && distinct.distinct_type == dd::DistinctType::DISTINCT) {
      Alt out = alt;
      out.cost += Work(out.dist, Rows(child), rates_.build_row);
      Hold(out, Spill(out.dist, Rows(distinct), RowBytes(distinct)));
      Keep(alts, std::move(out));
    }
    if (auto single = ToSingle(alt, child)) {
      single->cost += Work(single->dist, Rows(child), rates_.build_row);
      Hold(*single, Spill(single->dist, Rows(distinct), RowBytes(distinct)));
      Keep(alts, AfterHolding(std::move(*single)));
    }
  }
  if (alts.empty()) throw NotPlaced("no placement for a DISTINCT");
  return alts;
}

std::vector<Alt> Placer::Except(dd::LogicalOperator& op) {
  if (!On("except") || op.Cast<dd::LogicalSetOperation>().setop_all || !On("colocated") || !On("hash") ||
      !On("local") || op.children.size() != 2 || op.types.empty())
    return AllSingle(op);
  if (!dd::Settings::Get<dd::DefaultCollationSetting>(context_).empty() ||
      !std::all_of(op.types.begin(), op.types.end(), BinarySetColumn))
    return AllSingle(op);
  for (auto& child : op.children) {
    if (child->types != op.types || !std::all_of(child->types.begin(), child->types.end(), BinarySetColumn))
      return AllSingle(op);
  }
  // Plan each child once, even for a chain of EXCEPTs. Keep the asking
  // node's alternatives alongside the fully partitioned one.
  std::vector<std::vector<Alt>> inputs;
  for (auto& child : op.children) inputs.push_back(Place(*child, true));
  auto alts = AllSingle(op, inputs);
  Alt out;
  out.dist.kind = Kind::kHash;
  const auto output = op.GetColumnBindings();
  if (output.size() != op.types.size()) return alts;
  for (size_t k = 0; k < output.size(); ++k) out.dist.keys.push_back({KeyColumn{output[k], op.types[k].ToString()}});
  // Both sides must hash all output columns in the same order and type.
  // An optimizer's compressed representation isn't enough to align them.
  for (size_t i = 0; i < inputs.size(); ++i) {
    const auto bindings = op.children[i]->GetColumnBindings();
    if (bindings.size() != output.size()) return alts;
    const Alt* best = nullptr;
    for (const auto& alt : inputs[i]) {
      if (alt.dist.kind != Kind::kHash || alt.dist.keys.size() != bindings.size() || alt.fragment.Pinned()) continue;
      bool aligned = true;
      for (size_t k = 0; k < bindings.size(); ++k) {
        const auto* have = Find(alt.dist.keys[k], bindings[k]);
        if (!have || !have->exact || have->hashed_as != out.dist.keys[k].front().hashed_as) {
          aligned = false;
          break;
        }
      }
      if (aligned && (!best || alt.Total() < best->Total())) best = &alt;
    }
    if (!best) return alts;
    out.cost += best->cost + Work(best->dist, Rows(*op.children[i]), rates_.build_row);
    out.spill += best->spill;
    out.latency = std::max(out.latency, best->latency);
    out.dist.busiest = std::max(out.dist.busiest, best->dist.busiest);
    Merge(out.fragment, best->fragment);
  }
  Keep(alts, std::move(out));
  return alts;
}

std::vector<Alt> Placer::Union(dd::LogicalOperator& op) {
  auto alts = AllSingle(op);
  if (!op.Cast<dd::LogicalSetOperation>().setop_all) return alts;
  // UNION ALL of shares is a share of the UNION ALL.
  Alt shared;
  shared.dist.kind = Kind::kArbitrary;
  for (auto& child : op.children) {
    std::optional<Alt> best;
    for (const auto& alt : Place(*child)) {
      if (alt.dist.Partitioned() && !alt.fragment.Pinned() && (!best || alt.Total() < best->Total())) best = alt;
    }
    if (!best) return alts;
    shared.cost += best->cost + Work(shared.dist, Rows(*child), rates_.row);
    shared.spill += best->spill;
    shared.latency = std::max(shared.latency, best->latency);
    Merge(shared.fragment, best->fragment);
  }
  Keep(alts, std::move(shared));
  return alts;
}

// A VALUES list: computed on the asking node, or, when every value is a constant expression,
// computed by every task itself: nothing is sent for it.
std::vector<Alt> Placer::Values(dd::LogicalOperator& op) {
  auto alts = AllSingle(op);
  if (!On("replicated") || op.children.size() != 1 || op.children[0]->type != dd::LogicalOperatorType::LOGICAL_DUMMY_SCAN) return alts;
  for (const auto& row : op.Cast<dd::LogicalExpressionGet>().expressions) {
    for (const auto& value : row) {
      if (value->IsVolatile() || !value->IsFoldable()) return alts;
    }
  }
  Alt replicated;
  replicated.dist.kind = Kind::kReplicated;
  replicated.cost = Work(replicated.dist, Rows(op), rates_.row);
  Keep(alts, std::move(replicated));
  return alts;
}

double Placer::Unfiltered(const dd::LogicalOperator& op) {
  if (estimates_.counted_rows.count(&op)) return 0;
  switch (op.type) {
    case dd::LogicalOperatorType::LOGICAL_GET: {
      auto& get = const_cast<dd::LogicalOperator&>(op).Cast<dd::LogicalGet>();
      if (!get.table_filters.HasFilters() || !get.function.cardinality) return 0;
      auto stats = get.function.cardinality(context_, get.bind_data.get());
      return stats && stats->has_estimated_cardinality ? static_cast<double>(stats->estimated_cardinality) : 0;
    }
    case dd::LogicalOperatorType::LOGICAL_FILTER: {
      if (op.children.size() != 1) return 0;
      const double below = Unfiltered(*op.children[0]);
      return below > 0 ? below : Rows(*op.children[0]);
    }
    case dd::LogicalOperatorType::LOGICAL_PROJECTION:
      return op.children.size() == 1 ? Unfiltered(*op.children[0]) : 0;
    default:
      return 0;
  }
}

bool Placer::Counted(const dd::LogicalOperator& op) const {
  if (estimates_.counted_rows.count(&op)) return true;
  switch (op.type) {
    case dd::LogicalOperatorType::LOGICAL_GET: {
      const auto& get = op.Cast<dd::LogicalGet>();
      if (!get.table_filters.GetMultiColumnFilters().empty()) return false;
      for (const auto& entry : get.table_filters) {
        if (!KeepsEveryValue(entry.Filter())) return false;
      }
      return true;
    }
    case dd::LogicalOperatorType::LOGICAL_PROJECTION:
      return op.children.size() == 1 && Counted(*op.children[0]);
    default:
      return false;
  }
}

double Placer::Busiest(double values) const { return BusiestShareOf(values, options_.tasks); }

double Placer::Hedged(const dd::LogicalOperator& op) {
  const double rows = Rows(op);
  const double before = Unfiltered(op);
  return before > rows ? (rows + before) / 2 : rows;
}

double Placer::TextBytes(const dd::LogicalOperator& op) const {
  double bytes = 0;
  const auto bindings = const_cast<dd::LogicalOperator&>(op).GetColumnBindings();
  for (size_t i = 0; i < op.types.size(); ++i) {
    if (op.types[i].InternalType() != dd::PhysicalType::VARCHAR) continue;
    auto found = bindings.size() == op.types.size() ? widths_.find(bindings[i]) : widths_.end();
    bytes += found != widths_.end() ? found->second : rates_.variable_bytes;
  }
  return bytes;
}

double Placer::RowBytes(const dd::LogicalOperator& op) const {
  if (op.types.empty()) return 8.0 * static_cast<double>(std::max<size_t>(1, const_cast<dd::LogicalOperator&>(op).GetColumnBindings().size()));
  double bytes = 0;
  const auto bindings = const_cast<dd::LogicalOperator&>(op).GetColumnBindings();
  for (size_t i = 0; i < op.types.size(); ++i) {
    const auto& type = op.types[i];
    switch (type.InternalType()) {
      case dd::PhysicalType::VARCHAR: {
        auto found = bindings.size() == op.types.size() ? widths_.find(bindings[i]) : widths_.end();
        bytes += found != widths_.end() ? found->second : rates_.variable_bytes;
        break;
      }
      case dd::PhysicalType::LIST:
      case dd::PhysicalType::STRUCT:
      case dd::PhysicalType::ARRAY:
        bytes += 2 * rates_.variable_bytes;
        break;
      case dd::PhysicalType::BOOL:
      case dd::PhysicalType::INT8:
      case dd::PhysicalType::UINT8:
        bytes += 1;
        break;
      case dd::PhysicalType::INT16:
      case dd::PhysicalType::UINT16:
        bytes += 2;
        break;
      case dd::PhysicalType::INT32:
      case dd::PhysicalType::UINT32:
      case dd::PhysicalType::FLOAT:
        bytes += 4;
        break;
      case dd::PhysicalType::INT128:
      case dd::PhysicalType::UINT128:
      case dd::PhysicalType::INTERVAL:
        bytes += 16;
        break;
      default:
        bytes += 8;
        break;
    }
  }
  return std::max(bytes, 1.0);
}

std::vector<Alt> Placer::Place(dd::LogicalOperator& op, bool align_distinct) {
  switch (op.type) {
    case dd::LogicalOperatorType::LOGICAL_GET:
      return Scan(op.Cast<dd::LogicalGet>());
    case dd::LogicalOperatorType::LOGICAL_DELIM_GET: {
      // The distinct keys of its DELIM_JOIN's other side, as the task that runs the join has them.
      Alt alt;
      alt.dist.kind = Kind::kReplicated;
      alt.fragment.delim = true;
      alt.cost = Work(alt.dist, Rows(op), rates_.row);
      return {alt};
    }
    case dd::LogicalOperatorType::LOGICAL_CTE_REF: {
      Alt alt;
      alt.fragment.ctes.insert(op.Cast<dd::LogicalCTERef>().cte_index.index);
      alt.cost = Work(alt.dist, Rows(op), rates_.row);
      return {alt};
    }
    case dd::LogicalOperatorType::LOGICAL_DUMMY_SCAN:
    case dd::LogicalOperatorType::LOGICAL_EMPTY_RESULT: {
      Alt single, replicated;
      replicated.dist.kind = Kind::kReplicated;
      if (options_.tasks > 1) return {single, replicated};
      return {single};
    }
    case dd::LogicalOperatorType::LOGICAL_EXPRESSION_GET:
      return Values(op);
    case dd::LogicalOperatorType::LOGICAL_PROJECTION:
    case dd::LogicalOperatorType::LOGICAL_FILTER:
      return RowLocal(op, align_distinct);
    case dd::LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
      return Aggregate(op.Cast<dd::LogicalAggregate>());
    case dd::LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
    case dd::LogicalOperatorType::LOGICAL_DELIM_JOIN:
    case dd::LogicalOperatorType::LOGICAL_ASOF_JOIN:
    case dd::LogicalOperatorType::LOGICAL_ANY_JOIN:
    case dd::LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
      return Join(op);
    case dd::LogicalOperatorType::LOGICAL_TOP_N:
    case dd::LogicalOperatorType::LOGICAL_LIMIT:
      return Limit(op);
    case dd::LogicalOperatorType::LOGICAL_WINDOW:
      return Window(op.Cast<dd::LogicalWindow>());
    case dd::LogicalOperatorType::LOGICAL_DISTINCT:
      return Distinct(op.Cast<dd::LogicalDistinct>(), align_distinct);
    case dd::LogicalOperatorType::LOGICAL_EXCEPT:
      return Except(op);
    case dd::LogicalOperatorType::LOGICAL_UNION:
      return Union(op);
    case dd::LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
    case dd::LogicalOperatorType::LOGICAL_RECURSIVE_CTE: {
      auto alts = AllSingle(op);
      alts[0].fragment.ctes.erase(op.Cast<dd::LogicalCTE>().table_index.index);
      return alts;
    }
    default:
      // Sorts, INTERSECT, and whatever has no rule yet: on the asking node, over
      // whatever its inputs could do across the nodes.
      return AllSingle(op);
  }
}

// ---------------------------------------------------------------------------------------------
// Writing the stages

std::string Placer::InputSql(const PendingPtr& stage, int task) {
  InputRef input;
  input.stage = stage->id;
  input.output = stage->output;
  input.producer_tasks = stage->on_workers ? options_.tasks : 1;
  input.task = task;
  return options_.input_sql(input, out_.stages);
}

Replacements Placer::Replace(dd::LogicalOperator& root, const Fragment& fragment, int task) {
  Replacements replacements;
  std::set<const dd::LogicalOperator*> replaced;
  for (const auto& boundary : fragment.boundaries) {
    replaced.insert(boundary.op);
    switch (boundary.what) {
      case Boundary::What::kScan: {
        auto& get = boundary.op->Cast<dd::LogicalGet>();
        std::string predicate;
        if (task >= 0) {
          predicate = boundary.split.predicates[task];
        } else {
          // One statement for every task: each takes the share under its own name.
          predicate = "CASE " + options_.task_name_sql;
          for (size_t i = 0; i < options_.task_names.size(); ++i) {
            predicate += " WHEN '" + dd::StringUtil::Replace(options_.task_names[i], "'", "''") + "' THEN (" + boundary.split.predicates[i] + ")";
          }
          predicate += " ELSE FALSE END";
        }
        replacements.push_back(dd::LogicalPlanSQLExportReplacement{
            get, ScanWhere(context_, get, predicate, options_.at_version ? options_.at_version(get) : "")});
        break;
      }
      case Boundary::What::kInput:
        replacements.push_back(dd::LogicalPlanSQLExportReplacement{
            *boundary.op, Input(context_, boundary.stage->fields, InputSql(boundary.stage, task),
                                boundary.stage->output == Output::kGather ? &options_.restore_state : nullptr)});
        break;
      case Boundary::What::kFinal:
        replacements.push_back(dd::LogicalPlanSQLExportReplacement{
            *boundary.op, FinalAggregate(context_, boundary.stage->split, InputSql(boundary.stage, task),
                                         boundary.stage->combined.empty() ? nullptr : &boundary.stage->combined)});
        break;
    }
  }
  if (options_.at_version) {
    // Every other catalog table the fragment reads, at the statement's snapshot.
    std::function<void(dd::LogicalOperator&)> pin = [&](dd::LogicalOperator& op) {
      if (replaced.count(&op)) return;
      if (op.type == dd::LogicalOperatorType::LOGICAL_GET) {
        auto& get = op.Cast<dd::LogicalGet>();
        const std::string at = options_.at_version(get);
        if (!at.empty()) replacements.push_back(dd::LogicalPlanSQLExportReplacement{get, ScanWhere(context_, get, "", at)});
      }
      for (auto& child : op.children) pin(*child);
    };
    pin(root);
  }
  return replacements;
}

const char* Name(Output output) {
  switch (output) {
    case Output::kResult: return "result";
    case Output::kGather: return "gather";
    case Output::kHash: return "hash";
    case Output::kBroadcast: return "broadcast";
  }
  return "";
}

int Placer::Write(const PendingPtr& pending) {
  if (pending->id >= 0) return pending->id;
  Stage stage;
  for (const auto& boundary : pending->fragment.boundaries) {
    if (boundary.stage) stage.inputs.push_back(Write(boundary.stage));
    if (boundary.what == Boundary::What::kScan && !boundary.split.share.counts.empty()) {
      stage.shares.push_back(boundary.split.share);
    }
  }
  // Follow logical operator identity. A different join elsewhere in the
  // statement can have its own hash stage without helping this semi join.
  if (pending->on_workers && pending->output == Output::kHash && !stage.shares.empty() &&
      rechecked_.count(pending->root))
    hashed_input_ = true;
  for (const auto& probe : pending->probes) stage.filters.push_back(Write(probe.filter));
  pending->id = stage.id = static_cast<int>(out_.stages.size());
  try {
    WriteTasks(pending, stage);
  } catch (const NotPlaced& e) {
    throw StageFailed{KeyOf(*pending->root, pending->output, pending->what), e.what()};
  }
  out_.stages.push_back(std::move(stage));
  return pending->id;
}

std::optional<std::string> Placer::KeySql(const Pending& pending, const dd::Expression& key, const dd::LogicalType* cast,
                                          std::string* why) {
  bool optimizer_typed = false;
  dd::BoundExpressionSQLExportContext resolve;
  resolve.client_context = &context_;
  resolve.resolve_binding = [&](const dd::ColumnBinding& binding) -> dd::optional<dd::ResolvedSQLColumnReference> {
    for (size_t i = 0; i < pending.fields.size(); ++i) {
      if (pending.fields[i].source_binding != binding) continue;
      dd::ResolvedSQLColumnReference reference;
      reference.names.push_back(dd::Identifier("c" + std::to_string(i)));
      reference.type = pending.fields[i].type;
      // The plan may hold the column in a narrower type than its SQL has (compressed
      // materialization); the SQL here works on the SQL type.
      reference.optimizer_type = pending.fields[i].optimizer_type;
      if (reference.optimizer_type && *reference.optimizer_type != reference.type) optimizer_typed = true;
      return reference;
    }
    return {};
  };
  auto exported = dd::BoundExpressionSQLExporter::Export(key, resolve);
  if (exported.HasError()) {
    if (why) {
      *why = "a key could not be written as SQL:";
      for (const auto& issue : exported.GetIssues()) *why += " " + issue.message;
      *why += " [" + key.ToString() + "]";
    }
    return std::nullopt;
  }
  std::string text = exported.GetValue()->ToString();
  if (cast) {
    // Where the plan's type is not the SQL's, that type is not known to hold the SQL's values.
    if (optimizer_typed) {
      if (why) *why = "a join key's type in the plan is not its SQL type";
      return std::nullopt;
    }
    text = "CAST(" + text + " AS " + cast->ToString() + ")";
  }
  return text;
}

void Placer::WriteTasks(const PendingPtr& pending, Stage& stage) {
  stage.on_workers = pending->on_workers;
  stage.output = pending->output;
  auto& root = *pending->root;
  stage.what = dd::LogicalOperatorToString(root.type);
  const double every = pending->on_workers ? options_.tasks : 1;
  switch (pending->what) {
    case Pending::What::kRows:
      stage.rows = Rows(root);
      break;
    case Pending::What::kPartialAggregate:  // at most every group from every task
      stage.rows = root.children.empty() ? Rows(root) * every : std::min(Rows(root) * every, Rows(*root.children[0]));
      break;
    case Pending::What::kPartialLimit:
      stage.rows = std::min(static_cast<double>(pending->limit) * every, Rows(root));
      break;
    case Pending::What::kFilter:  // one filter a task
      stage.rows = every;
      stage.filter = true;
      stage.what = "runtime filter of " + stage.what;
      break;
  }
  if (pending->sink_filter) stage.sink_filter_bytes = pending->filter_plan.bytes;
  if (!pending->probes.empty()) {
    for (const auto& probe : pending->probes) stage.rows *= probe.filter->filter_plan.pass;
    stage.rows = std::max(stage.rows, 1.0);
  }
  const int tasks = TaskStatements(pending->on_workers);
  for (int task = 0; task < tasks; ++task) {
    // One statement for all tasks: its reads are of "the task that runs it" (-1).
    const auto replacements = Replace(root, pending->fragment, pending->on_workers && !options_.task_names.empty() ? -1 : task);
    std::string sql;
    switch (pending->what) {
      case Pending::What::kPartialAggregate: {
        auto& aggregate = root.Cast<dd::LogicalAggregate>();
        pending->split = SplitAggregate(context_, aggregate, Export(context_, aggregate, replacements));
        sql = pending->split.partial_sql;
        stage.partial_aggregate = true;
        if (task == 0) stage.what = "partial " + stage.what;
        if (task == 0 && options_.combine_states && pending->output == Output::kGather) {
          // The states' bound types, from the partial half as the tasks will bind it.
          dd::Planner bound(context_);
          try {
            DeclareGathered(stage);
            BindShape(sql, bound);
          } catch (const NotPlaced&) {
            throw;
          } catch (const std::exception& e) {
            throw NotPlaced(std::string("a partial aggregate does not bind: ") + e.what());
          }
          for (size_t state : pending->split.states) {
            if (state >= bound.types.size()) throw NotPlaced("a partial aggregate binds to other columns than it was written with");
            pending->combined.push_back(options_.combine_states("a" + std::to_string(state), bound.types[state]));
          }
        }
        break;
      }
      case Pending::What::kPartialLimit:
        if (task == 0) stage.what = "partial " + stage.what;
        [[fallthrough]];
      case Pending::What::kFilter:
      case Pending::What::kRows: {
        const auto names = StageColumns(root.GetColumnBindings().size());
        auto exported = Export(context_, root, replacements, &names);
        pending->fields = exported.fields;
        // Every broadcast reader sees the same rows. Hash readers see a subset
        // whose key distribution need not resemble the source's.
        if (task == 0 && stage.output == Output::kBroadcast && pending->what == Pending::What::kRows &&
            !estimates_.distinct.empty()) {
          for (size_t i = 0; i < exported.fields.size(); ++i) {
            const auto& binding = exported.fields[i].source_binding;
            auto found = estimates_.distinct.find({binding.table_index.index, binding.column_index.GetIndex()});
            if (found == estimates_.distinct.end()) continue;
            if (stage.distinct.empty()) stage.distinct.resize(exported.fields.size());
            const double count = std::min(stage.rows, found->second);
            if (count >= 1 && count < static_cast<double>(INT64_MAX)) stage.distinct[i] = static_cast<int64_t>(count);
          }
        }
        if (pending->what == Pending::What::kPartialLimit) {
          sql = PartialLimitSql(std::move(exported), pending->limit);
        } else {
          sql = ToSql(exported);
        }
        break;
      }
    }
    if (pending->what == Pending::What::kFilter) {
      // The build: the root's rows, their keys hashed as the join compares them (as the probe
      // hashes its side's: the two sides' keys are of one type).
      std::vector<std::string> keys;
      std::string hash;
      for (const auto* key : pending->keys) {
        std::string why;
        auto text = KeySql(*pending, *key, &key->GetReturnType(), &why);
        if (!text) throw NotPlaced("a runtime filter's " + why);
        hash += (hash.empty() ? "" : ", ") + *text;
        keys.push_back(std::move(*text));
      }
      sql = options_.runtime_filters->build_sql(sql, "hash(" + hash + ")", keys, pending->filter_plan);
    }
    if (!pending->probes.empty()) {
      // Rows whose keys fail a filter of the other side of their join never leave the task.
      std::string where;
      for (const auto& probe : pending->probes) {
        std::string hash;
        for (const auto* key : probe.keys) {
          auto text = KeySql(*pending, *key, &key->GetReturnType(), nullptr);
          if (!text) {
            hash.clear();  // not testable: the rows pass untested
            break;
          }
          hash += (hash.empty() ? "" : ", ") + *text;
        }
        if (hash.empty()) continue;
        where += (where.empty() ? "" : " AND ") + options_.runtime_filters->probe_sql(probe.filter->id, out_.stages, "hash(" + hash + ")");
      }
      if (!where.empty()) sql = "SELECT * FROM (" + sql + ") AS __hc_probe WHERE " + where;
    }
    if (pending->output == Output::kHash && pending->what == Pending::What::kPartialAggregate) {
      // A partial aggregate's states go to the task of their groups: the group columns are the keys.
      if (pending->split.group_columns.empty()) throw NotPlaced("a partial aggregate without groups is not exchanged by them");
      std::string keys;
      for (size_t i = 0; i < pending->split.group_columns.size(); ++i) {
        keys += ", " + pending->split.group_columns[i] + " AS k" + std::to_string(i);
      }
      sql = "SELECT *" + keys + " FROM (" + sql + ") AS __hc_rows";
      stage.key_columns = static_cast<int>(pending->split.group_columns.size());
    } else if (pending->output == Output::kHash) {
      std::string keys;
      for (size_t i = 0; i < pending->keys.size(); ++i) {
        std::string why;
        auto text = KeySql(*pending, *pending->keys[i], pending->agree ? &pending->keys[i]->GetReturnType() : nullptr, &why);
        if (!text) throw NotPlaced((pending->agree ? "a hash key: " : "") + why);
        keys += ", " + *text + " AS k" + std::to_string(i);
      }
      sql = "SELECT *" + keys + " FROM (" + sql + ") AS __hc_rows";
      stage.key_columns = static_cast<int>(pending->keys.size());
    }
    stage.task_sql.push_back(std::move(sql));
  }
  if (options_.bind_exchange_stages && (stage.output == Output::kHash || stage.output == Output::kBroadcast)) {
    // The columns as the tasks will bind them: what the exchange's readers are told.
    dd::Planner bound(context_);
    try {
      DeclareGathered(stage);
      BindShape(stage.task_sql[0], bound);
    } catch (const NotPlaced&) {
      throw;
    } catch (const std::exception& e) {
      throw NotPlaced(std::string("a stage that feeds an exchange does not bind: ") + e.what());
    }
    for (const auto& name : bound.names) stage.names.push_back(name.GetIdentifierName());
    stage.types = bound.types;
    if (stage.types.empty() || stage.key_columns > static_cast<int>(stage.types.size())) {
      throw NotPlaced("a stage that feeds an exchange binds to other columns than it was written with");
    }
  }
}

void Placer::BindShape(const std::string& sql, dd::Planner& bound) {
  const auto bind = [&] {
    dd::Parser parser(context_);
    parser.ParseQuery(sql);
    bound.CreatePlan(std::move(parser.statements[0]));
  };
  if (options_.shape_bind) {
    options_.shape_bind(bind);
  } else {
    bind();
  }
}

void Placer::DeclareGathered(const Stage& reader) {
  if (!options_.declare_gathered) return;
  for (int id : reader.inputs) {
    Stage& gathered = out_.stages.at(static_cast<size_t>(id));
    if (!gathered.on_workers || gathered.output != Output::kGather || gathered.filter || gathered.task_sql.size() != 1) continue;
    if (gathered.types.empty()) {
      dd::Planner bound(context_);
      try {
        BindShape(gathered.task_sql[0], bound);
      } catch (const std::exception& e) {
        throw NotPlaced(std::string("a gathered stage does not bind: ") + e.what());
      }
      for (const auto& name : bound.names) gathered.names.push_back(name.GetIdentifierName());
      gathered.types = bound.types;
    }
    options_.declare_gathered(gathered);
  }
}

StagePlan Placer::Run(OptimizedPlan& plan) {
  std::string why;
  for (int attempt = 0; attempt < 24; ++attempt) {
    try {
      out_ = StagePlan{};
      hashed_input_ = false;
      return Once(plan);
    } catch (const StageFailed& failed) {
      // Plan again without that stage.
      banned_.insert(failed.key);
      why = failed.why;
    }
  }
  throw NotPlaced(why);
}

// A semi join keeps matching values together. Treating its filters as
// independent row samples can inflate the estimated number of groups.
const dd::LogicalOperator* Placer::UncertainSemiGroups() const {
  const dd::LogicalOperator* match = nullptr;
  const auto unmeasured = [&](auto& self, const dd::LogicalOperator& op) -> bool {
    if (options_.unmeasured_filters.count(&op)) return true;
    for (const auto& child : op.children) {
      if (self(self, *child)) return true;
    }
    return false;
  };
  for (const auto* group : estimates_.counted_groups) {
    auto before = estimates_.optimizer_rows.find(group);
    if (before == estimates_.optimizer_rows.end() || EstimatedRows(*group) < kMisjudged * before->second) continue;
    auto* input = group->children[0].get();
    while (input->type == dd::LogicalOperatorType::LOGICAL_PROJECTION) input = input->children[0].get();
    if (input->type != dd::LogicalOperatorType::LOGICAL_COMPARISON_JOIN) continue;
    const auto type = input->Cast<dd::LogicalComparisonJoin>().join_type;
    if (type != dd::JoinType::SEMI && type != dd::JoinType::RIGHT_SEMI) continue;
    if (!unmeasured(unmeasured, *input->children[type == dd::JoinType::SEMI ? 1 : 0])) continue;
    if (match) return nullptr;  // Ambiguous: keep the first plan.
    match = group;
  }
  return match;
}

void Placer::Recheck(const dd::LogicalOperator& op) {
  rechecked_.insert(&op);
  auto before = estimates_.optimizer_rows.find(&op);
  // A projection over a measured filter still has exactly the measured row count.
  if (before != estimates_.optimizer_rows.end() && !Counted(op) &&
      op.type != dd::LogicalOperatorType::LOGICAL_DISTINCT) {
    rows_[&op] = before->second;
    estimates_.counted_groups.erase(&op);
  }
  for (const auto& child : op.children) Recheck(*child);
}

StagePlan Placer::Once(OptimizedPlan& plan) {
  auto& root = *plan.root;
  auto across_of = [](const std::vector<Alt>& alts, bool across) {
    std::vector<Alt> out;
    for (const auto& alt : alts) {
      if (alt.fragment.across == across) out.push_back(alt);
    }
    return out;
  };
  // Insisting on the cluster, unless one node is clearly cheaper: that is weighed with the costs
  // as the plans execute (as_executed_), the cheapest of each kind against the other.
  bool one_node = false;
  if (options_.across && options_.one_node_margin > 0) {
    as_executed_ = true;
    const auto executed = Place(root);
    as_executed_ = false;
    const auto here = BestResult(across_of(executed, false), root);
    const auto there = BestResult(across_of(executed, true), root);
    if (here && there && there->Total() < kBanned && here->Total() * options_.one_node_margin < there->Total()) {
      char note[160];
      std::snprintf(note, sizeof(note), "one node: estimated at %.2f s, under the cluster plan's %.2f s divided by %.1f", here->Total(),
                    there->Total(), options_.one_node_margin);
      estimates_.notes.push_back(note);
      one_node = true;
    }
  }
  const auto alts = Place(root);
  std::optional<Alt> best;
  const std::optional<Alt> cheapest = BestResult(alts, root);
  const std::string written = written_;  // of every alternative, not the subset below
  if (one_node) {
    best = BestResult(across_of(alts, false), root);
  } else if (options_.across) {
    best = BestResult(across_of(alts, true), root);
    if (best && best->Total() >= kBanned) best.reset();
  }
  if (!best) best = cheapest;
  written_ = written;
  if (!best) throw NotPlaced("no placement gives the result on the asking node");
  if (best->Total() >= kBanned) {
    throw NotPlaced(held_back_.empty() ? "every placement needs a stage that cannot be written as SQL" : held_back_);
  }
  // When costing copies of a common subquery, the winner so far can be
  // a cheaper local evaluation of that subquery just once.
  const double local = std::min(best->Total(), options_.cost_to_beat);
  if (!options_.unmeasured_filters.empty() && !options_.across && rechecked_.empty() &&
      (!best->fragment.across || best->Total() >= options_.cost_to_beat) && local >= 0.5 && held_back_.empty()) {
    if (const auto* group = UncertainSemiGroups()) {
      // Keep the local choice unless rechecking the same pinned subtree
      // saves a third and partitions its scans without a predicted spill.
      auto options = options_;
      options.cost_to_beat = local / 1.5;
      Placer other(context_, options, estimates_);
      // The same logical operators still cannot use the stages that failed to bind.
      other.banned_ = banned_;
      other.Recheck(*group);
      try {
        auto alternative = other.Run(plan);
        if (alternative.held_back.empty() && alternative.memory.empty() && other.hashed_input_) {
          alternative.estimates.emplace_back(
              "used DuckDB estimates for a grouped semi join with unmeasured filters and retained the larger memory "
              "estimates");
          return alternative;
        }
      } catch (const NotPlaced&) {
        // The original local plan is still valid.
      }
    }
  }
  if (best->Total() >= options_.cost_to_beat) {
    out_.cost = best->Total();
    out_.unwritten = true;
    return std::move(out_);
  }
  out_.tasks = options_.tasks;
  out_.held_back = held_back_;
  out_.written = written_;
  out_.cost = best->Total();
  out_.estimates = estimates_.notes;
  if (best->spill > 0) {
    auto mib = [](double bytes) { return std::to_string(static_cast<int64_t>(bytes / (1 << 20))) + " MiB"; };
    const std::string nodes = "the node with the least memory has " + mib(options_.task_memory_bytes) + ", the asking node " +
                              mib(options_.single_memory_bytes);
    if (best->spill >= rates_.no_spill_seconds) {
      out_.memory = "a hash table or an aggregate's groups in this plan do not fit a node that has too little memory to write them to disk (under " +
                    mib(rates_.spill_floor_bytes) + "), and no plan avoids it: the statement may run out of memory (" + nodes + ")";
    } else {
      char seconds[32];
      std::snprintf(seconds, sizeof(seconds), "%.2f", best->spill);
      out_.memory = "this plan's hash tables and groups are over their nodes' memory, and are costed as written to disk and read back, " +
                    (best->spill < 0.01 ? "under 0.01" : "about " + std::string(seconds)) + " s (" + nodes + ")";
    }
  }
  auto result = std::make_shared<Pending>();
  result->root = &root;
  result->fragment = best->fragment;
  result->output = Output::kResult;
  Stage stage;
  for (const auto& boundary : result->fragment.boundaries) {
    if (boundary.stage) stage.inputs.push_back(Write(boundary.stage));
  }
  stage.id = static_cast<int>(out_.stages.size());
  stage.what = dd::LogicalOperatorToString(root.type);
  const auto replacements = Replace(root, result->fragment, 0);
  if (replacements.size() == 1 && &replacements[0].op.get() == &root) {
    // The whole statement ran below: the result is those rows, under the statement's names.
    std::string list;
    for (size_t i = 0; i < plan.names.size(); ++i) {
      list += (i ? ", " : "") + std::string("c") + std::to_string(i) + " AS \"" + dd::StringUtil::Replace(plan.names[i], "\"", "\"\"") + "\"";
    }
    stage.task_sql.push_back("SELECT " + list + " FROM (" + replacements[0].relation.query->ToString() + ") AS __hc_result");
    if (result->fragment.boundaries.size() == 1) {
      const auto& below = result->fragment.boundaries[0].stage;
      if (below && below->on_workers && below->output == Output::kGather && below->what == Pending::What::kRows) {
        out_.rows_stage = below->id;
      }
    }
  } else {
    stage.task_sql.push_back(ToSql(Export(context_, root, replacements, &plan.names)));
  }
  out_.stages.push_back(std::move(stage));
  return std::move(out_);
}

}  // namespace

std::string StagePlan::Explain() const {
  std::string out;
  for (const auto& stage : stages) {
    out += "stage " + std::to_string(stage.id) + ": " + stage.what + (stage.on_workers ? ", on every node" : ", on the asking node");
    if (!stage.inputs.empty()) {
      out += ", reads";
      for (int input : stage.inputs) out += " " + std::to_string(input);
    }
    if (!stage.filters.empty()) {
      out += ", tests filters";
      for (int filter : stage.filters) out += " " + std::to_string(filter);
    }
    out += std::string(" -> ") + Name(stage.output);
    if (stage.sink_filter_bytes > 0) out += " building a runtime filter";
    if (stage.output != Output::kResult) out += ", about " + std::to_string(static_cast<int64_t>(stage.rows)) + " rows";
    out += "\n";
  }
  for (const auto& note : estimates) out += "estimate: " + note + "\n";
  if (!written.empty()) out += "write: " + written + "\n";
  if (!memory.empty()) out += "memory: " + memory + "\n";
  return out;
}

StagePlan Place(dd::ClientContext& context, OptimizedPlan& plan, const PlacementOptions& options) {
  if (options.tasks < 1 || !options.input_sql) throw NotPlaced("no cluster to place on");
  PlanEstimates estimates;
  if (options.ndv && !options.off.count("ndv")) {
    NdvSource source = *options.ndv;
    if (!source.date_range) source.date_range = [&context](const ColumnOrigin& origin) { return DateRange(context, origin); };
    estimates = RefineEstimates(*plan.root, source);
  }
  return Placer(context, options, std::move(estimates)).Run(plan);
}

double BusiestShare(double values, int tasks) { return BusiestShareOf(values, tasks); }

double EvaluationSeconds(const duckdb::Expression& expression, const CostModel& rates) { return Evaluation(expression, rates); }

}  // namespace hardcharger::plan
