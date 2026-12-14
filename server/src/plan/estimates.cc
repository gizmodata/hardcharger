#include "plan/estimates.hpp"

#include "plan/export.hpp"
#include "plan/extract.hpp"

#include <duckdb/catalog/catalog_entry/table_catalog_entry.hpp>
#include <duckdb/planner/expression/bound_cast_expression.hpp>
#include <duckdb/common/string_util.hpp>
#include <duckdb/common/types/date.hpp>
#include <duckdb/planner/expression/bound_columnref_expression.hpp>
#include <duckdb/planner/expression/bound_constant_expression.hpp>
#include <duckdb/planner/expression_iterator.hpp>
#include <duckdb/storage/statistics/numeric_stats.hpp>
#include <duckdb/planner/expression/bound_function_expression.hpp>
#include <duckdb/planner/expression/bound_operator_expression.hpp>
#include <duckdb/planner/operator/logical_aggregate.hpp>
#include <duckdb/planner/operator/logical_comparison_join.hpp>
#include <duckdb/planner/operator/logical_filter.hpp>
#include <duckdb/planner/operator/logical_get.hpp>
#include <duckdb/planner/operator/logical_limit.hpp>
#include <duckdb/planner/operator/logical_projection.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <cstdio>
#include <functional>
#include <set>

