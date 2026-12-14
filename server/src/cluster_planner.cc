#include "cluster_planner.hpp"
#include "cluster_placement.hpp"
#include "authz/resolver.hpp"

#include <arrow/api.h>
#include <boost/json.hpp>
#include <duckdb/common/enum_util.hpp>
#include <duckdb/common/type_visitor.hpp>
#include <duckdb/main/config.hpp>
#include <duckdb/main/capi_v2/capi_v2_internal.hpp>
#include <duckdb/function/scalar/generic_common.hpp>
#include <duckdb/parser/expression/cast_expression.hpp>
#include <duckdb/parser/expression/columnref_expression.hpp>
#include <duckdb/parser/parser.hpp>
#include <duckdb/planner/binder.hpp>
#include <duckdb/planner/expression/bound_aggregate_expression.hpp>
#include <duckdb/planner/expression/bound_columnref_expression.hpp>
#include <duckdb/planner/logical_operator.hpp>
#include <duckdb/planner/planner.hpp>
#include <duckdb/optimizer/optimizer.hpp>
#include <duckdb/planner/expression/bound_comparison_expression.hpp>
#include <duckdb/planner/filter/expression_filter.hpp>
#include <duckdb/planner/operator/logical_comparison_join.hpp>
#include <duckdb/planner/operator/logical_aggregate.hpp>
#include <duckdb/planner/operator/logical_get.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>

#include "duckdb_sql.hpp"
#include "sql_text.hpp"

