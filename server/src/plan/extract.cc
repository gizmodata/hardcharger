#include "plan/extract.hpp"
#include "plan/shares.hpp"
#include "plan/write_target.hpp"

#include <duckdb/catalog/catalog.hpp>
#include <duckdb/catalog/catalog_entry/schema_catalog_entry.hpp>
#include <duckdb/catalog/catalog_entry/table_catalog_entry.hpp>
#include <duckdb/common/error_data.hpp>
#include <duckdb/common/type_visitor.hpp>
#include <duckdb/function/scalar/generic_functions.hpp>
#include <duckdb/main/capi_v2/capi_v2_internal.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/main/settings.hpp>
#include <duckdb/optimizer/cte_inlining.hpp>
#include <duckdb/optimizer/optimizer.hpp>
#include <duckdb/parser/parser.hpp>
#include <duckdb/planner/expression/bound_aggregate_expression.hpp>
#include <duckdb/planner/expression/bound_columnref_expression.hpp>
#include <duckdb/planner/expression/bound_function_expression.hpp>
#include <duckdb/planner/expression/bound_window_expression.hpp>
#include <duckdb/planner/expression_iterator.hpp>
#include <duckdb/planner/logical_operator_deep_copy.hpp>
#include <duckdb/planner/logical_operator_visitor.hpp>
#include <duckdb/planner/operator/logical_aggregate.hpp>
#include <duckdb/planner/operator/logical_comparison_join.hpp>
#include <duckdb/planner/operator/logical_create_table.hpp>
#include <duckdb/planner/operator/logical_cteref.hpp>
#include <duckdb/planner/operator/logical_delete.hpp>
#include <duckdb/planner/operator/logical_get.hpp>
#include <duckdb/planner/operator/logical_insert.hpp>
#include <duckdb/planner/operator/logical_materialized_cte.hpp>
#include <duckdb/planner/operator/logical_merge_into.hpp>
#include <duckdb/planner/operator/logical_projection.hpp>
#include <duckdb/planner/operator/logical_update.hpp>
#include <duckdb/planner/planner.hpp>

#include <optional>

