// The plan-based distributed planner, part 2: SQL for a piece of the optimized plan, written
// by DuckDB's own plan exporter (LogicalPlanSQLExporter), with the planner's relations at the
// piece's edges (design §5, §6):
//   - a scan that reads only a task's share (a predicate over the table's own columns);
//   - an input: rows another stage produced, standing for the plan operator they replace;
//   - an aggregate split in two: the partial half exports aggregate states
//     (agg(x) EXPORT_STATE), the final half combines and finishes them;
//   - a top-N or LIMIT whose partial half keeps limit + offset rows per task.
// Everything here throws NotPlaced when the exporter (or this file) cannot write a piece.
#pragma once

#include <functional>

#include "plan/extract.hpp"

#include <duckdb/planner/logical_plan_sql_exporter.hpp>
#include <duckdb/planner/operator/logical_aggregate.hpp>
#include <duckdb/planner/operator/logical_get.hpp>

#include <string>
#include <vector>

namespace hardcharger::plan {

using Relation = duckdb::LogicalPlanSQLExportRelation;
using Field = duckdb::LogicalPlanSQLExportField;
using Replacements = duckdb::vector<duckdb::LogicalPlanSQLExportReplacement>;

// The subtree at `root` as a relation, each replaced operator read from its replacement.
// With `names`, the result columns are named so (one per column of `root`).
Relation Export(duckdb::ClientContext& context, duckdb::LogicalOperator& root, const Replacements& replacements,
                const std::vector<std::string>* names = nullptr);

std::string ToSql(const Relation& relation);

// "c0", "c1", ...: how a stage names the columns it passes on.
std::vector<std::string> StageColumns(size_t count);

// How the exporter's SQL for `get` names the table's column `column` (a column of the table,
// or one of the scan's virtual columns such as filename), for a predicate given to ScanWhere.
std::string ScanColumn(const duckdb::LogicalGet& get, const std::string& column);

// The unit of the snapshot the statement itself names for the catalog table `get` reads, in
// lower case ("version" for AT (VERSION => ...), "timestamp"); empty when it names none, or
// `get` reads no catalog table.
std::string ScanAtUnit(duckdb::ClientContext& context, duckdb::LogicalGet& get);

// `get` alone, reading only the rows `predicate` keeps (in addition to its own filters; none
// when empty). With `at_version`, a catalog table that names no snapshot itself is read
// AT (VERSION => at_version).
Relation ScanWhere(duckdb::ClientContext& context, duckdb::LogicalGet& get, const std::string& predicate,
                   const std::string& at_version = "");

// Rows produced elsewhere with the columns c0..c<n-1> of `fields`, read from `source_sql` (a
// query), as a relation that can replace the operator those fields came from. Each column is
// cast to its field's type, except aggregate states: one travels as it is between the tasks, and
// one that came another way is written back as a state by `state` (the column, its type).
Relation Input(duckdb::ClientContext& context, const duckdb::vector<Field>& fields, const std::string& source_sql,
               const std::function<std::string(const std::string&, const duckdb::LogicalType&)>* state = nullptr);

struct AggregateSplit {
  std::string partial_sql;               // one row per group per task: groups g<i>, states a<i>
  // The final half's select list, over g<i> and a<i>; a state is combined as combine_aggr(a<i>).
  std::vector<std::string> final_items;
  std::vector<size_t> states;            // the items that are states
  std::vector<std::string> group_columns;
  duckdb::vector<Field> fields;          // the aggregate's own output columns
};

// Splits `aggregate`, exported as `exported` (Export with the aggregate as root).
AggregateSplit SplitAggregate(duckdb::ClientContext& context, duckdb::LogicalAggregate& aggregate, Relation exported);

// The final half over the partial rows read from `source_sql`: replaces the aggregate.
// `combined`, when given, has for each of `split.states` the expression that combines that
// state column's values instead of combine_aggr(a<i>) (a transport that does not carry
// states as they are rebuilds them first).
Relation FinalAggregate(duckdb::ClientContext& context, const AggregateSplit& split, const std::string& source_sql,
                        const std::vector<std::string>* combined = nullptr);

// `exported` is a top-N or LIMIT operator exported as root: its SQL with LIMIT limit + offset
// and no OFFSET, what each task keeps.
std::string PartialLimitSql(Relation exported, uint64_t limit_plus_offset);

}  // namespace hardcharger::plan