namespace hardcharger::plan {

namespace dd = duckdb;

double DatePartValues(const std::string& part, bool truncated, int32_t first, int32_t last) {
  if (last < first) std::swap(first, last);
  const dd::date_t a(first), b(last);
  const double years = dd::Date::ExtractYear(b) - dd::Date::ExtractYear(a) + 1.0;
  const double months = (dd::Date::ExtractYear(b) - dd::Date::ExtractYear(a)) * 12.0 + dd::Date::ExtractMonth(b) - dd::Date::ExtractMonth(a) + 1;
  const double quarters = (dd::Date::ExtractYear(b) - dd::Date::ExtractYear(a)) * 4.0 + (dd::Date::ExtractMonth(b) - 1) / 3 -
                          (dd::Date::ExtractMonth(a) - 1) / 3 + 1;
  const double days = static_cast<double>(last) - first + 1;
  const double weeks = std::floor(days / 7) + 2;
  constexpr double kUnbounded = std::numeric_limits<double>::infinity();
  if (part == "year") return years;
  if (part == "quarter") return truncated ? quarters : std::min(4.0, quarters);
  if (part == "month") return truncated ? months : std::min(12.0, months);
  if (part == "week") return truncated ? weeks : std::min(53.0, weeks);
  if (part == "day") return truncated ? days : std::min(31.0, days);
  if (part == "dow") return std::min(7.0, days);
  if (part == "doy") return std::min(366.0, days);
  if (truncated) return kUnbounded;
  if (part == "hour") return 24;
  if (part == "minute" || part == "second") return 60;
  return kUnbounded;
}

namespace {
// How many values a date part takes whatever its column holds (12 months); infinite: unbounded.
double DatePartDomain(const std::string& part, bool truncated) {
  static const std::map<std::string, double> domains = {{"quarter", 4}, {"month", 12}, {"week", 53}, {"day", 31}, {"dow", 7},
                                                        {"doy", 366}, {"hour", 24},  {"minute", 60}, {"second", 60}};
  const auto found = domains.find(part);
  if (truncated || found == domains.end()) return std::numeric_limits<double>::infinity();
  return found->second;
}
}  // namespace

std::optional<std::pair<int32_t, int32_t>> DateRange(dd::ClientContext& context, const ColumnOrigin& origin) {
  if (!origin.get) return std::nullopt;
  auto& get = *origin.get;
  for (const auto& id : get.GetColumnIds()) {
    if (id.IsVirtualColumn()) continue;
    const auto primary = id.GetPrimaryIndex();
    if (primary >= get.names.size() || primary >= get.returned_types.size() || get.names[primary].GetIdentifierName() != origin.column) continue;
    const auto type = get.returned_types[primary].id();
    if (type != dd::LogicalTypeId::DATE && type != dd::LogicalTypeId::TIMESTAMP && type != dd::LogicalTypeId::TIMESTAMP_TZ &&
        type != dd::LogicalTypeId::TIMESTAMP_SEC && type != dd::LogicalTypeId::TIMESTAMP_MS && type != dd::LogicalTypeId::TIMESTAMP_NS) {
      return std::nullopt;
    }
    try {
      dd::unique_ptr<dd::BaseStatistics> stats;
      if (get.function.statistics_extended) {
        dd::TableFunctionGetStatisticsInput input(get.bind_data.get(), id);
        stats = get.function.statistics_extended(context, input);
      } else if (get.function.statistics) {
        stats = get.function.statistics(context, get.bind_data.get(), primary);
      }
      if (!stats || stats->GetStatsType() != dd::StatisticsType::NUMERIC_STATS || !dd::NumericStats::HasMinMax(*stats)) return std::nullopt;
      // A day either side: a time zone moves a timestamp's day.
      const auto first = dd::NumericStats::Min(*stats).DefaultCastAs(dd::LogicalType::DATE).GetValue<dd::date_t>();
      const auto last = dd::NumericStats::Max(*stats).DefaultCastAs(dd::LogicalType::DATE).GetValue<dd::date_t>();
      if (!first.IsFinite() || !last.IsFinite()) return std::nullopt;
      const int32_t slack = type == dd::LogicalTypeId::DATE ? 0 : 1;
      return std::make_pair(first.days - slack, last.days + slack);
    } catch (const std::exception&) {
      return std::nullopt;
    }
  }
  return std::nullopt;
}

double DistinctAfterFilter(const JoinSide& side) {
  if (side.after > 0) return std::min(side.after, std::max(1.0, side.rows));
  const double table = side.table_rows > 0 ? side.table_rows : side.rows;
  const double distinct = std::min(side.distinct, table);
  if (distinct <= 0 || side.rows <= 0) return 0;
  if (side.rows >= table) return distinct;
  const double kept = side.rows / table;
  const double per_value = table / distinct;
  // 1 - (1 - kept)^per_value, through log1p for small shares.
  const double survives = -std::expm1(per_value * std::log1p(-std::min(kept, 1.0 - 1e-12)));
  return std::max(std::min(1.0, side.rows), std::min(side.rows, distinct * survives));
}

namespace {

// The shared keys after both sides' filters: each key of the overlap survives on a side with
// that side's share of its keys, independently; never more than either side's keys. A side whose
// share of the other's keys was counted (JoinSide::matched) keeps that share of the other side's
// keys after the other's filter (taken as independent of it); where both were, the larger.
double SharedAfterFilter(const JoinSide& r, const JoinSide& s, double overlap, double dr, double ds) {
  auto share = [](const JoinSide& side, double after) {
    const double whole = std::min(side.distinct, side.table_rows > 0 ? side.table_rows : side.rows);
    return whole > 0 ? std::min(1.0, after / whole) : 0.0;
  };
  if (r.matched >= 0 || s.matched >= 0) {
    double shared = 0;
    if (s.matched >= 0) shared = std::max(shared, std::min(1.0, s.matched) * dr);
    if (r.matched >= 0) shared = std::max(shared, std::min(1.0, r.matched) * ds);
    return std::min({shared, dr, ds});
  }
  return std::min({std::max(overlap, 0.0) * share(r, dr) * share(s, ds), dr, ds});
}

}  // namespace

double JoinRows(const JoinSide& r, const JoinSide& s, double overlap) {
  const double dr = DistinctAfterFilter(r), ds = DistinctAfterFilter(s);
  if (dr <= 0 || ds <= 0) return 0;
  return r.rows * s.rows * SharedAfterFilter(r, s, overlap, dr, ds) / (dr * ds);
}

double MatchFraction(const JoinSide& r, const JoinSide& s, double overlap) {
  const double dr = DistinctAfterFilter(r), ds = DistinctAfterFilter(s);
  if (dr <= 0 || ds <= 0) return 0;
  return std::clamp(SharedAfterFilter(r, s, overlap, dr, ds) / dr, 0.0, 1.0);
}

double GroupRows(double rows, const std::vector<JoinSide>& columns) {
  double groups = 1;
  for (const auto& column : columns) {
    JoinSide side = column;
    side.rows = rows;
    groups *= std::max(1.0, DistinctAfterFilter(side));
  }
  return std::max(1.0, std::min(groups, rows));
}

namespace {

using Binding = std::pair<uint64_t, uint64_t>;

bool WholeNumber(const dd::LogicalType& type) {
  switch (type.id()) {
    case dd::LogicalTypeId::TINYINT:
    case dd::LogicalTypeId::SMALLINT:
    case dd::LogicalTypeId::INTEGER:
    case dd::LogicalTypeId::BIGINT:
    case dd::LogicalTypeId::UTINYINT:
    case dd::LogicalTypeId::USMALLINT:
    case dd::LogicalTypeId::UINTEGER:
      return true;
    default:
      return false;
  }
}

// The column an expression carries as it is, or through a cast between integer types (which
// keeps distinct values distinct).
const dd::BoundColumnRefExpression* PassedOn(const dd::Expression& expression) {
  if (expression.GetExpressionClass() == dd::ExpressionClass::BOUND_COLUMN_REF) return &expression.Cast<dd::BoundColumnRefExpression>();
  if (!dd::BoundCastExpression::IsCast(expression)) return nullptr;
  auto& cast = expression.Cast<dd::BoundFunctionExpression>();
  auto& child = dd::BoundCastExpression::Child(cast);
  if (dd::BoundCastExpression::IsTryCast(cast) || child.GetExpressionClass() != dd::ExpressionClass::BOUND_COLUMN_REF ||
      !dd::BoundCastExpression::SourceType(cast).IsIntegral() || !dd::BoundCastExpression::TargetType(cast).IsIntegral()) {
    return nullptr;
  }
  return &child.Cast<dd::BoundColumnRefExpression>();
}

// Whether `op`'s rows are unique on the columns `bindings` (output bindings of `op`): they include
// every group column of the GROUP BY that made them, seen through projections and filters.
bool UniqueOn(const dd::LogicalOperator& op, std::set<Binding> bindings) {
  if (bindings.empty()) return false;
  switch (op.type) {
    case dd::LogicalOperatorType::LOGICAL_PROJECTION: {
      const auto& projection = op.Cast<dd::LogicalProjection>();
      std::set<Binding> below;
      for (const auto& [table, column] : bindings) {
        if (table != projection.table_index.index || column >= projection.expressions.size()) return false;
        const auto* passed = PassedOn(*projection.expressions[column]);
        if (!passed) return false;
        below.insert({passed->Binding().table_index.index, passed->Binding().column_index.GetIndex()});
      }
      return UniqueOn(*op.children[0], std::move(below));
    }
    case dd::LogicalOperatorType::LOGICAL_FILTER:
      return UniqueOn(*op.children[0], std::move(bindings));
    case dd::LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
      const auto& aggregate = op.Cast<dd::LogicalAggregate>();
      if (aggregate.groups.empty() || aggregate.grouping_sets.size() > 1 || !aggregate.grouping_functions.empty()) return false;
      std::set<uint64_t> covered;
      for (const auto& [table, column] : bindings) {
        if (table == aggregate.group_index.index) covered.insert(column);
      }
      return covered.size() == aggregate.groups.size();
    }
    default:
      return false;
  }
}

// A group key computed from scan columns by a deterministic expression (year(o_orderdate),
// substring(c_phone, 1, 2)): it takes no more values than its columns' combinations, and a date
// part no more than its domain (12 months) or its column's range holds (the years from the
// column's minimum to its maximum).
struct Derived {
  std::vector<ColumnOrigin> inputs;
  std::string part;                          // a date part ("year", "month", ...) of `dated`, or empty
  bool truncated = false;                    // date_trunc(part, ...): the part and every coarser one
  std::optional<ColumnOrigin> dated;         // the column the part is taken of, when a scan's column
  std::string text;                          // the expression, for notes
};

// The date part a function computes of its last argument: "" if none.
std::string DatePart(const dd::BoundFunctionExpression& call, bool& truncated) {
  std::string name = dd::StringUtil::Lower(call.Function().GetName().GetIdentifierName());
  truncated = false;
  static const std::map<std::string, std::string> single = {
      {"year", "year"},   {"quarter", "quarter"},     {"month", "month"},       {"day", "day"},      {"dayofmonth", "day"},
      {"week", "week"},   {"weekofyear", "week"},     {"dayofweek", "dow"},     {"isodow", "dow"},    {"dayofyear", "doy"},
      {"hour", "hour"},   {"minute", "minute"},       {"second", "second"}};
  const auto& children = call.GetChildren();
  if (children.size() == 1) {
    const auto found = single.find(name);
    return found == single.end() ? "" : found->second;
  }
  if (children.size() != 2 || children[0]->GetExpressionClass() != dd::ExpressionClass::BOUND_CONSTANT) return "";
  const auto& specifier = children[0]->Cast<dd::BoundConstantExpression>().GetValue();
  if (specifier.IsNull() || specifier.type().id() != dd::LogicalTypeId::VARCHAR) return "";
  std::string part = dd::StringUtil::Lower(specifier.GetValue<std::string>());
  static const std::map<std::string, std::string> parts = {
      {"year", "year"},       {"years", "year"},     {"y", "year"},         {"yr", "year"},       {"quarter", "quarter"},
      {"quarters", "quarter"}, {"month", "month"},   {"months", "month"},   {"mon", "month"},     {"day", "day"},
      {"days", "day"},        {"d", "day"},          {"dayofmonth", "day"}, {"week", "week"},     {"weeks", "week"},
      {"w", "week"},          {"weekofyear", "week"}, {"dow", "dow"},       {"dayofweek", "dow"}, {"isodow", "dow"},
      {"doy", "doy"},         {"dayofyear", "doy"},  {"hour", "hour"},      {"hours", "hour"},    {"h", "hour"},
      {"minute", "minute"},   {"minutes", "minute"}, {"m", "minute"},       {"second", "second"}, {"seconds", "second"},
      {"s", "second"}};
  const auto found = parts.find(part);
  if (found == parts.end()) return "";
  if (name == "date_trunc" || name == "datetrunc") {
    truncated = true;
    return found->second;
  }
  return name == "date_part" || name == "datepart" ? found->second : "";
}

struct Origins {
  std::map<Binding, ColumnOrigin> origin;
  std::map<Binding, Derived> derived;

