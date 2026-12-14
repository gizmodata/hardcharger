#include "plan/export.hpp"

#include <cctype>

#include <duckdb/common/string_util.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/parser/expression/cast_expression.hpp>
#include <duckdb/parser/expression/constant_expression.hpp>
#include <duckdb/parser/expression/function_expression.hpp>
#include <duckdb/parser/parser.hpp>
#include <duckdb/parser/query_node/select_node.hpp>
#include <duckdb/parser/result_modifier.hpp>
#include <duckdb/parser/statement/select_statement.hpp>
#include <duckdb/parser/tableref/basetableref.hpp>
#include <duckdb/parser/tableref/subqueryref.hpp>
#include <duckdb/parser/tableref/table_function_ref.hpp>

namespace hardcharger::plan {

namespace dd = duckdb;

namespace {

template <class T>
T Taken(dd::LogicalPlanVerificationResult<T> result, const char* what) {
  if (result.HasError()) {
    std::string why;
    for (const auto& issue : result.GetIssues()) why += (why.empty() ? "" : "; ") + issue.message;
    throw NotPlaced(std::string(what) + ": " + why);
  }
  return std::move(result.GetValue());
}

dd::unique_ptr<dd::QueryNode> ParseSelect(dd::ClientContext& context, const std::string& sql) {
  dd::Parser parser(context);
  parser.ParseQuery(sql);
  if (parser.statements.size() != 1 || parser.statements[0]->type != dd::StatementType::SELECT_STATEMENT) {
    throw NotPlaced("a stage relation did not parse as one SELECT");
  }
  return std::move(parser.statements[0]->Cast<dd::SelectStatement>().node);
}

dd::unique_ptr<dd::ParsedExpression> ParseExpression(dd::ClientContext& context, const std::string& text) {
  dd::Parser parser(context);
  auto list = parser.ParseExpressionList(text);
  if (list.size() != 1) throw NotPlaced("a stage expression did not parse as one expression");
  return std::move(list[0]);
}

dd::SelectNode& AsSelect(Relation& relation, const char* what) {
  if (!relation.query || relation.query->type != dd::QueryNodeType::SELECT_NODE) {
    throw NotPlaced(std::string(what) + " was not exported as a plain SELECT");
  }
  return relation.query->Cast<dd::SelectNode>();
}

bool IsAggregateState(const dd::LogicalType& type) { return type.ToString() == "AGGREGATE_STATE"; }

// `sql` with the text of its string constants blanked: what is left is the statement's own words.
std::string WithoutConstants(const std::string& sql) {
  std::string out = sql;
  bool quoted = false;
  for (size_t i = 0; i < out.size(); ++i) {
    if (out[i] == '\'') {
      if (quoted && i + 1 < out.size() && out[i + 1] == '\'') {
        out[i] = out[i + 1] = ' ';
        ++i;
        continue;
      }
      quoted = !quoted;
    } else if (quoted) {
      out[i] = ' ';
    }
  }
  return out;
}

// How often `text` (without constants) reads the CTE `name`: the exporter writes a read as "name AS r<n>(".
size_t ReadsOf(const std::string& text, const std::string& name) {
  const std::string read = name + " AS r";
  size_t count = 0;
  for (size_t at = text.find(read); at != std::string::npos; at = text.find(read, at + 1)) {
    const char before = at ? text[at - 1] : ' ';
    if (std::isalnum(static_cast<unsigned char>(before)) || before == '_' || before == '.' || before == '"') continue;
    ++count;
  }
  return count;
}

// A source whose rows come through the cluster (an exchange between the nodes, a stage gathered from them) gives
// them once. A statement that reads such a source twice (the plan shared it) reads it once and keeps the rows,
// where an inlined CTE would run the stage's read twice.
void KeepSharedClusterReads(Relation& relation) {
  if (!relation.query) return;
  auto& ctes = relation.query->cte_map.map;
  if (ctes.empty()) return;
  std::vector<std::string> names, bodies;
  for (auto& entry : ctes) {
    names.push_back(entry.first.GetIdentifierName());
    bodies.push_back(entry.second->query_node ? WithoutConstants(entry.second->query_node->ToString()) : std::string());
  }
  std::vector<bool> through(names.size(), false);
  for (size_t i = 0; i < names.size(); ++i) {
    through[i] = bodies[i].find("hardcharger_exchange_scan(") != std::string::npos ||
                 bodies[i].find("hardcharger_cluster_fragments(") != std::string::npos;
  }
  for (bool changed = true; changed;) {
    changed = false;
    for (size_t i = 0; i < names.size(); ++i) {
      if (through[i]) continue;
      for (size_t other = 0; other < names.size() && !through[i]; ++other) {
        if (other != i && through[other] && ReadsOf(bodies[i], names[other]) > 0) through[i] = changed = true;
      }
    }
  }
  const std::string whole = WithoutConstants(relation.query->ToString());
  size_t i = 0;
  for (auto& entry : ctes) {
    if (through[i] && ReadsOf(whole, names[i]) > 1) entry.second->materialized = dd::CTEMaterialize::CTE_MATERIALIZE_ALWAYS;
    ++i;
  }
}

}  // namespace

Relation Export(dd::ClientContext& context, dd::LogicalOperator& root, const Replacements& replacements,
                const std::vector<std::string>* names) {
  dd::LogicalPlanSQLExportOptions options;
  if (names) {
    dd::vector<dd::Identifier> identifiers;
    for (const auto& name : *names) identifiers.push_back(dd::Identifier(name));
    options.output_names = std::move(identifiers);
  }
  if (replacements.empty()) return Taken(dd::LogicalPlanSQLExporter::Export(context, root, options), "plan export");
  Relation relation = Taken(dd::LogicalPlanSQLExporter::ExportWithSources(context, root, replacements, options), "plan export");
  KeepSharedClusterReads(relation);
  return relation;
}

std::string ToSql(const Relation& relation) { return relation.query->ToString(); }

std::vector<std::string> StageColumns(size_t count) {
  std::vector<std::string> names;
  for (size_t i = 0; i < count; ++i) names.push_back("c" + std::to_string(i));
  return names;
}

std::string ScanColumn(const dd::LogicalGet& get, const std::string& column) {
  // The exporter aliases a source's columns by position: lineitem AS r0(column0, column1, ...).
  for (size_t i = 0; i < get.names.size(); ++i) {
    if (get.names[i].GetIdentifierName() == column) return "column" + std::to_string(i);
  }
  for (const auto& entry : get.virtual_columns) {
    if (entry.second.name.GetIdentifierName() == column) return "\"" + dd::StringUtil::Replace(column, "\"", "\"\"") + "\"";
  }
  throw NotPlaced("the scan has no column " + column);
}

namespace {

bool IsText(const dd::ParsedExpression& expression) {
  if (expression.GetExpressionClass() != dd::ExpressionClass::CONSTANT) return false;
  const auto value = expression.Cast<dd::ConstantExpression>().GetLiteral().ToValue();
  return !value.IsNull() && value.type().id() == dd::LogicalTypeId::VARCHAR;
}

// The exporter writes a table function's constant argument under a cast to the type it already has:
// CAST('/data/*.parquet' AS VARCHAR), CAST(list_value('a', 'b') AS VARCHAR[]). Where the statement
// runs, the paths a file reader names are checked against the caller's rights, and only literals
// are paths there (a cast is a computed value): the same text and lists of text, without the cast.
void LiteralArguments(dd::TableRef& from) {
  if (from.type != dd::TableReferenceType::TABLE_FUNCTION) return;
  auto& call = from.Cast<dd::TableFunctionRef>().function;
  if (!call || call->GetExpressionClass() != dd::ExpressionClass::FUNCTION) return;
  for (auto& argument : call->Cast<dd::FunctionExpression>().GetArgumentsMutable()) {
    auto& slot = argument.GetExpressionMutable();
    if (argument.HasName() || !slot || slot->GetExpressionClass() != dd::ExpressionClass::CAST) continue;
    auto& cast = slot->Cast<dd::CastExpression>();
    if (cast.IsTryCast()) continue;
    const std::string to = dd::StringUtil::Upper(cast.TargetType().ToString());
    auto& child = cast.ChildMutable();
    bool plain = to == "VARCHAR" && IsText(*child);
    if (to == "VARCHAR[]" && child->GetExpressionClass() == dd::ExpressionClass::FUNCTION) {
      const auto& list = child->Cast<dd::FunctionExpression>();
      plain = dd::StringUtil::Lower(list.FunctionName().GetIdentifierName()) == "list_value" && !list.GetArguments().empty();
      for (const auto& item : list.GetArguments()) plain = plain && !item.HasName() && IsText(item.GetExpression());
    }
    if (plain) slot = std::move(child);
  }
}

}  // namespace

namespace {

// The SELECT of an exported scan that reads the scan's source. A scan that gives no column of
// its table (count(*)) is exported as a SELECT over a SELECT 1 FROM the table: the one inside.
dd::SelectNode& SourceOf(Relation& relation) {
  auto* scan = &AsSelect(relation, "a scan");
  while (scan->from_table && scan->from_table->type == dd::TableReferenceType::SUBQUERY) {
    auto& inner = scan->from_table->Cast<dd::SubqueryRef>().subquery->node;
    if (!inner || inner->type != dd::QueryNodeType::SELECT_NODE) throw NotPlaced("a scan was not exported as a plain SELECT");
    scan = &inner->Cast<dd::SelectNode>();
  }
  return *scan;
}

}  // namespace

std::string ScanAtUnit(dd::ClientContext& context, dd::LogicalGet& get) {
  Relation relation = Taken(dd::LogicalPlanSQLExporter::Export(context, get), "scan export");
  auto& select = SourceOf(relation);
  if (!select.from_table || select.from_table->type != dd::TableReferenceType::BASE_TABLE) return "";
  auto& table = select.from_table->Cast<dd::BaseTableRef>();
  return table.at_clause ? dd::StringUtil::Lower(table.at_clause->Unit().GetIdentifierName()) : std::string();
}

Relation ScanWhere(dd::ClientContext& context, dd::LogicalGet& get, const std::string& predicate,
                   const std::string& at_version) {
  Relation relation = Taken(dd::LogicalPlanSQLExporter::Export(context, get), "scan export");
  // The predicate goes where the table's columns are.
  auto& select = SourceOf(relation);
  if (select.from_table) LiteralArguments(*select.from_table);
  if (!at_version.empty() && select.from_table && select.from_table->type == dd::TableReferenceType::BASE_TABLE) {
    auto& table = select.from_table->Cast<dd::BaseTableRef>();
    if (!table.at_clause) {
      auto pinned = ParseSelect(context, "SELECT 1 FROM t AT (VERSION => " + at_version + ")");
      table.at_clause = std::move(pinned->Cast<dd::SelectNode>().from_table->Cast<dd::BaseTableRef>().at_clause);
    }
  }
  if (predicate.empty()) return relation;
  if (select.where_clause) {
    select.where_clause = ParseExpression(context, "(" + select.where_clause->ToString() + ") AND (" + predicate + ")");
  } else {
    select.where_clause = ParseExpression(context, predicate);
  }
  return relation;
}

Relation Input(dd::ClientContext& context, const dd::vector<Field>& fields, const std::string& source_sql,
               const std::function<std::string(const std::string&, const dd::LogicalType&)>* state) {
  std::string list;
  for (size_t i = 0; i < fields.size(); ++i) {
    const std::string name = "c" + std::to_string(i);
    if (i) list += ", ";
    if (IsAggregateState(fields[i].type)) {
      // An aggregate state's type has no SQL spelling.
      list += state && *state ? (*state)(name, fields[i].type) + " AS " + name : name;
    } else {
      list += "CAST(" + name + " AS " + fields[i].type.ToString() + ") AS " + name;
    }
  }
  if (fields.empty()) list = "1";  // a zero-column relation keeps the exporter's placeholder column
  Relation relation;
  relation.query = ParseSelect(context, "SELECT " + list + " FROM (" + source_sql + ") AS __hc_input");
  relation.fields = fields;
  return relation;
}

AggregateSplit SplitAggregate(dd::ClientContext& context, dd::LogicalAggregate& aggregate, Relation exported) {
  if (aggregate.grouping_sets.size() > 1 || !aggregate.grouping_functions.empty()) {
    throw NotPlaced("an aggregate with grouping sets is not split");
  }
  auto& select = AsSelect(exported, "an aggregate");
  if (select.select_list.size() != exported.fields.size()) throw NotPlaced("an aggregate's export has other columns than the plan");
  AggregateSplit out;
  for (size_t i = 0; i < exported.fields.size(); ++i) {
    auto& item = select.select_list[i];
    item->ClearAlias();
    if (exported.fields[i].source_binding.table_index == aggregate.aggregate_index) {
      // The call sits under the casts the exporter wrote; the final half keeps those casts
      // around the finished value.
      auto* slot = &item;
      while ((*slot)->GetExpressionClass() == dd::ExpressionClass::CAST) {
        slot = &(*slot)->Cast<dd::CastExpression>().ChildMutable();
      }
      if ((*slot)->GetExpressionClass() != dd::ExpressionClass::FUNCTION) {
        throw NotPlaced("an aggregate was exported as something other than a call");
      }
      auto state = std::move(*slot);
      const std::string name = "a" + std::to_string(i);
      auto& call = state->Cast<dd::FunctionExpression>();
      if (call.FunctionName().GetIdentifierName() == "combine_aggr") {
        // DuckDB's partial-aggregate pushdown already made this a combine of states (its
        // finalize is in the projection above): states in, a state out, in both halves.
        *slot = ParseExpression(context, "combine_aggr(" + name + ")");
      } else if (call.ExportStateMutable()) {
        // The lower half of that pushdown: it gives states itself, so its final half does too.
        *slot = ParseExpression(context, "combine_aggr(" + name + ")");
      } else {
        call.ExportStateMutable() = true;
        *slot = ParseExpression(context, "finalize(combine_aggr(" + name + "))");
      }
      out.final_items.push_back(item->ToString());
      out.states.push_back(i);
      state->SetAlias(dd::Identifier(name));
      item = std::move(state);
    } else {
      const std::string name = "g" + std::to_string(i);
      out.final_items.push_back(name);
      out.group_columns.push_back(name);
      item->SetAlias(dd::Identifier(name));
    }
  }
  out.partial_sql = select.ToString();
  out.fields = std::move(exported.fields);
  return out;
}

Relation FinalAggregate(dd::ClientContext& context, const AggregateSplit& split, const std::string& source_sql,
                        const std::vector<std::string>* combined) {
  std::string list, groups;
  auto items = split.final_items;
  if (combined) {
    for (size_t state = 0; state < split.states.size(); ++state) {
      auto& item = items[split.states[state]];
      const std::string plain = "combine_aggr(a" + std::to_string(split.states[state]) + ")";
      const auto at = item.find(plain);
      if (at == std::string::npos) throw NotPlaced("an aggregate's final half does not combine its state as expected");
      item.replace(at, plain.size(), (*combined)[state]);
    }
  }
  for (size_t i = 0; i < items.size(); ++i) {
    list += (i ? ", " : "") + items[i] + " AS c" + std::to_string(i);
  }
  for (const auto& group : split.group_columns) groups += (groups.empty() ? " GROUP BY " : ", ") + group;
  Relation relation;
  relation.query = ParseSelect(context, "SELECT " + list + " FROM (" + source_sql + ") AS __hc_partial" + groups);
  relation.fields = split.fields;
  return relation;
}

std::string PartialLimitSql(Relation exported, uint64_t limit_plus_offset) {
  if (!exported.query) throw NotPlaced("a LIMIT was not exported");
  bool found = false;
  for (auto& modifier : exported.query->modifiers) {
    if (modifier->type != dd::ResultModifierType::LIMIT_MODIFIER) continue;
    auto& limit = modifier->Cast<dd::LimitModifier>();
    if (limit.limit_type != dd::LimitValueType::ROW_COUNT) throw NotPlaced("a percentage LIMIT is not split");
    limit.limit = dd::ConstantExpression::Number(std::to_string(limit_plus_offset));
    limit.offset.reset();
    found = true;
  }
  if (!found) throw NotPlaced("a LIMIT was exported without a LIMIT clause");
  return exported.query->ToString();
}

}  // namespace hardcharger::plan
