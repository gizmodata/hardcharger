// The plan-based distributed planner, part 1: DuckDB's own optimized logical plan of a
// statement, bound in the caller's session (docs/design/plan-based-distributed-planner.md §2).
//
// The statement is parsed, bound and optimized by the session's own ClientContext, inside
// its current transaction: the catalog, schema, role, settings and snapshot are the
// caller's, and Hardcharger's access-control hooks (post-bind check, pre-optimize check and
// policy rewrite) run as they do for any statement. Nothing is executed.
//
// This file and export.hpp are the only users of DuckDB's planner internals in the
// distributed planner. They are compiled like src/authz (see server/CMakeLists.txt).
#pragma once

#include <duckdb.hpp>
#include <duckdb/planner/binder.hpp>
#include <duckdb/planner/logical_operator.hpp>

#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace hardcharger::plan {

// Why a statement is not planned across the nodes. Never an error for the caller: the
// statement runs on one node, and EXPLAIN DISTRIBUTED gives what() as the reason.
class NotPlaced : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

struct OptimizedPlan {
  duckdb::unique_ptr<duckdb::LogicalOperator> root;
  // Keeps the plan's bound expressions and table indexes alive.
  duckdb::shared_ptr<duckdb::Binder> binder;
  // The statement's own result columns.
  std::vector<std::string> names;
  duckdb::vector<duckdb::LogicalType> types;
};

// The first volatile function the plan calls (DuckDB's FunctionStability::VOLATILE: nextval,
// random, uuid, setseed, ...; a macro's body included, as bound), by name; empty when none. A
// statement that calls one runs on one node: each node would call it on its own (its own
// sequence, its own random state), which is not the one call per row a node makes.
std::string VolatileFunction(const duckdb::LogicalOperator& op);

// Runs `work` in the context's current transaction, or in one of its own under autocommit.
// A plan and everything exported from it must stay inside one call.
void InTransaction(duckdb::ClientContext& context, const std::function<void()>& work);

// The optimized plan of `sql`, one SELECT statement without parameters. Call inside
// InTransaction. Throws NotPlaced for anything else, and what DuckDB throws for a statement
// that does not bind (the caller would get the same error from running it).
OptimizedPlan Optimize(duckdb::ClientContext& context, const std::string& sql);

// Gives every reader of a materialized CTE a copy of the CTE's plan. What reads a materialized
// CTE runs where the CTE's rows are, on the asking node, and so do the joins of those rows with
// the readers' own scans (the subquery of a decorrelated `x < (SELECT avg(..) .. WHERE key =
// outer.key)` reads its table there, whole). With a copy for each reader nothing is held there,
// at the price of working the CTE out once more per further reader.
//
// Only CTEs worth planning both ways are touched, by the optimizer's rows:
//
//   (readers - 1) x the CTE's scan rows  <  tasks x the readers' own scan rows
//
// This only screens out what could not win, to save planning time; the cost of both plans
// decides. The copies spread the readers' scans over the tasks, at (readers - 1) more reads of
// the CTE's sources spread over them too, and they also save sending the CTE's rows to the
// asking node, which rows alone do not see: so the screen leaves a task's worth of room beyond
// the rows' break-even ((tasks - 1) x own). On two nodes that room is what lets a subquery
// whose CTE joins its own table to a small one (TPC-H Q17) be costed at all.
//
// and only where the engine's own inlining would be allowed to copy: no side effects, nothing
// volatile (duckdb::PreventInlining), not MATERIALIZED by the statement's own word, not
// recursive or correlated, no reader below a DELIM_JOIN of a CTE that holds a DELIM_GET, and a
// plan that can be copied. Returns those CTEs; with `apply` false the plan is left as it is (the
// caller plans it both ways and keeps the cheaper: the copies are a candidate, not a rule).
// Call inside the plan's InTransaction, before anything keeps pointers into the plan.
struct CopiedCte {
  std::string name;
  size_t readers = 0;
};
std::vector<CopiedCte> InlineCtes(OptimizedPlan& plan, int tasks, bool apply);

}  // namespace hardcharger::plan