  const ColumnOrigin* Of(const dd::Expression& expression) const {
    const auto* column = PassedOn(expression);
    if (!column) return nullptr;
    auto found = origin.find({column->Binding().table_index.index, column->Binding().column_index.GetIndex()});
    return found == origin.end() ? nullptr : &found->second;
  }

  // The scan columns a deterministic expression is computed from, when every column it reads is
  // one (or such an expression itself); nothing for a plain column or a constant.
  std::optional<Derived> DerivedOf(const dd::Expression& expression) const {
    if (Of(expression)) return std::nullopt;
    if (expression.GetExpressionClass() == dd::ExpressionClass::BOUND_COLUMN_REF) {
      const auto& binding = expression.Cast<dd::BoundColumnRefExpression>().Binding();
      const auto found = derived.find({binding.table_index.index, binding.column_index.GetIndex()});
      if (found == derived.end()) return std::nullopt;
      return found->second;
    }
    if (expression.IsVolatile() || !expression.IsConsistent()) return std::nullopt;
    Derived out;
    bool known = true;
    std::function<void(const dd::Expression&)> walk = [&](const dd::Expression& node) {
      if (!known) return;
      if (node.GetExpressionClass() == dd::ExpressionClass::BOUND_COLUMN_REF) {
        if (const auto* origin = Of(node)) {
          out.inputs.push_back(*origin);
          return;
        }
        const auto& binding = node.Cast<dd::BoundColumnRefExpression>().Binding();
        const auto found = derived.find({binding.table_index.index, binding.column_index.GetIndex()});
        if (found == derived.end()) {
          known = false;
          return;
        }
        out.inputs.insert(out.inputs.end(), found->second.inputs.begin(), found->second.inputs.end());
        return;
      }
      const auto kind = node.GetExpressionClass();
      if (kind != dd::ExpressionClass::BOUND_FUNCTION && kind != dd::ExpressionClass::BOUND_OPERATOR &&
          kind != dd::ExpressionClass::BOUND_CONSTANT && kind != dd::ExpressionClass::BOUND_CASE &&
          kind != dd::ExpressionClass::BOUND_CONJUNCTION) {
        known = false;
        return;
      }
      dd::ExpressionIterator::EnumerateChildren(node, [&](const dd::Expression& child) { walk(child); });
    };
    walk(expression);
    if (!known || out.inputs.empty()) return std::nullopt;
    // A date part, also inside functions of it alone (a cast, the optimizer's compression of a
    // small integer: no more values than the part).
    const dd::Expression* core = &expression;
    while (core->GetExpressionClass() == dd::ExpressionClass::BOUND_FUNCTION) {
      const auto& call = core->Cast<dd::BoundFunctionExpression>();
      out.part = DatePart(call, out.truncated);
      if (!out.part.empty()) {
        if (const auto* dated = Of(*call.GetChildren().back())) out.dated = *dated;
        out.text = core->ToString();
        break;
      }
      const dd::Expression* only = nullptr;
      int varying = 0;
      for (const auto& child : call.GetChildren()) {
        if (child->IsFoldable()) continue;
        only = child.get();
        ++varying;
      }
      if (varying != 1) break;
      core = only;
    }
    if (out.part.empty() && core != &expression && core->GetExpressionClass() == dd::ExpressionClass::BOUND_COLUMN_REF) {
      const auto& binding = core->Cast<dd::BoundColumnRefExpression>().Binding();
      const auto found = derived.find({binding.table_index.index, binding.column_index.GetIndex()});
      if (found != derived.end()) {
        out.part = found->second.part;
        out.truncated = found->second.truncated;
        out.dated = found->second.dated;
      }
    }
    if (out.text.empty()) out.text = expression.ToString();
    return out;
  }

