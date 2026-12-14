// The distributed planner (src/plan, docs/design/plan-based-distributed-planner.md) behind the
// session's planning call: DuckDB's optimized plan of the statement, placed operator by
// operator over the nodes. `merge_sql` is the plan's result stage, which the asking node
// runs. A stage whose rows another stage on the nodes reads sends them over the exchange
// between the nodes (by hash of its key columns, or every row to every node):
// PlannerContext::exchange_statement names the statement they travel under, and without one
// (object_store mode, a node that cannot be reached) only plans whose stages are all gathered
// to the asking node are made. A gathered stage is read through hardcharger_cluster_fragments,
// which gives it retries and lost-node recovery. What the planner cannot place runs on one
// node, and EXPLAIN DISTRIBUTED says why.
#pragma once

#include "cluster_planner.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace hardcharger {

// `force` (hardcharger.distribution = force): the cheapest plan with a stage on the nodes, when
// there is one, even where this node alone would be cheaper.
DistributedPlan PlanByPlacement(const PlannerContext& context, std::string_view sql, bool force);

// The rows the optimized plan of `sql` (a SELECT) reads from its scans, by DuckDB's own
// estimates, bound as the caller; nullopt when it does not plan or a scan has no estimate.
// What the one-node race is gated on (engine.cc RaceCandidate). Nothing is executed.
// What the plan's scans give (after their filters, by the optimizer's estimates) and what they read
// (each table's own rows where its reader knows them): one node's work is the rows it reads.
struct ScanEstimate {
  double kept = 0;
  double read = 0;
};
std::optional<ScanEstimate> PlanScanRows(const PlannerContext& context, std::string_view sql);

// What a read of an Iceberg table gives in a transaction that started at `at_ms` (milliseconds
// since the epoch), from the table's metadata as its catalog's load-table answer has it, by the
// rule the iceberg extension reads a table with no AT clause by: the newest entry of the
// metadata's snapshot-log written at or before that time whose snapshot the table still has
// (or, with no snapshot-log, the newest snapshot written by then). `schema_id`: the schema that
// snapshot was written with; `current_schema_id`: the table's (-1 where the metadata has none).
// nullopt: the table had no snapshot by then. Throws on metadata that is not a JSON object.
struct IcebergSnapshotAt {
  int64_t snapshot_id = 0;
  int64_t schema_id = -1;
  int64_t current_schema_id = -1;
};
std::optional<IcebergSnapshotAt> IcebergSnapshotAtTime(std::string_view metadata_json, int64_t at_ms);

// True on this thread while PlanByPlacement optimizes a statement for the nodes: a value that
// depends on the node running the row (HARDCHARGER_CLUSTER_NODE()) must not be folded into
// a constant here, the asking node's, before the SQL for the nodes is written.
bool PlanningForTheNodes();

// On this thread, the planner is binding SQL it wrote for a stage, to learn the stage's columns
// (plan::PlacementOptions::shape_bind): nothing is to run for that. A gathered stage is read
// through hardcharger_cluster_fragments, which starts the stage on its nodes when it is bound;
// bound here, it answers with the columns declared for the stage instead, and no rows.
class PlannedShapes {
 public:
  static bool Active();
  // The columns declared for a gathered stage (the function's `stage` argument), as a node's
  // result gives them; null: none were declared.
  static std::shared_ptr<arrow::Schema> Of(const std::string& stage);
};

// On this thread, a caller's statement is being bound to be planned, not to run: it is bound
// again when it runs. A table function of this server answers when it is bound
// (sql_functions.cc TableBind), so one called under a PlanningBind would do its work twice; it
// refuses instead (Refuse), and the planner leaves the statement on the asking node with that
// as its reason. Only the caller's statement is bound under one: the SQL the planner writes
// for its stages reads the stages before it through such functions, and is bound without.
class PlanningBind {
 public:
  PlanningBind();
  ~PlanningBind();
  PlanningBind(const PlanningBind&) = delete;
  PlanningBind& operator=(const PlanningBind&) = delete;
  static bool Active();
  // Notes the reason and throws; for a function bound while one is active.
  [[noreturn]] static void Refuse(const std::string& function);
  // The reason noted since the outermost one on this thread began, or empty.
  static std::string Refused();
};

// A write (INSERT, CREATE TABLE AS, UPDATE, DELETE, MERGE, COPY) by a caller who is not a full
// administrator, bound, checked as the caller and optimized on the caller's connection, never
// run: empty when its parts may run on the nodes as the caller, else why not (row or masking
// policies, a view read with its owner's rights, a trigger body run as its owner; the reasons name
// no object). nullopt when access control refuses it to the caller (a missing grant, a write to a
// table with policies): run as written on one node, it gets the caller the one-node refusal itself.
std::optional<std::string> WriteBoundary(const PlannerContext& context, std::string_view statement);

// One value of `sql`, a fixed query of the server's own (never text of a caller's), read on the
// caller's connection as the server: the session's own state (its variables, temporary objects,
// settings), or a lake's metadata the server needs to plan a write (its data path).
std::string ServerQueryText(duckdb_v2_connection_handle connection, const std::string& sql);

// While it lives, the server's own statements on `connection` (a caller's) are not checked as
// the caller's: registering a distributed write's checked files, reading their footers.
class ServerRights {
 public:
  explicit ServerRights(duckdb_v2_connection_handle connection);
  ~ServerRights();
  ServerRights(const ServerRights&) = delete;
  ServerRights& operator=(const ServerRights&) = delete;

 private:
  struct Scope;
  std::unique_ptr<Scope> scope_;
};

// authz::AllowClaimedWrite on the session of `connection`: COPY ... TO exactly `path` needs no
// storage privilege of the caller's until `expires` (seconds since the epoch).
void AllowClaimedWriteOn(duckdb_v2_connection_handle connection, const std::string& path, int64_t expires);

}  // namespace hardcharger
