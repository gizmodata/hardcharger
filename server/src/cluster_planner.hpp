// What a distributed plan is, as the session runs it (the planner itself is
// cluster_placement.hpp): the statement the asking node runs (`merge_sql`, the plan's result
// stage, which reads the nodes' stages through hardcharger_cluster_fragments), the stages it
// runs first, and what the planner was told about the cluster (PlannerContext). A statement
// that is not planned over the nodes says why in `reason`, and runs on one node.
#pragma once

#include "config.hpp"
#include "plan_stages.hpp"

#include <arrow/table.h>
#include <duckdb_v2.h>

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace hardcharger {

// A part of the statement that runs first, on the asking node, with its rows kept there
// under `id` for what comes after it (the merge, and the fragments through
// hardcharger_cluster_stage(id, node)).
struct DistributedStage {
  std::string id;
  std::string what;          // in words: "the subquery in WHERE", "WITH revenue", "the derived table c_orders"
  std::string sql;           // what the asking node runs: a merge of its own, or the part as written
  bool distributed = false;  // `sql` has fragments of its own
  std::string reason;        // why not, when it is not distributed
  std::string fragment_sql;  // its fragments' statement, when distributed
  int64_t files = -1;        // what its split source has, when distributed and known
  int64_t source_bytes = 0;  // compressed bytes in that source, when known
  std::vector<std::string> nodes;
  // A stage that feeds an exchange between the nodes. `fragment_sql`
  // runs on every node of `nodes` (`on_nodes` false: on the asking node alone), each in a
  // stage session of its own (exchange_stage.hpp), started at its place among the stages
  // and running beside what follows; its rows go to the nodes, none to the asking node.
  bool feed = false;
  bool on_nodes = true;
  int plan_stage = -1;  // its number in the placement (and its exchange's)
  // A feed stage that tests runtime filters built by the sinks of earlier feed stages (plan::Stage::
  // sink_filter_bytes): it starts once each of those has ended on every node, when each filter has been
  // merged from the nodes' own (`part_id` there, exchange_operators.hpp SinkFilterId) and kept here under `id`,
  // where its probe reads it.
  struct SinkFilter {
    int stage = -1;
    std::string id, part_id;
  };
  std::vector<SinkFilter> sink_filters;
};

struct DistributedPlan {
  bool eligible = false;
  std::string reason;        // why not, in words (empty when eligible)
  // Eligible, but the cluster would do more work than one node (a source read whole by
  // every node is bigger than the split one): auto leaves it to one node, force runs it.
  std::string not_worth;
  std::string source;        // what is split: read_parquet(...), or catalog.schema.table
  std::string fragment_sql;  // what every node runs on its share
  std::string merge_sql;     // what the asking node runs
  // The result is the rows of one stage on the nodes, with no stage to run before it: a
  // client that reads partitions where they are (Chargewire §6.2) can take each node's share
  // straight from that node, as `pass_through_sql` gives it. Otherwise, why not.
  bool pass_through = false;
  std::string pass_through_reason;
  std::string pass_through_sql;
  // What made this plan: "plan" (cluster_placement.cc), as the statement's record says.
  std::string planner = "plan";
  // The plan-based planner's stages, one per line (plan::StagePlan::Explain).
  std::string placement;
  // The plan-based planner, when every node's rows are final rows of the statement (the
  // result only gathers them): what each node runs to give its own, as columns c0, c1, ...
  // named `result_names` in the result. A write has each node write its rows; otherwise
  // the rows exist only on the asking node (merge_sql) and the write happens there.
  std::string rows_fragment_sql;
  // When that stage reads an exchange between the nodes: the label its claim is offered under
  // while the plan's stages run (RunStages); each node's write runs in a session of that stage.
  std::string rows_exchange_reader;
  std::vector<std::string> result_names;
  int64_t source_bytes = 0;
  int aggregates = 0;
  int groups = 0;
  int64_t files = -1;  // the source's files, when the planner could count them (-1: unknown)
  bool by_rows = false;  // a source's files are shared out by their rows' numbers: one file is then enough
  // Columns whose sketches are still being taken behind this plan (hardcharger.ndv_background):
  // it was made from DuckDB's estimates for them, and the next may be another.
  int sketching = 0;
  // A source of one file (or none) that is not cut by its rows can't be shared out.
  bool NothingToShareOut() const { return files >= 0 && files < 2 && !by_rows; }
  // The files each node reads, decided here and written into the fragment (keyed by the
  // node's name, so a node that joins or leaves between the plan and the run changes
  // nothing): node name -> files. Empty when the split is by hash (files unknown).
  std::vector<std::pair<std::string, std::vector<std::string>>> assignments;
  std::vector<std::string> nodes;  // the nodes the fragments run on, in assignment order
  // What runs before the merge, in order (each may read the ones before it). With stages
  // and no split of its own, the statement's merge is the statement itself, rewritten to
  // read them, run on the asking node (fragment_sql empty).
  std::vector<DistributedStage> stages;
  // Every stage id the planning declared (a shape in the registry), the stages' and those of
  // nested plans that failed: the caller lets go of what `stages` does not run.
  std::vector<std::string> declared;
  // The plan-based planner: the snapshot every stage reads each lake at (lake -> snapshot id),
  // so a retry after a lost node reads what the first run read; and the rows its scans read by
  // the optimizer's estimate (-1: unknown).
  std::map<std::string, std::string> snapshots;
  double scan_rows = -1;
  // The plan-based planner: every stage as the SQL Monitor names it (stage id -> label). Its
  // gather stages are here too, though not in `stages` (the result statement reads them
  // itself, each under its id, through hardcharger_cluster_fragments' `stage` argument).
  struct StageLabel {
    std::string what;
    std::string kind;                  // "gather", "runtime filter"
    double rows = -1;                  // the optimizer's estimate (-1: none)
    std::vector<std::string> filters;  // the runtime filters' stage ids its rows are tested against
    int attempt = 1;                   // the statement's run it belongs to (RunPlaced's retries)
    bool on_nodes = true;              // false: it runs on the asking node alone
  };
  std::map<std::string, StageLabel> stage_labels;
  // The plan-based planner's exchanges between nodes: the statement id its SQL names them
  // by, and every stage that reads or feeds one (a session is opened for each on its nodes,
  // exchange_stage.hpp). Those that feed one are in `stages` (DistributedStage::feed); those
  // the asking node gathers are here by the id their gather runs them under.
  std::string exchange_statement;
  std::vector<PlanStage> exchange_stages;
  std::map<int, std::string> gathered_exchange_readers;
  // Per-node demand derived from the final stage graph, including gathered inputs that
  // do not use an exchange, worker pulls of filters, and replacement shares.
  std::map<std::string, int> part_slots;
  // Coordinator slots held so that a lost node's share of a gather can run again there, counted
  // apart from part_slots: one per peer and gather, which on many nodes can outnumber the plan's
  // own parts. At the part limit a streaming read can keep just one spare per gather.
  // With local_replacements false a lost node costs the statement its retry.
  std::map<std::string, int> replacement_slots;
  int replacement_slots_per_peer = 0;  // one slot per concurrent gather reader
  bool local_replacements = true;
  bool merges_partial_aggregate = false;  // the coordinator consumes all shares before returning rows
  bool replaceable_gathers_only = false;  // missing nodes' shares can run in the coordinator's reserved slots
  bool one_replacement_per_gather = false;  // capped by the part limit before admission
};

struct PlannerContext {
  duckdb_v2_connection_handle connection = nullptr;  // the session's: parses, describes, never scans
  // A forced plan (PlanByPlacement's `force`) stays on one node when that is estimated at
  // under the cluster plan's cost divided by this (plan::PlacementOptions::one_node_margin; 0: never).
  double one_node_margin = 0;
  // The type of an attached catalog ("duckdb", "ducklake", ...), or "" for none.
  std::function<std::string(const std::string& catalog)> catalog_type;
  // The live nodes to share the files out to, by name (this one included); empty: split by
  // hash of the file name at run time instead.
  std::vector<std::string> nodes;
  // This node's name: what a stage read names as the node that holds the rows.
  std::string node;
  // Declares a stage with its shape (an empty table of its columns), so the statements that
  // read it can be bound before it has run. Null: stages are not available (no cluster).
  std::function<void(const std::string& id, std::shared_ptr<arrow::Table> shape)> declare_stage;
  // A prefix for the stage ids of this plan (random per statement).
  std::string stage_prefix;
  // The least memory a participating node's engine has (its DuckDB memory_limit, less what is
  // set aside for the streams between the nodes); zero when any of them has reported none. And
  // this node's own. The placement weighs a stage's hash tables and groups against them.
  int64_t smallest_node_memory_bytes = 0;
  int64_t node_memory_bytes = 0;
  // Coordinator budget for retaining stage results before they spill.
  int64_t stage_memory_bytes = 0;
  // Drop the big side's rows before an exchange when the other side's keys cannot match
  // them (cluster_runtime_filter.hpp; hardcharger.exchange_bloom).
  bool exchange_bloom = true;
  int64_t exchange_bloom_max_bytes = kDefaultBloomMaxBytes;
  int64_t bloom_memory_cap = kMaxBloomBytes;  // smallest worker allowance per parallel bitmap
  // The plan-based planner estimates joins and groups from distinct-count sketches of the lake
  // columns they use (cluster_ndv.hpp; hardcharger.ndv_estimates).
  bool ndv_estimates = false;
  // Automatic SELECTs with no explicit NDV setting may reconsider a local decision.
  bool reconsider_local = false;
  // Missing sketches are taken behind the statement (NdvFiller), not before planning it.
  bool ndv_background = true;
  // Grants and data policies must allow revealing underlying source paths and column bounds.
  bool unrestricted_admin = false;
  // For a distributed write (INSERT ... SELECT into a lake table): the fragments must give
  // final rows (no aggregate, ORDER BY, LIMIT or DISTINCT, which the merge would finish),
  // named as `output_names` (the target's columns), and no merge is made.
  bool require_rows = false;
  std::vector<std::string> output_names;
  // A write whose nodes can write the rows they end with (an INSERT or CREATE TABLE AS into a
  // lake table): its source is placed with the result written where its rows are, not gathered
  // (plan::PlacementOptions::written_byte_seconds), so a source big enough to pay for the
  // nodes runs, and is written, there.
  bool written_result = false;
  // A DELETE or UPDATE whose rows are found across the nodes and changed here by row id: the
  // change reads the table's row ids again (plan::PlacementOptions::applied_by_row_id).
  bool applied_by_row_id = false;
  // The plan-based planner, planning a statement again after a node was lost: the lakes are
  // read at these snapshots (lake -> snapshot id) instead of the current ones.
  std::map<std::string, std::string> pinned_snapshots;
  // The plan-based planner may move rows between the nodes (hash and broadcast exchanges)
  // under this statement id, which no other statement has: the nodes run an exchange network
  // that reaches every one of them. Empty: rows only ever go to the asking node.
  std::string exchange_statement;
};

// Check whether a single SELECT qualifies for the local race. For grouped HAVING,
// also check DuckDB's estimated aggregate memory against the shared race budget.
bool BoundedSelect(duckdb_v2_connection_handle connection, std::string_view sql, int64_t race_memory_bytes);

// The most stage parts one statement may hold at once on a node: each is a thread of that node's
// cluster port (ClusterPortEngineThreads, at least 128) for as long as it runs, most of it waiting
// on other parts' rows. Half the smallest port, so one statement can never take a node's every
// thread and leave the parts it waits for queued behind its own (TPC-DS q58 and q88 on a 4-CPU
// node, before the port had more than two threads a core), and the other half is left to other
// statements and the nodes' own requests. TPC-DS at its most (q88) holds 41.
constexpr int kMaxStagePartsPerNode = 64;
// The parts `plan` holds at once on its busiest node (`node`, when given, names it): every feeding
// stage's part there, the result's gathered parts, and one for the stage the asking node runs.
std::map<std::string, int> StagePartsPerNode(const DistributedPlan& plan, const std::string& asking_node,
                                             bool include_replacements = true);
int StagePartsOnBusiestNode(const DistributedPlan& plan, const std::string& asking_node, std::string* node = nullptr);

}  // namespace hardcharger