  // Records the bindings `op` makes (its children's first).
  void Add(dd::LogicalOperator& op) {
    if (op.type == dd::LogicalOperatorType::LOGICAL_GET) {
      auto& get = op.Cast<dd::LogicalGet>();
      const auto& ids = get.GetColumnIds();
      for (size_t i = 0; i < ids.size(); ++i) {
        if (ids[i].IsVirtualColumn()) continue;
        const auto primary = ids[i].GetPrimaryIndex();
        if (primary >= get.names.size() || primary >= get.returned_types.size()) continue;
        const auto& type = get.returned_types[primary];
        origin[{get.table_index.index, i}] = ColumnOrigin{&get, get.names[primary].GetIdentifierName(), WholeNumber(type), type.ToString()};
      }
    } else if (op.type == dd::LogicalOperatorType::LOGICAL_PROJECTION) {
      auto& projection = op.Cast<dd::LogicalProjection>();
      for (size_t i = 0; i < projection.expressions.size(); ++i) {
        if (const auto* from = Of(*projection.expressions[i])) {
          origin[{projection.table_index.index, i}] = *from;
        } else if (auto from_columns = DerivedOf(*projection.expressions[i])) {
          derived[{projection.table_index.index, i}] = std::move(*from_columns);
        }
      }
    } else if (op.type == dd::LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
      auto& aggregate = op.Cast<dd::LogicalAggregate>();
      for (size_t i = 0; i < aggregate.groups.size(); ++i) {
        if (const auto* from = Of(*aggregate.groups[i])) {
          origin[{aggregate.group_index.index, i}] = *from;
        } else if (auto from_columns = DerivedOf(*aggregate.groups[i])) {
          derived[{aggregate.group_index.index, i}] = std::move(*from_columns);
        }
      }
    }
  }
};

bool Comparable(const ColumnOrigin& a, const ColumnOrigin& b) {
  return (a.whole_number && b.whole_number) || (!a.whole_number && !b.whole_number && a.type == b.type);
}

std::string Name(const ColumnOrigin& origin) {
  std::string table = origin.get->GetTable() ? origin.get->GetTable()->name.GetIdentifierName()
                                             : origin.get->function.GetName().GetIdentifierName() + "()";
  return table + "." + origin.column;
}

std::string Count(double value) { return std::to_string(static_cast<int64_t>(std::llround(value))); }

std::string Percent(double share) {
  char text[32];
  std::snprintf(text, sizeof(text), "%.3g%%", 100.0 * share);
  return text;
}

double Estimated(const dd::LogicalOperator& op) {
  return op.has_estimated_cardinality ? std::max<double>(1, static_cast<double>(op.estimated_cardinality)) : 1000;
}

void SetEstimate(dd::LogicalOperator& op, double rows) {
  op.estimated_cardinality = static_cast<dd::idx_t>(std::max(1.0, std::min(rows, 1e18)));
  op.has_estimated_cardinality = true;
}

bool Equality(const dd::JoinCondition& condition) {
  return condition.IsComparison() && condition.GetComparisonType() == dd::ExpressionType::COMPARE_EQUAL;
}

// The filtered scan a join side reads, through projections: a FILTER over one scan (and filters
// only), or a scan with filters of its own. Nothing otherwise.
std::pair<dd::LogicalOperator*, dd::LogicalGet*> ScanOf(dd::LogicalOperator& side) {
  dd::LogicalOperator* op = &side;
  while (op->type == dd::LogicalOperatorType::LOGICAL_PROJECTION && op->children.size() == 1) op = op->children[0].get();
  dd::LogicalOperator* top = op;
  bool filtered = false;
  // A long IN list is a MARK join of the scan with its constants, under a FILTER on the mark:
  // one of the scan's filters (TPC-H Q16's p_size IN 8 sizes).
  auto constants = [](const dd::LogicalOperator& side) {
    return side.type == dd::LogicalOperatorType::LOGICAL_CHUNK_GET || side.type == dd::LogicalOperatorType::LOGICAL_EXPRESSION_GET;
  };
  for (;;) {
    if (op->type == dd::LogicalOperatorType::LOGICAL_FILTER && op->children.size() == 1) {
      filtered = true;
      op = op->children[0].get();
    } else if (filtered && op->type == dd::LogicalOperatorType::LOGICAL_COMPARISON_JOIN && op->children.size() == 2 &&
               op->Cast<dd::LogicalComparisonJoin>().join_type == dd::JoinType::MARK && constants(*op->children[1])) {
      op = op->children[0].get();
    } else {
      break;
    }
  }
  if (op->type != dd::LogicalOperatorType::LOGICAL_GET || !op->children.empty()) return {nullptr, nullptr};
  auto& get = op->Cast<dd::LogicalGet>();
  if (!get.GetTable()) return {nullptr, nullptr};
  if (!filtered && !get.table_filters.HasFilters()) return {nullptr, nullptr};
  return {top, &get};
}

class Refiner {
 public:
  explicit Refiner(const NdvSource& source) : source_(source) {}
  PlanEstimates out;

  void SaveDistinctCounts() {
    for (const auto& [binding, origin] : origins_.origin) {
      auto known = counts_.find({origin.get, origin.column});
      if (known != counts_.end()) out.distinct.emplace(binding, known->second);
    }
  }