namespace hardcharger {

namespace json = boost::json;

namespace {

std::string Lower(std::string text) {
  for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}


std::string Text(const json::value& value, const char* key) {
  const auto* object = value.if_object();
  const auto* field = object ? object->if_contains(key) : nullptr;
  return field && field->is_string() ? std::string(field->as_string()) : std::string();
}

bool IsAggregate(const json::value& node, const std::set<std::string>& aggregates) {
  return Text(node, "class") == "FUNCTION" && aggregates.contains(Lower(Text(node, "function_name")));
}


// An aggregate of this query's own: a subquery's aggregates are the subquery's.
bool HasAggregate(const json::value& node, const std::set<std::string>& aggregates) {
  if (const auto* object = node.if_object()) {
    if (Text(node, "class") == "SUBQUERY") return false;
    if (IsAggregate(node, aggregates)) return true;
    for (const auto& [key, child] : *object) {
      if (HasAggregate(child, aggregates)) return true;
    }
  } else if (const auto* array = node.if_array()) {
    for (const auto& child : *array) {
      if (HasAggregate(child, aggregates)) return true;
    }
  }
  return false;
}

std::string Serialize(duckdb_v2_connection_handle connection, std::string_view sql) {
  return chargewire_duckdb::QueryText(connection, "SELECT json_serialize_sql(" + SqlLiteral(sql) + ")::VARCHAR");
}

// A residual inequality in a semi/anti hash join can require many tuples for the
// same equality key. Only use the source row count for a single file scan and
// simple row-to-row comparisons. A selective constant predicate or a reducing
// operator, such as DISTINCT, invalidates that conservative build-size estimate.
bool BroadBuildPredicate(const duckdb::Expression& expr) {
  using namespace duckdb;
  if (expr.GetExpressionType() == ExpressionType::OPERATOR_IS_NOT_NULL) return true;
  if (!BoundComparisonExpression::IsComparison(expr)) return false;
  const auto& comparison = expr.Cast<BoundFunctionExpression>();
  return BoundComparisonExpression::Left(comparison).GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
         BoundComparisonExpression::Right(comparison).GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF;
}

bool ExistenceBuildMayExceedBudget(duckdb::ClientContext& context, duckdb::LogicalOperator& op, uint64_t bytes) {
  using namespace duckdb;
  if (op.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) return false;
  auto& join = op.Cast<LogicalComparisonJoin>();
  if (join.join_type != JoinType::SEMI && join.join_type != JoinType::ANTI &&
      join.join_type != JoinType::RIGHT_SEMI && join.join_type != JoinType::RIGHT_ANTI) return false;
  bool equality = false, residual = false;
  for (const auto& condition : join.conditions) {
    if (!condition.IsComparison()) return false;
    const auto type = condition.GetComparisonType();
    if (type == ExpressionType::COMPARE_EQUAL || type == ExpressionType::COMPARE_NOT_DISTINCT_FROM) equality = true;
    else residual = true;
  }
  if (!equality || !residual) return false;
  auto* build = op.children[1].get();  // optimized join order: DuckDB builds the right child
  uint64_t tuple_bytes = 2 * sizeof(uint64_t);  // hash and hash-table slot, plus fixed-width fields
  for (const auto& t : build->types) {
    if (TypeIsConstantSize(t.InternalType())) tuple_bytes += GetTypeIdSize(t.InternalType());
  }
  while (build->type == LogicalOperatorType::LOGICAL_PROJECTION || build->type == LogicalOperatorType::LOGICAL_FILTER) {
    if (build->type == LogicalOperatorType::LOGICAL_FILTER) {
      for (const auto& expr : build->expressions) if (!BroadBuildPredicate(*expr)) return false;
    }
    build = build->children[0].get();
  }
  if (build->type != LogicalOperatorType::LOGICAL_GET) return false;
  auto& scan = build->Cast<LogicalGet>();
  const auto name = Lower(scan.function.GetName().GetIdentifierName());
  if (name != "ducklake_scan" && name != "parquet_scan" && name != "read_parquet") return false;
  if (scan.table_filters.HasMultiColumnFilters()) return false;
  for (const auto& entry : scan.table_filters) {
    const auto& filter = entry.Filter();
    if (filter.filter_type != TableFilterType::EXPRESSION_FILTER ||
        filter.Cast<ExpressionFilter>().expr->GetExpressionType() != ExpressionType::OPERATOR_IS_NOT_NULL) return false;
  }
  return scan.EstimateSourceCardinality(context) > bytes / tuple_bytes;
}

bool RacingMayDuplicateLargeExistenceBuild(duckdb_v2_connection_handle connection, const std::string& sql, int64_t budget) {
  bool large = false;
  auto& context = *duckdb::capiv2::Convert(connection)->context;
  // The source cardinality callback may read DuckLake's catalog. Keep its table
  // and snapshot valid throughout binding, optimization and estimation.
  try {
    PlanningBind bind;
    context.RunFunctionInTransaction([&] {
      duckdb::Parser parser(context);
      parser.ParseQuery(sql);
      if (parser.statements.size() != 1) return;
      duckdb::Planner planner(context);
      planner.CreatePlan(std::move(parser.statements[0]));
      duckdb::Optimizer optimizer(*planner.binder, context);
      auto root = optimizer.Optimize(std::move(planner.plan));
      root->ResolveOperatorTypes();
      std::vector<duckdb::LogicalOperator*> pending{root.get()};
      while (!pending.empty()) {
        auto& op = *pending.back();
        pending.pop_back();
        if (ExistenceBuildMayExceedBudget(context, op, budget)) {
          large = true;
          return;
        }
        for (const auto& child : op.children) pending.push_back(child.get());
      }
    });
  } catch (const std::exception&) {
    return false;  // An unavailable estimate leaves the normal race policy in place.
  }
  return large;
}

// Estimate the hash table before HAVING can discard groups. DuckDB's
// cardinality above the filter may describe a much smaller result.
bool GroupStatesExceedBudget(duckdb_v2_connection_handle connection, const std::string& sql, int64_t memory_bytes) {
  try {
    PlanningBind bind;
    auto root = duckdb::capiv2::Convert(connection)->ExtractPlan(sql);
    std::vector<const duckdb::LogicalOperator*> pending{root.get()};
    while (!pending.empty()) {
      const auto& op = *pending.back();
      pending.pop_back();
      if (op.type == duckdb::LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY && op.has_estimated_cardinality) {
        const auto& aggregate = op.Cast<duckdb::LogicalAggregate>();
        // One slot per key and partial state plus the hash. Exclude variable-length payloads.
        const auto bytes_per_group = sizeof(uint64_t) * (1 + aggregate.groups.size() + op.expressions.size());
        if (!aggregate.groups.empty() && op.estimated_cardinality > static_cast<uint64_t>(memory_bytes) / bytes_per_group) return true;
      }
      for (const auto& child : op.children) pending.push_back(child.get());
    }
  } catch (const std::exception&) {
    // An unavailable estimate does not exclude a plan.
  }
  return false;
}

// The aggregate functions' names, read from the instance at most every few seconds (an
// extension loaded meanwhile adds its aggregates at the next read), so a statement's plan
// costs a parse and no catalog scan.
std::set<std::string> AggregateNames(duckdb_v2_connection_handle connection) {
  static std::mutex mutex;
  static std::set<std::string> cached;
  static std::chrono::steady_clock::time_point read_at{};
  {
    std::lock_guard lock(mutex);
    if (!cached.empty() && std::chrono::steady_clock::now() - read_at < std::chrono::seconds(10)) return cached;
  }
  auto reader = chargewire_duckdb::QueryArrow(
      connection, "SELECT DISTINCT lower(function_name) AS name FROM duckdb_functions() WHERE function_type = 'aggregate'");
  std::set<std::string> names;
  while (true) {
    std::shared_ptr<arrow::RecordBatch> batch;
    const auto status = reader->ReadNext(&batch);
    if (!status.ok()) throw std::runtime_error(status.ToString());
    if (!batch) break;
    for (int64_t i = 0; i < batch->num_rows(); ++i) {
      auto value = batch->column(0)->GetScalar(i).ValueOrDie();
      names.insert(std::string(std::static_pointer_cast<arrow::StringScalar>(value)->view()));
    }
  }
  std::lock_guard lock(mutex);
  cached = names;
  read_at = std::chrono::steady_clock::now();
  return names;
}

}  // namespace

bool BoundedSelect(duckdb_v2_connection_handle connection, std::string_view sql, int64_t race_memory_bytes) {
  try {
    json::value document = json::parse(Serialize(connection, sql));
    const auto& root = document.as_object();
    if (root.at("error").as_bool()) return false;
    const auto& statements = root.at("statements").as_array();
    if (statements.size() != 1) return false;
    const auto& node = statements[0].as_object().at("node");
    if (Text(node, "type") != "SELECT_NODE") return false;
    // A function with a side effect would run in both runs of a race (and twice is not once).
    struct RaceShape {
      static bool HasSideEffect(const json::value& v, bool& grouped_having, bool& existence) {
        if (const auto* object = v.if_object()) {
          if (Text(v, "subquery_type") == "EXISTS" || Text(v, "join_type") == "SEMI" || Text(v, "join_type") == "ANTI") existence = true;
          if (Text(v, "type") == "SELECT_NODE" && !object->at("having").is_null() &&
              !object->at("group_expressions").as_array().empty()) grouped_having = true;
          if (Text(v, "class") == "FUNCTION") {
            const std::string name = Lower(Text(v, "function_name"));
            if (name == "nextval" || name == "setseed") return true;
          }
          for (const auto& [key, child] : *object) {
            if (HasSideEffect(child, grouped_having, existence)) return true;
          }
        } else if (const auto* array = v.if_array()) {
          for (const auto& child : *array) {
            if (HasSideEffect(child, grouped_having, existence)) return true;
          }
        }
        return false;
      }
    };
    bool grouped_having = false, existence = false;
    if (RaceShape::HasSideEffect(node, grouped_having, existence)) return false;
    const auto& object = node.as_object();
    const auto& modifiers = object.at("modifiers").as_array();
    const bool grouped = !object.at("group_expressions").as_array().empty();
    const bool limited = std::any_of(modifiers.begin(), modifiers.end(), [](const json::value& modifier) {
      return Text(modifier, "type") == "LIMIT_MODIFIER";
    });
    if (!grouped && !limited && !HasAggregate(object.at("select_list"), AggregateNames(connection))) return false;
    // Both racers use the coordinator. Explicit race timing bypasses these cost guards.
    if (race_memory_bytes > 0) {
      if (grouped_having && GroupStatesExceedBudget(connection, std::string(sql), race_memory_bytes / 2)) return false;
      if (existence && RacingMayDuplicateLargeExistenceBuild(connection, std::string(sql), race_memory_bytes / 2)) return false;
    }
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

std::map<std::string, int> StagePartsPerNode(const DistributedPlan& plan, const std::string& asking_node,
                                             bool include_replacements) {
  std::map<std::string, int> parts;
  bool asks = false;
  for (const DistributedStage& stage : plan.stages) {
    if (stage.feed) {
      // Started together and running beside what follows (RunStages).
      if (stage.on_nodes) {
        for (const std::string& n : stage.nodes) ++parts[n];
      } else {
        ++parts[asking_node];
      }
    } else if (stage.distributed) {
      asks = true;  // the asking node's stages run one at a time
    }
  }
  // What the result reads from every node: its own fragment, and each exchange reader it gathers.
  const int gathered = static_cast<int>(plan.gathered_exchange_readers.size()) +
                       (!plan.fragment_sql.empty() || !plan.rows_fragment_sql.empty() ? 1 : 0);
  for (const std::string& n : plan.nodes) parts[n] += gathered + (asks ? 1 : 0);
  // A write can add a gathered stage after placement. Cover that execution
  // shape as well as the original graph's filters, input multiplicity and retries.
  std::map<std::string, int> slots = plan.part_slots;
  if (include_replacements && plan.local_replacements) {
    for (const auto& [node, extra] : plan.replacement_slots) slots[node] += extra;
  }
  for (const auto& [node, count] : slots) parts[node] = std::max(parts[node], count);
  return parts;
}

int StagePartsOnBusiestNode(const DistributedPlan& plan, const std::string& asking_node, std::string* node) {
  int most = 0;
  for (const auto& [name, count] : StagePartsPerNode(plan, asking_node)) {
    if (count > most) {
      most = count;
      if (node) *node = name;
    }
  }
  return most;
}

}  // namespace hardcharger