namespace hardcharger::plan {

namespace dd = duckdb;

namespace {

// DuckDB can take a set comparison's collation from either input. The
// operator's own output types describe only its first input. Arrow carries
// the string bytes but not their collation, so even a gather to one node
// could change the result. Check the bound inputs before the optimizer can
// remove a projection or compress a field. Resolve each subtree at most once.
void CheckSetCollations(dd::LogicalOperator& op, dd::ClientContext& context, bool resolved = false) {
  if (op.type == dd::LogicalOperatorType::LOGICAL_EXCEPT || op.type == dd::LogicalOperatorType::LOGICAL_INTERSECT ||
      op.type == dd::LogicalOperatorType::LOGICAL_UNION) {
    if (!resolved) op.ResolveOperatorTypes();
    resolved = true;
    const bool collated = !dd::Settings::Get<dd::DefaultCollationSetting>(context).empty();
    for (const auto& child : op.children) {
      for (const auto& type : child->types) {
        if (dd::TypeVisitor::Contains(type, [collated](const dd::LogicalType& field) {
              return field.id() == dd::LogicalTypeId::VARCHAR &&
                     (collated || !dd::StringType::GetCollation(field).empty());
            })) {
          throw NotPlaced("a set operation with a text collation must run on one node");
        }
      }
    }
  }
  for (auto& child : op.children) CheckSetCollations(*child, context, resolved);
}

// The name of the volatile function in `expression` (deepest first); empty when it calls none.
// error() is not one: DuckDB marks it volatile only so that it is never folded (its own
// IsVolatileIgnoringError skips it too), and it answers alike on every node (a scalar
// subquery's "more than one row" check is one).
std::string VolatileIn(const dd::Expression& expression) {
  if (!expression.IsVolatile()) return {};
  std::string found;
  dd::ExpressionIterator::EnumerateChildren(expression, [&](const dd::Expression& child) {
    if (found.empty()) found = VolatileIn(child);
  });
  if (!found.empty()) return found;
  // The expression itself: only these say volatile of themselves; the others only through a child.
  switch (expression.GetExpressionClass()) {
    case dd::ExpressionClass::BOUND_FUNCTION: {
      const auto& function = expression.Cast<dd::BoundFunctionExpression>().Function();
      const std::string name = function.GetName().GetIdentifierName();
      if (name == dd::ErrorFun::Name || function.GetStability() != dd::FunctionStability::VOLATILE) return {};
      return name;
    }
    case dd::ExpressionClass::BOUND_AGGREGATE: {
      const auto& function = expression.Cast<dd::BoundAggregateExpression>().Function();
      return function.GetStability() == dd::FunctionStability::VOLATILE ? function.GetName().GetIdentifierName() : std::string();
    }
    case dd::ExpressionClass::BOUND_WINDOW: {
      const auto& window = expression.Cast<dd::BoundWindowExpression>();
      if (window.AggregateFunction() && window.AggregateFunction()->GetStability() == dd::FunctionStability::VOLATILE) {
        return window.AggregateFunction()->GetName().GetIdentifierName();
      }
      if (window.WindowFunction() && window.WindowFunction()->GetStability() == dd::FunctionStability::VOLATILE) {
        return window.WindowFunction()->GetName().GetIdentifierName();
      }
      return {};
    }
    default:
      return {};
  }
}

}  // namespace

std::string VolatileFunction(const dd::LogicalOperator& op) {
  std::string found;
  dd::LogicalOperatorVisitor::EnumerateExpressions(op, [&](const dd::unique_ptr<dd::Expression>* expression) {
    if (found.empty() && *expression) found = VolatileIn(**expression);
  });
  for (const auto& child : op.children) {
    if (!found.empty()) break;
    if (child) found = VolatileFunction(*child);
  }
  return found;
}

void InTransaction(dd::ClientContext& context, const std::function<void()>& work) {
  context.RunFunctionInTransaction(work);
}

OptimizedPlan Optimize(dd::ClientContext& context, const std::string& sql) {
  dd::Parser parser(context);
  parser.ParseQuery(sql);
  if (parser.statements.size() != 1) throw NotPlaced("not a single statement");
  auto& statement = *parser.statements[0];
  if (statement.type != dd::StatementType::SELECT_STATEMENT) throw NotPlaced("not a SELECT");
  if (!statement.named_param_map.empty()) throw NotPlaced("the statement has parameters");
  dd::Planner planner(context);
  planner.CreatePlan(std::move(parser.statements[0]));
  CheckSetCollations(*planner.plan, context);
  OptimizedPlan out;
  for (const auto& name : planner.names) out.names.push_back(name.GetIdentifierName());
  out.types = planner.types;
  out.binder = planner.binder;
  // The whole built-in optimizer. ClientContext::ExtractPlan is not an alternative: it
  // resolves bindings to positions, which the SQL exporter refuses.
  dd::Optimizer optimizer(*out.binder, context);
  out.root = optimizer.Optimize(std::move(planner.plan));
  out.root->ResolveOperatorTypes();
  return out;
}

namespace {

using Slot = dd::unique_ptr<dd::LogicalOperator>;

// The places in the plan below `slot` that read the CTE `cte`.
void Readers(Slot& slot, dd::TableIndex cte, std::vector<Slot*>& out) {
  if (slot->type == dd::LogicalOperatorType::LOGICAL_CTE_REF && slot->Cast<dd::LogicalCTERef>().cte_index == cte) {
    out.push_back(&slot);
    return;
  }
  for (auto& child : slot->children) Readers(child, cte, out);
}

// The rows the scans below `op` give by the optimizer's estimates; nullopt when one has none.
std::optional<double> ScanRowsBelow(const dd::LogicalOperator& op) {
  double rows = 0;
  if (op.type == dd::LogicalOperatorType::LOGICAL_GET) {
    if (!op.has_estimated_cardinality) return std::nullopt;
    rows += static_cast<double>(op.estimated_cardinality);
  }
  for (const auto& child : op.children) {
    auto below = ScanRowsBelow(*child);
    if (!below) return std::nullopt;
    rows += *below;
  }
  return rows;
}

bool Has(const dd::LogicalOperator& op, dd::LogicalOperatorType type) {
  if (op.type == type) return true;
  for (const auto& child : op.children) {
    if (Has(*child, type)) return true;
  }
  return false;
}

// Whether a reader of `cte` is below a DELIM_JOIN: a copy holding a DELIM_GET would then answer
// to the wrong join (the engine's own inlining stops for the same reason).
bool ReaderBelowDelimJoin(const dd::LogicalOperator& op, dd::TableIndex cte, bool below) {
  if (op.type == dd::LogicalOperatorType::LOGICAL_CTE_REF && op.Cast<dd::LogicalCTERef>().cte_index == cte) return below;
  below = below || op.type == dd::LogicalOperatorType::LOGICAL_DELIM_JOIN;
  for (const auto& child : op.children) {
    if (ReaderBelowDelimJoin(*child, cte, below)) return true;
  }
  return false;
}

// A copy made through serialization (LogicalOperator::Copy) has none of DuckDB's estimates: the
// estimates of the CTE's own plan, operator by operator, are the copy's too. Without them every
// operator of the copy reads as 1000 rows to whatever estimates or costs it.
void CopyEstimates(const dd::LogicalOperator& from, dd::LogicalOperator& to) {
  if (from.type != to.type) return;
  if (from.has_estimated_cardinality) {
    to.estimated_cardinality = from.estimated_cardinality;
    to.has_estimated_cardinality = true;
  }
  if (from.children.size() != to.children.size()) return;
  for (size_t i = 0; i < from.children.size(); ++i) CopyEstimates(*from.children[i], *to.children[i]);
}

// Inlining can expose a redundant semi join input. For ordinary equality,
//   F SEMI JOIN (SELECT F.k FROM F JOIN D ON F.k = D.k GROUP BY F.k) ON k
// is F SEMI JOIN D ON F.k = D.k. A non-null probe row supplies its own witness in
// the second F. Nulls never match, and the semi join ignores duplicates in D.
// The enclosing join and aggregates stay as they were.
using Op = dd::LogicalOperatorType;

dd::JoinCondition* IntegralEquality(dd::LogicalOperator& op, dd::JoinType kind) {
  if (op.type != Op::LOGICAL_COMPARISON_JOIN || op.children.size() != 2 || !op.expressions.empty()) return nullptr;
  auto& join = op.Cast<dd::LogicalComparisonJoin>();
  if (join.join_type != kind || join.conditions.size() != 1 || !join.duplicate_eliminated_columns.empty())
    return nullptr;
  auto& condition = join.conditions[0];
  if (!condition.IsComparison() || condition.GetComparisonType() != dd::ExpressionType::COMPARE_EQUAL ||
      condition.GetLHS().GetExpressionClass() != dd::ExpressionClass::BOUND_COLUMN_REF ||
      condition.GetRHS().GetExpressionClass() != dd::ExpressionClass::BOUND_COLUMN_REF ||
      condition.GetLHS().GetReturnType() != condition.GetRHS().GetReturnType() ||
      !condition.GetLHS().GetReturnType().IsIntegral())
    return nullptr;
  return &condition;
}

// Only plain Parquet scans, with no pushed restrictions. Compare both the call
// (which the workers replay) and the files it actually bound, in order.
bool SameParquetColumn(dd::LogicalGet& a, dd::ColumnBinding left, dd::LogicalGet& b, dd::ColumnBinding right) {
  auto plain = [](dd::LogicalGet& get, dd::ColumnBinding column) {
    const auto reader = get.function.GetName().GetIdentifierName();
    if ((reader != "read_parquet" && reader != "parquet_scan") || get.GetTable() || get.bind_info ||
        !get.children.empty() || get.parameters.size() != 1 || get.at_clause || get.has_pushed_projection ||
        get.table_filters.HasFilters() || get.extra_info.file_filter_expressions ||
        !get.extra_info.file_filters.empty() || get.extra_info.sample_options || !get.scan_partition_indices.empty() ||
        get.row_group_order_options || get.source_ordinality != dd::OrdinalityType::WITHOUT_ORDINALITY ||
        get.table_index != column.table_index || column.column_index.GetIndex() >= get.GetColumnIds().size())
      return false;
    for (const auto& option : get.named_parameters) {
      if (option.first.GetIdentifierName() != "hive_partitioning" || option.second.type() != dd::LogicalType::BOOLEAN ||
          option.second.IsNull())
        return false;
    }
    const auto& id = get.GetColumnIds()[column.column_index];
    return id.HasPrimaryIndex() && !id.IsVirtualColumn() && !id.HasChildren() && !id.HasType() &&
           id.GetPrimaryIndex() < get.returned_types.size() && get.returned_types[id.GetPrimaryIndex()].IsIntegral();
  };
  if (!plain(a, left) || !plain(b, right) || !(a.function == b.function) ||
      a.GetColumnIds()[left.column_index].GetPrimaryIndex() != b.GetColumnIds()[right.column_index].GetPrimaryIndex() ||
      a.parameters[0].type() != b.parameters[0].type() ||
      !dd::Value::NotDistinctFrom(a.parameters[0], b.parameters[0]) || a.named_parameters != b.named_parameters ||
      a.names != b.names || a.returned_types != b.returned_types)
    return false;
  const auto one = BoundFiles(a), two = BoundFiles(b);
  if (!one || !two || one->size() != two->size()) return false;
  for (size_t i = 0; i < one->size(); ++i) {
    if ((*one)[i].path != (*two)[i].path) return false;
  }
  return true;
}

void PruneRedundantSemiJoinInput(dd::LogicalOperator& op) {
  for (auto& child : op.children) PruneRedundantSemiJoinInput(*child);
  auto* semi = IntegralEquality(op, dd::JoinType::SEMI);
  if (!semi || op.children[0]->type != Op::LOGICAL_GET) return;
  auto* node = op.children[1].get();
  auto column = semi->GetRHS().Cast<dd::BoundColumnRefExpression>().Binding();
  // Trace the comparison column through simple projections and a single GROUP BY.
  // Even a cast or a filter can change the set of values that reach the semi join.
  bool grouped = false;
  while (node->children.size() == 1) {
    if (node->type == Op::LOGICAL_PROJECTION) {
      const auto& projection = node->Cast<dd::LogicalProjection>();
      if (column.table_index != projection.table_index ||
          column.column_index.GetIndex() >= projection.expressions.size())
        return;
      for (const auto& expression : projection.expressions) {
        if (expression->GetExpressionClass() != dd::ExpressionClass::BOUND_COLUMN_REF) return;
      }
      column = projection.expressions[column.column_index]->Cast<dd::BoundColumnRefExpression>().Binding();
    } else if (!grouped && node->type == Op::LOGICAL_AGGREGATE_AND_GROUP_BY) {
      const auto& agg = node->Cast<dd::LogicalAggregate>();
      if (column.table_index != agg.group_index || column.column_index.GetIndex() != 0 || agg.groups.size() != 1 ||
          !agg.expressions.empty() || !agg.grouping_sets.empty() || !agg.grouping_functions.empty() ||
          agg.groups[0]->GetExpressionClass() != dd::ExpressionClass::BOUND_COLUMN_REF)
        return;
      column = agg.groups[0]->Cast<dd::BoundColumnRefExpression>().Binding();
      grouped = true;
    } else {
      return;
    }
    node = node->children[0].get();
  }
  auto* inner = IntegralEquality(*node, dd::JoinType::INNER);
  if (!grouped || !inner || inner->GetLHS().GetReturnType() != semi->GetLHS().GetReturnType() ||
      node->children[0]->type != Op::LOGICAL_GET || node->children[1]->type != Op::LOGICAL_GET ||
      inner->GetLHS().Cast<dd::BoundColumnRefExpression>().Binding() != column ||
      !SameParquetColumn(op.children[0]->Cast<dd::LogicalGet>(),
                         semi->GetLHS().Cast<dd::BoundColumnRefExpression>().Binding(),
                         node->children[0]->Cast<dd::LogicalGet>(), column))
    return;
  semi->RightReference() = std::move(inner->RightReference());
  Slot dimension = std::move(node->children[1]);
  op.children[1] = std::move(dimension);
}

void InlineBelow(dd::Binder& binder, Slot& slot, int tasks, bool apply, std::vector<CopiedCte>& found) {
  for (auto& child : slot->children) InlineBelow(binder, child, tasks, apply, found);
  if (slot->type != dd::LogicalOperatorType::LOGICAL_MATERIALIZED_CTE || slot->children.size() != 2) return;
  auto& cte = slot->Cast<dd::LogicalMaterializedCTE>();
  auto& definition = cte.children[0];
  if (cte.materialize == dd::CTEMaterialize::CTE_MATERIALIZE_ALWAYS || definition->HasSideEffects()) return;
  std::vector<Slot*> readers;
  Readers(cte.children[1], cte.table_index, readers);
  if (readers.size() < 2) return;  // one reader is the engine's to inline, and it did not
  // A copy must be the CTE's rows again: nothing volatile, nothing that reads a CTE being built.
  dd::PreventInlining prevent;
  prevent.VisitOperator(*definition);
  if (prevent.prevent_inlining || Has(*definition, dd::LogicalOperatorType::LOGICAL_RECURSIVE_CTE)) return;
  if (Has(*definition, dd::LogicalOperatorType::LOGICAL_DELIM_GET) && ReaderBelowDelimJoin(*cte.children[1], cte.table_index, false)) return;
  definition->ResolveOperatorTypes();
  for (auto* reader : readers) {
    auto& ref = (*reader)->Cast<dd::LogicalCTERef>();
    if (ref.is_recurring || ref.correlated_columns != 0 || ref.chunk_types != definition->types) return;
  }
  // Whether the copies are worth planning (extract.hpp).
  const auto own = ScanRowsBelow(*cte.children[1]);
  const auto defined = ScanRowsBelow(*definition);
  if (!own || !defined) return;
  const double extra = static_cast<double>(readers.size() - 1) * *defined;
  if (!(extra < static_cast<double>(tasks) * *own)) return;
  const CopiedCte copied{cte.ctename.GetIdentifierName(), readers.size()};
  if (!apply) {
    found.push_back(copied);
    return;
  }
  // Every reader but the last gets a copy with table indexes of its own; the last takes the plan.
  std::vector<Slot> copies;
  try {
    for (size_t i = 0; i + 1 < readers.size(); ++i) {
      dd::LogicalOperatorDeepCopy copier(binder, nullptr);
      copies.push_back(copier.DeepCopy(definition));
      CopyEstimates(*definition, *copies.back());
    }
  } catch (const std::exception&) {
    return;  // a plan that cannot be copied (a scan that does not serialize): as it was
  }
  copies.push_back(std::move(definition));
  for (size_t i = 0; i < readers.size(); ++i) {
    const auto index = (*readers[i])->Cast<dd::LogicalCTERef>().table_index;
    const bool estimated = copies[i]->has_estimated_cardinality;
    const auto rows = copies[i]->estimated_cardinality;
    auto projection = dd::LogicalProjection::CreateIdentity(index, std::move(copies[i]));
    if (estimated) projection->SetEstimatedCardinality(rows);
    *readers[i] = std::move(projection);
  }
  found.push_back(copied);
  Slot rest = std::move(cte.children[1]);
  slot = std::move(rest);
}

}  // namespace

std::vector<CopiedCte> InlineCtes(OptimizedPlan& plan, int tasks, bool apply) {
  std::vector<CopiedCte> found;
  if (tasks < 2 || !plan.root || !plan.binder || !Has(*plan.root, dd::LogicalOperatorType::LOGICAL_MATERIALIZED_CTE)) return found;
  InlineBelow(*plan.binder, plan.root, tasks, apply, found);
  if (apply && !found.empty()) {
    PruneRedundantSemiJoinInput(*plan.root);
    plan.root->ResolveOperatorTypes();
  }
  return found;
}

namespace {

WriteTarget TableTarget(const dd::TableCatalogEntry& table) {
  return {table.ParentCatalog().GetName().GetIdentifierName(), table.ParentSchema().name.GetIdentifierName(),
          table.name.GetIdentifierName()};
}

// The first write of a table in the plan, from the top (a RETURNING puts a projection above it).
std::optional<WriteTarget> WrittenTable(dd::LogicalOperator& op) {
  using Type = dd::LogicalOperatorType;
  switch (op.type) {
    case Type::LOGICAL_INSERT:
      return TableTarget(op.Cast<dd::LogicalInsert>().table);
    case Type::LOGICAL_UPDATE:
      return TableTarget(op.Cast<dd::LogicalUpdate>().table);
    case Type::LOGICAL_DELETE:
      return TableTarget(op.Cast<dd::LogicalDelete>().table);
    case Type::LOGICAL_MERGE_INTO:
      return TableTarget(op.Cast<dd::LogicalMergeInto>().table);
    case Type::LOGICAL_CREATE_TABLE: {
      auto& create = op.Cast<dd::LogicalCreateTable>();
      return WriteTarget{create.schema.ParentCatalog().GetName().GetIdentifierName(), create.schema.name.GetIdentifierName(),
                         create.info->Base().GetTableName().GetIdentifierName()};
    }
    default:
      break;
  }
  for (auto& child : op.children) {
    if (auto found = WrittenTable(*child)) return found;
  }
  return std::nullopt;
}

}  // namespace

WriteTarget BoundWriteTarget(duckdb_v2_connection_handle connection, const std::string& sql) {
  auto& context = *dd::capiv2::Convert(connection)->context;
  std::optional<WriteTarget> target;
  try {
    InTransaction(context, [&] {
      dd::Parser parser(context);
      parser.ParseQuery(sql);
      if (parser.statements.size() != 1) throw NotPlaced("not a single statement");
      if (!parser.statements[0]->named_param_map.empty()) throw NotPlaced("the statement has parameters");
      // Bound only: the binder resolves the target's name; nothing is optimized or run.
      dd::Planner planner(context);
      planner.CreatePlan(std::move(parser.statements[0]));
      if (planner.plan) target = WrittenTable(*planner.plan);
    });
  } catch (const NotPlaced&) {
    throw;
  } catch (const std::exception& e) {
    throw BindRefused(dd::ErrorData(e).Message());
  }
  if (!target) throw NotPlaced("the statement writes no table");
  return *target;
}

}  // namespace hardcharger::plan