  // The side a join gives at most one row for each row of (-1: neither, or not such a join).
  static int KeptSide(const dd::LogicalOperator& op) {
    if (op.type != dd::LogicalOperatorType::LOGICAL_COMPARISON_JOIN && op.type != dd::LogicalOperatorType::LOGICAL_DELIM_JOIN &&
        op.type != dd::LogicalOperatorType::LOGICAL_ANY_JOIN) {
      return -1;
    }
    switch (op.Cast<dd::LogicalJoin>().join_type) {
      case dd::JoinType::MARK:
      case dd::JoinType::SINGLE:
      case dd::JoinType::SEMI:
      case dd::JoinType::ANTI:
        return 0;
      case dd::JoinType::RIGHT_SEMI:
      case dd::JoinType::RIGHT_ANTI:
        return 1;
      default:
        return -1;
    }
  }

  // The new estimate's share of the old, for what sits above.
  double Refine(dd::LogicalOperator& op) {
    std::vector<double> ratios;
    for (auto& child : op.children) ratios.push_back(Refine(*child));
    origins_.Add(op);
    const double old = Estimated(op);
    std::optional<double> fresh;
    if ((op.type == dd::LogicalOperatorType::LOGICAL_FILTER || op.type == dd::LogicalOperatorType::LOGICAL_GET) && source_.filtered) {
      if (auto read = source_.filtered(op, nullptr)) {
        fresh = read->rows;
        out.counted_rows.insert(&op);
        out.notes.push_back("filtered " + ScanOf(op).second->GetTable()->name.GetIdentifierName() + ": " + Count(read->rows) + " rows (" + read->method +
                            "; the optimizer said " + Count(old) + ")");
      }
    }
    if (op.type == dd::LogicalOperatorType::LOGICAL_COMPARISON_JOIN) fresh = Join(op.Cast<dd::LogicalComparisonJoin>());
    if (!fresh && op.type == dd::LogicalOperatorType::LOGICAL_FILTER) fresh = Marked(op.Cast<dd::LogicalFilter>());
    if (op.type == dd::LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) fresh = Aggregate(op.Cast<dd::LogicalAggregate>());
    if (!fresh) {
      double ratio = 1;
      for (double r : ratios) ratio *= r;
      // A join that gives at most a row for each row of one side (MARK, SINGLE, SEMI, ANTI and
      // their RIGHT_ twins) follows that side's change only: fewer rows on the other side never
      // shrink a MARK join, and leave an ANTI join more rows, not fewer. TPC-H Q16's
      // NOT IN (a MARK join over 56 suppliers, 20,000 to the optimizer) scaled 324,000 partsupp
      // rows to 907; there are 1,186,602.
      if (const auto kept = KeptSide(op); kept >= 0 && static_cast<size_t>(kept) < ratios.size()) ratio = ratios[kept];
      if (ratio == 1 || op.children.empty()) return 1;
      if (op.type == dd::LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
        // DuckDB's guess where it counts no group column: half its input or more. Said before the
        // input's new estimate hides it.
        const double input_before = Estimated(*op.children[0]) / ratios[0];
        if (ratios[0] > 0 && !op.Cast<dd::LogicalAggregate>().groups.empty() && old * 2 >= input_before) out.placeholder_groups.insert(&op);
        // Groups do not grow with their input; they cannot outnumber it.
        fresh = std::min(old, Estimated(*op.children[0]));
      } else if (op.type == dd::LogicalOperatorType::LOGICAL_LIMIT || op.type == dd::LogicalOperatorType::LOGICAL_TOP_N) {
        fresh = std::min(old, Estimated(*op.children[0]));
      } else {
        fresh = old * ratio;
      }
    }
    SetEstimate(op, *fresh);
    if (Estimated(op) != old) out.optimizer_rows[&op] = old;
    return Estimated(op) / old;
  }

 private:
  struct Side {
    JoinSide side;
    ColumnStats stats;
  };

  std::map<std::pair<dd::LogicalGet*, std::string>, double> counts_;
  std::optional<ColumnStats> Stats(const ColumnOrigin& origin) {
    if (!source_.ndv) return std::nullopt;
    auto stats = source_.ndv(origin);
    if (!stats || stats->distinct <= 0 || stats->table_rows <= 0) return std::nullopt;
    if (std::isfinite(stats->distinct)) counts_[{origin.get, origin.column}] = stats->distinct;
    return stats;
  }

  std::optional<double> Join(dd::LogicalComparisonJoin& join) {
    if (join.type != dd::LogicalOperatorType::LOGICAL_COMPARISON_JOIN) return std::nullopt;
    const auto type = join.join_type;
    if (type != dd::JoinType::INNER && type != dd::JoinType::SEMI && type != dd::JoinType::ANTI && type != dd::JoinType::LEFT &&
        type != dd::JoinType::RIGHT && type != dd::JoinType::RIGHT_SEMI && type != dd::JoinType::RIGHT_ANTI && type != dd::JoinType::MARK) {
      return std::nullopt;
    }
    // Equalities only: what other conditions keep is DuckDB's to say, and it does not split it out.
    for (const auto& condition : join.conditions) {
      if (!Equality(condition)) return std::nullopt;
    }
    if (join.conditions.empty()) return std::nullopt;
    const double left_rows = Estimated(*join.children[0]), right_rows = Estimated(*join.children[1]);
    // Of the equalities the sources know, the most selective (the keys of one table are usually
    // one entity's: counting each would count the same restriction twice).
    std::optional<double> inner;
    double keep_left = 1, keep_right = 1;
    std::pair<double, double> keys;
    std::string note;
    for (const auto& condition : join.conditions) {
      const auto* l = origins_.Of(condition.GetLHS());
      const auto* r = origins_.Of(condition.GetRHS());
      if (!l || !r || !Comparable(*l, *r)) continue;
      const auto ls = Stats(*l), rs = Stats(*r);
      if (!ls || !rs) continue;
      std::optional<double> overlap;
      if (source_.overlap) overlap = source_.overlap(*l, *r);
      const bool contained = !overlap;
      const double shared = overlap ? *overlap : std::min(ls->distinct, rs->distinct);
      JoinSide a{left_rows, ls->table_rows, ls->distinct}, b{right_rows, rs->table_rows, rs->distinct};
      std::string read;
      auto counted = [&](JoinSide& side, dd::LogicalOperator& child, const ColumnOrigin& key, const ColumnOrigin& other) {
        if (!source_.filtered) return;
        auto scan = ScanOf(child).first;
        if (!scan) return;
        if (auto stats = source_.filtered(*scan, &key); stats && stats->distinct > 0) {
          side.after = stats->distinct;
          read += ", " + Count(stats->distinct) + " of " + Name(key) + " after its filters (" + stats->method + ")";
          if (!source_.matched) return;
          if (auto share = source_.matched(*scan, key, other)) {
            side.matched = std::clamp(*share, 0.0, 1.0);
            read += ", holding " + Percent(side.matched) + " of " + Name(other) + "'s keys";
          }
        }
      };
      counted(a, *join.children[0], *l, *r);
      counted(b, *join.children[1], *r, *l);
      const double rows = JoinRows(a, b, shared);
      if (!inner || rows < *inner) {
        inner = rows;
        keep_left = MatchFraction(a, b, shared);
        keep_right = MatchFraction(b, a, shared);
        keys = {DistinctAfterFilter(a), DistinctAfterFilter(b)};
        note = Name(*l) + " = " + Name(*r) + ": distinct " + Count(ls->distinct) + " (" + ls->method + ") and " + Count(rs->distinct) + " (" +
               rs->method + "), shared " + Count(shared) + (contained ? " (assumed: no overlap measure)" : "") + read;
      }
    }
    if (!inner) return std::nullopt;
    // A side grouped by the join's keys (all of its GROUP BY's columns among them) has at most one
    // row for each row of the other side. Each key alone may be far less selective than the keys
    // together: TPC-DS Q78 joins three channels' sales grouped by (year, item, customer) on all
    // three, and by the customer alone came to 5.8 billion rows for at most 164 million.
    std::set<Binding> left_keys, right_keys;
    for (const auto& condition : join.conditions) {
      if (const auto* l = PassedOn(condition.GetLHS())) left_keys.insert({l->Binding().table_index.index, l->Binding().column_index.GetIndex()});
      if (const auto* r = PassedOn(condition.GetRHS())) right_keys.insert({r->Binding().table_index.index, r->Binding().column_index.GetIndex()});
    }
    if (UniqueOn(*join.children[0], left_keys) && *inner > right_rows) {
      inner = right_rows;
      note += ", at most one row of the left side (grouped by the keys) for each of the right side's";
    }
    if (UniqueOn(*join.children[1], right_keys) && *inner > left_rows) {
      inner = left_rows;
      note += ", at most one row of the right side (grouped by the keys) for each of the left side's";
    }
    double rows = *inner;
    switch (type) {
      case dd::JoinType::SEMI: rows = left_rows * keep_left; break;
      case dd::JoinType::MARK: rows = left_rows; break;  // every row, marked (FILTER on the mark: Marked())
      case dd::JoinType::ANTI: rows = left_rows * (1 - keep_left); break;
      case dd::JoinType::RIGHT_SEMI: rows = right_rows * keep_right; break;
      case dd::JoinType::RIGHT_ANTI: rows = right_rows * (1 - keep_right); break;
      case dd::JoinType::LEFT: rows = std::max(rows, left_rows); break;
      case dd::JoinType::RIGHT: rows = std::max(rows, right_rows); break;
      default: break;
    }
    out.kept[&join] = {keep_left, keep_right};
    if (join.conditions.size() == 1) out.keys[&join] = keys;
    out.notes.push_back("join " + note + ": about " + Count(rows) + " rows (the optimizer said " + Count(Estimated(join)) + ")");
    return rows;
  }

  // A FILTER on a MARK join's mark (IN or NOT IN a subquery's rows): the rows that found a match,
  // or the others, as the join's keys say. DuckDB guesses a fifth either way: TPC-H Q16's
  // NOT IN over 56 suppliers kept 240,465 of 1,202,326 partsupp rows to it; 1,186,602 pass.
  std::optional<double> Marked(dd::LogicalFilter& filter) {
    if (filter.children.size() != 1 || filter.expressions.size() != 1) return std::nullopt;
    auto& child = *filter.children[0];
    if (child.type != dd::LogicalOperatorType::LOGICAL_COMPARISON_JOIN) return std::nullopt;
    auto& join = child.Cast<dd::LogicalComparisonJoin>();
    const auto kept = out.kept.find(&join);
    if (join.join_type != dd::JoinType::MARK || kept == out.kept.end()) return std::nullopt;
    const dd::Expression* tested = filter.expressions[0].get();
    bool negated = false;
    if (tested->GetExpressionType() == dd::ExpressionType::OPERATOR_NOT) {
      auto& call = tested->Cast<dd::BoundOperatorExpression>();
      if (call.GetChildren().size() != 1) return std::nullopt;
      tested = call.GetChildren()[0].get();
      negated = true;
    }
    if (tested->GetExpressionClass() != dd::ExpressionClass::BOUND_COLUMN_REF ||
        tested->Cast<dd::BoundColumnRefExpression>().Binding().table_index != join.mark_index) {
      return std::nullopt;
    }
    const double matched = kept->second.first;
    const double rows = Estimated(join) * (negated ? 1 - matched : matched);
    out.notes.push_back(std::string(negated ? "rows without a match" : "rows with a match") + " of the join above: about " + Count(rows) +
                        " rows (the optimizer said " + Count(Estimated(filter)) + ")");
    return rows;
  }

  // At most how many values a computed group key takes: its columns' combinations (where each
  // column's distinct count is known), and a date part's domain or the range its column's
  // statistics give, whichever is fewer. Nothing: no bound.
  std::optional<ColumnStats> Bound(const Derived& derived) {
    ColumnStats out;
    out.distinct = std::numeric_limits<double>::infinity();
    double product = 1;
    bool counted = true;
    std::set<std::pair<const void*, std::string>> seen;
    for (const auto& input : derived.inputs) {
      if (!seen.insert({input.get, input.column}).second) continue;
      const auto stats = Stats(input);
      if (!stats) {
        counted = false;
        continue;
      }
      product *= stats->distinct;
      out.table_rows = std::max(out.table_rows, stats->table_rows);
    }
    if (counted) {
      out.distinct = product;
      out.method = "its columns' distinct values";
    }
    if (!derived.part.empty()) {
      // A part's own domain (12 months), the widest range there is.
      double values = DatePartDomain(derived.part, derived.truncated);
      std::string method = "the " + derived.part + "s there are";
      if (derived.dated && source_.date_range) {
        if (const auto range = source_.date_range(*derived.dated)) {
          values = DatePartValues(derived.part, derived.truncated, range->first, range->second);
          method = "its column's range";
        }
      }
      if (values < out.distinct) {
        out.distinct = values;
        out.method = method;
      }
    }
    if (!std::isfinite(out.distinct)) return std::nullopt;
    out.distinct = std::max(1.0, out.distinct);
    return out;
  }

  std::optional<double> Aggregate(dd::LogicalAggregate& aggregate) {
    if (aggregate.groups.empty() || aggregate.grouping_sets.size() > 1 || aggregate.children.size() != 1) return std::nullopt;
    const double in = Estimated(*aggregate.children[0]);
    // The group columns by the scan they come from. The product of each column's distinct values
    // counts every combination, though correlated columns hold few of them (TPC-H Q16's brand,
    // type and size of the parts it keeps: 187,500 combinations, 27,840 groups at SF10). Where a
    // scan's group columns were read together with its filtered side at plan time, their
    // combinations there bound that scan's share of the groups.
    struct Part {
      std::set<std::string> names;
      std::vector<JoinSide> columns;
      bool complete = true;
    };
    std::map<const dd::LogicalGet*, Part> parts;
    std::string named;
    // Where some group columns' distinct counts are known and others not, the groups are at least
    // as many as any known column gives alone.
    double floor = 0;
    bool complete = true;
    // Group keys computed from scan columns: no more values than Bound gives, each.
    std::vector<JoinSide> computed;
    for (const auto& group : aggregate.groups) {
      const auto* origin = origins_.Of(*group);
      if (!origin) {
        const auto derived = origins_.DerivedOf(*group);
        const auto bound = derived ? Bound(*derived) : std::nullopt;
        if (!bound) {
          complete = false;
          continue;
        }
        computed.push_back(JoinSide{in, bound->table_rows > 0 ? bound->table_rows : in, bound->distinct});
        floor = std::max(floor, GroupRows(in, {computed.back()}));
        named += (named.empty() ? "" : ", ") + derived->text + " (at most " + Count(bound->distinct) + ", " + bound->method + ")";
        continue;
      }
      auto& part = parts[origin->get];
      const bool repeated = !part.names.insert(origin->column).second;
      const auto stats = Stats(*origin);
      if (!stats) {
        part.complete = false;
        continue;
      }
      if (repeated) continue;
      part.columns.push_back(JoinSide{in, stats->table_rows, stats->distinct});
      floor = std::max(floor, GroupRows(in, {part.columns.back()}));
      named += (named.empty() ? "" : ", ") + Name(*origin) + " (" + Count(stats->distinct) + ", " + stats->method + ")";
    }
    double groups = 1;
    for (const auto& [get, part] : parts) {
      std::optional<double> share;
      if (part.complete) share = GroupRows(in, part.columns);
      const std::vector<std::string> sorted(part.names.begin(), part.names.end());
      const auto together = source_.combined ? source_.combined(*get, sorted) : std::nullopt;
      if (together && *together > 0 && (!share || *together < *share)) {
        share = std::max(1.0, *together);
        std::string list;
        for (const auto& name : sorted) list += (list.empty() ? "" : ", ") + name;
        named += std::string(named.empty() ? "" : ", ") + "(" + list + ": " + Count(*together) + " combinations read at plan time)";
      }
      if (!share) {
        complete = false;
        continue;
      }
      groups *= *share;
    }
    if (!computed.empty()) groups *= GroupRows(in, computed);
    if (!complete) {
      if (floor > 0) {
        out.group_floor[&aggregate] = floor;
        out.notes.push_back("group by " + named + " and columns with no distinct count: at least " + Count(floor) + " groups of " + Count(in) +
                            " rows (the optimizer said " + Count(Estimated(aggregate)) + ")");
      }
      return std::nullopt;
    }
    groups = std::max(1.0, std::min(groups, in));
    out.counted_groups.insert(&aggregate);
    out.notes.push_back("group by " + named + ": about " + Count(groups) + " groups of " + Count(in) + " rows (the optimizer said " +
                        Count(Estimated(aggregate)) + ")");
    return groups;
  }

  const NdvSource& source_;
  Origins origins_;
};

void Collect(dd::LogicalOperator& op, Origins& origins, std::vector<ColumnOrigin>& out, std::set<std::pair<const void*, std::string>>& seen) {
  for (auto& child : op.children) Collect(*child, origins, out, seen);
  origins.Add(op);
  auto add = [&](const dd::Expression& expression) {
    if (const auto* origin = origins.Of(expression)) {
      if (seen.insert({origin->get, origin->column}).second) out.push_back(*origin);
    }
  };
  if (op.type == dd::LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
    for (const auto& condition : op.Cast<dd::LogicalComparisonJoin>().conditions) {
      if (!Equality(condition)) continue;
      add(condition.GetLHS());
      add(condition.GetRHS());
    }
  } else if (op.type == dd::LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
    for (const auto& group : op.Cast<dd::LogicalAggregate>().groups) {
      add(*group);
      // A date part with no domain of its own (a year, a truncated date) is bounded by its
      // column's range in the scan's statistics, which a scan does not always have (DuckLake
      // keeps none for a catalog attached at a snapshot): its column's distinct count then bounds it.
      if (origins.Of(*group)) continue;
      const auto derived = origins.DerivedOf(*group);
      if (!derived || derived->part.empty() || !derived->dated || std::isfinite(DatePartDomain(derived->part, derived->truncated))) continue;
      if (seen.insert({derived->dated->get, derived->dated->column}).second) out.push_back(*derived->dated);
    }
  }
}

}  // namespace

std::vector<ColumnOrigin> EstimateColumns(dd::LogicalOperator& root) {
  Origins origins;
  std::vector<ColumnOrigin> out;
  std::set<std::pair<const void*, std::string>> seen;
  Collect(root, origins, out, seen);
  return out;
}

std::vector<FilteredSide> FilteredSides(dd::LogicalOperator& root) {
  std::vector<FilteredSide> out;
  std::set<std::pair<const void*, std::string>> seen;
  Origins origins;
  std::function<void(dd::LogicalOperator&)> walk = [&](dd::LogicalOperator& op) {
    for (auto& child : op.children) walk(*child);
    origins.Add(op);
    if (op.type != dd::LogicalOperatorType::LOGICAL_COMPARISON_JOIN || op.children.size() != 2) return;
    for (const auto& condition : op.Cast<dd::LogicalComparisonJoin>().conditions) {
      if (!Equality(condition)) continue;
      for (int side = 0; side < 2; ++side) {
        const auto* key = origins.Of(side == 0 ? condition.GetLHS() : condition.GetRHS());
        if (!key) continue;
        const auto [scan, get] = ScanOf(*op.children[side]);
        if (!scan || get != key->get || !seen.insert({scan, key->column}).second) continue;
        const auto bindings = scan->GetColumnBindings();
        const auto& ids = get->GetColumnIds();
        for (size_t i = 0; i < bindings.size(); ++i) {
          if (bindings[i].table_index != get->table_index) continue;
          const auto at = bindings[i].column_index.GetIndex();
          if (at >= ids.size() || ids[at].IsVirtualColumn() || ids[at].GetPrimaryIndex() >= get->names.size()) continue;
          if (get->names[ids[at].GetPrimaryIndex()].GetIdentifierName() != key->column) continue;
          out.push_back(FilteredSide{scan, get, *key, i, {}, {}});
          break;
        }
      }
    }
  };
  // The column sets aggregates group by, per scan they come from (a group column from no scan's
  // column adds nothing: the others still bound their own part of the groups).
  std::map<const dd::LogicalGet*, std::set<std::vector<std::string>>> grouped;
  Origins group_origins;
  std::function<void(dd::LogicalOperator&)> groups = [&](dd::LogicalOperator& op) {
    for (auto& child : op.children) groups(*child);
    group_origins.Add(op);
    if (op.type != dd::LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) return;
    std::map<const dd::LogicalGet*, std::set<std::string>> sets;
    for (const auto& group : op.Cast<dd::LogicalAggregate>().groups) {
      if (const auto* origin = group_origins.Of(*group)) sets[origin->get].insert(origin->column);
    }
    for (const auto& [get, names] : sets) grouped[get].insert(std::vector<std::string>(names.begin(), names.end()));
  };
  walk(root);
  groups(root);
  for (auto& side : out) {
    auto wanted = grouped.find(side.get);
    if (wanted == grouped.end()) continue;
    const auto bindings = side.scan->GetColumnBindings();
    const auto& ids = side.get->GetColumnIds();
    auto place = [&](const std::string& name) -> std::optional<size_t> {
      for (size_t i = 0; i < bindings.size(); ++i) {
        if (bindings[i].table_index != side.get->table_index) continue;
        const auto at = bindings[i].column_index.GetIndex();
        if (at >= ids.size() || ids[at].IsVirtualColumn() || ids[at].GetPrimaryIndex() >= side.get->names.size()) continue;
        if (side.get->names[ids[at].GetPrimaryIndex()].GetIdentifierName() == name) return i;
      }
      return std::nullopt;
    };
    for (const auto& names : wanted->second) {
      std::vector<size_t> columns;
      for (const auto& name : names) {
        if (auto at = place(name)) columns.push_back(*at);
      }
      if (columns.size() != names.size()) continue;
      side.group_names.push_back(names);
      side.group_columns.push_back(std::move(columns));
    }
  }
  return out;
}

std::string FilteredKeySql(dd::ClientContext& context, const FilteredSide& side, const std::string& at_version) {
  Relation relation;
  if (side.scan == side.get) {
    relation = ScanWhere(context, *side.get, "", at_version);
  } else {
    Replacements replacements;
    if (!at_version.empty()) replacements.push_back(dd::LogicalPlanSQLExportReplacement{*side.get, ScanWhere(context, *side.get, "", at_version)});
    relation = Export(context, *side.scan, replacements);
  }
  const auto bindings = side.scan->GetColumnBindings();
  auto field = [&](size_t column) -> std::string {
    if (column >= bindings.size()) throw NotPlaced("a filtered side's column is not among its columns");
    std::optional<size_t> at;
    for (size_t i = 0; i < relation.fields.size(); ++i) {
      if (relation.fields[i].source_binding == bindings[column]) at = i;
    }
    if (!at) throw NotPlaced("a filtered side's column is not among its exported columns");
    return "c" + std::to_string(*at);
  };
  std::string select = field(side.column) + " AS k";
  for (size_t g = 0; g < side.group_columns.size(); ++g) {
    std::string hashed;
    for (size_t column : side.group_columns[g]) hashed += (hashed.empty() ? "" : ", ") + field(column);
    select += ", hash(" + hashed + ") AS g" + std::to_string(g);
  }
  std::string names;
  for (size_t i = 0; i < relation.fields.size(); ++i) names += (i ? ", " : "") + std::string("c") + std::to_string(i);
  return "SELECT " + select + " FROM (" + ToSql(relation) + ") AS hcf(" + names + ")";
}

PlanEstimates RefineEstimates(dd::LogicalOperator& root, const NdvSource& source) {
  Refiner refiner(source);
  refiner.Refine(root);
  refiner.SaveDistinctCounts();
  return std::move(refiner.out);
}

}  // namespace hardcharger::plan
