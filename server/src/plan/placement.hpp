// The plan-based distributed planner, part 3: where each operator of the optimized plan runs
// (design §3, §4). Every operator gets the alternatives its children's alternatives allow,
// each with a distribution (how its rows are spread over the tasks that hold them) and a
// cost; the cheapest per distribution is kept on the way up. Where a parent needs another
// distribution, an exchange closes the rows below it into a stage of their own. The result
// is a stage graph whose SQL is written by export.hpp from the plan's own operators. Costs are
// estimated seconds of wall time (cost.hpp).
#pragma once

#include "plan/cost.hpp"
#include "plan/estimates.hpp"
#include "plan/export.hpp"

#include <duckdb/planner/column_binding.hpp>

#include <functional>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace hardcharger::plan {

// An output column that carries a partitioning key.
struct KeyColumn {
  duckdb::ColumnBinding binding;
  std::string hashed_as;  // the type its value was hashed as (kHash)
  // The column holds the key's own value. Otherwise a one-to-one image of it (DuckDB's
  // compressed materialization): equal keys are still equal columns, which is enough for an
  // aggregate to be complete in a task, and not enough to match another side's keys.
  bool exact = true;
  // The column holds the key's own number, in another integer type at most (a cast between
  // integer types, as DuckDB puts under a join to compare narrower keys): two such columns
  // are equal exactly when their keys are, so sides cut into the same ranges of the keys
  // still match task by task. Not so for a compressed image, whose encoding is its own.
  bool same_number = true;
};

struct Distribution {
  enum class Kind {
    kSingle,      // all rows in one place, the asking node
    kReplicated,  // every task sees all rows
    kArbitrary,   // each row in one task, no rule
    kHash,        // each row in the task hash(keys) % tasks names
    kRange,       // each row in the task whose range of the key holds it (NULLs in the first)
  };
  Kind kind = Kind::kSingle;
  // kHash, kRange: per key, the output columns that carry it (none: no column does any more).
  std::vector<std::vector<KeyColumn>> keys;
  int family = 0;  // kRange: scans cut at the same points share a family
  // kHash: the busiest task's share of the rows where the keys have too few values to spread
  // evenly (TPC-H Q16's parts joined to its 8 sizes: half of them in one of three tasks); 0:
  // an even share.
  double busiest = 0;
  // kSingle: rows that arrive through a gather. The asking node reads a gather on
  // CostModel::gather_threads threads, and every operator they pass through before one that
  // holds them (an aggregate's groups, a sort, a join's build side) runs on as many: 0, rows
  // read on all of the node's threads.
  int feed_threads = 0;
  bool Partitioned() const { return kind == Kind::kArbitrary || kind == Kind::kHash || kind == Kind::kRange; }
};

// Work assigned to each task, before pruning. A row-number split counts the row groups
// intersecting each range and describes the cuts. A whole-file split counts distinct files.
struct ScanShare {
  std::string source;
  std::vector<size_t> counts;
  std::string row_note;
};

// How a scan is shared out: one predicate per task, over ScanColumn() names; every row
// satisfies exactly one.
struct ScanSplit {
  Distribution::Kind kind = Distribution::Kind::kArbitrary;  // or kRange
  std::string key;  // kRange: the table column the ranges are of
  int family = 0;
  std::vector<std::string> predicates;
  ScanShare share;
};

struct ScanInfo {
  bool shared = false;             // every node reads the same rows from it
  std::optional<ScanSplit> split;  // how it can be shared out, when it can
  std::vector<ScanSplit> more;     // other ways (by ranges of a key it is joined on): the search chooses
};

enum class Output {
  kResult,     // the statement's result
  kGather,     // all rows to the asking node
  kHash,       // each row to the task hash(k0, k1, ...) % tasks
  kBroadcast,  // all rows to every task
};

// A stage's rows as one of its readers sees them.
struct InputRef {
  int stage = 0;
  Output output = Output::kGather;
  int producer_tasks = 1;
  int task = 0;  // the reading task; -1: whichever task runs the statement (PlacementOptions::task_names)
};

struct Stage {
  int id = 0;
  bool on_workers = false;            // one task per node; otherwise one task on the asking node
  std::vector<std::string> task_sql;  // what each task runs
  Output output = Output::kResult;
  int key_columns = 0;  // kHash: the last columns (k0, k1, ...) are the hash keys, not passed on
  std::vector<int> inputs;
  std::vector<ScanShare> shares;  // only the splits actually chosen for this stage
  std::string what;
  // With PlacementOptions::bind_exchange_stages, for a stage that feeds an exchange (kHash,
  // kBroadcast): its columns as its SQL binds (the rows' own, then a hash exchange's k0, k1,
  // ...), which the reader of the exchange must name before the stage has run anywhere. Also
  // for a gathered stage of the tasks that such a stage reads (PlacementOptions::declare_gathered).
  std::vector<std::string> names;
  duckdb::vector<duckdb::LogicalType> types;
  // The optimizer's estimate of the rows the stage gives, all its tasks together. The stage
  // that reads it is planned again where it runs, and must be told: a source of unknown size
  // there has been joined first, by an inequality, against a large table.
  double rows = 0;
  // Distinct non-null values per broadcast column, in export order. Zero
  // means unknown. Empty if no column has an estimate.
  std::vector<int64_t> distinct;
  // A runtime filter's build (PlacementOptions::runtime_filters): each task gives one row, its
  // filter of its rows' join keys (column f, PlacementOptions::RuntimeFilters::build_sql). It is
  // read only by the probes of later stages (`filters`), never as rows by `inputs`.
  bool filter = false;
  bool partial_aggregate = false;  // sends states to a final aggregation
  // A hash exchange's stage whose sink also builds a runtime filter of the keys it sends (its key
  // columns, hashed as they are partitioned), of this many bytes (0: none): the probes of later
  // stages that list it in `filters` read that filter, merged over its tasks once they have all
  // ended. No second read of the rows: the filter comes of the sending.
  int64_t sink_filter_bytes = 0;
  // The filter stages (earlier ids) this stage's rows are tested against in its own SQL before
  // they leave its tasks: each must have run, and its filters be merged where the probe reads
  // them (PlacementOptions::RuntimeFilters::probe_sql), before this stage starts.
  std::vector<int> filters;
};

// A runtime filter the placement would build, as the cluster sizes it.
// The busiest task's expected share of rows hashed over `tasks` tasks by keys with `values`
// distinct values (each value's rows in one task, the values spread at random): 1/tasks when
// they are many, more when few (8 values over 3 tasks: 0.51).
double BusiestShare(double values, int tasks);

// The seconds evaluating `expression` takes a row, from its calls (CostModel::text_call,
// text_byte for wide text it makes, digest_call); a column, a constant or arithmetic costs
// nothing here.
double EvaluationSeconds(const duckdb::Expression& expression, const CostModel& rates);

struct RuntimeFilterPlan {
  int64_t bytes = 0;  // the filter's size, as build_sql is told
  double pass = 1.0;  // the fraction of the probed rows expected to pass
};

struct StagePlan {
  std::vector<Stage> stages;  // in an order they can run in; the last gives the result
  int tasks = 1;
  // The stage on the tasks whose rows, all tasks together, are the result's rows (columns
  // c0, c1, ... in the result's order), when the result stage only gathers and names them;
  // -1 otherwise (the result needs work on the asking node: a final aggregate, an ORDER BY).
  // A write can then have every task write its own rows.
  int rows_stage = -1;
  double cost = 0;  // estimated seconds
  // What PlacementOptions::ndv changed in the optimizer's estimates (one line each).
  std::vector<std::string> estimates;
  // What the plan's hash tables and groups are over their nodes' memory, in words; empty when
  // they fit, or the nodes' memory is not known.
  std::string memory;
  // A write's source (PlacementOptions::written_byte_seconds): the estimates of the cheapest
  // plan whose tasks write the rows and of the cheapest whose rows are written on the asking
  // node, in words; for a change by row id (applied_by_row_id), of finding its rows on the
  // tasks against running it on the asking node. Empty otherwise.
  std::string written;
  // Why rows that could have left their tasks stayed (a type that does not cross between the
  // nodes whole); empty when no placement was held back by that.
  std::string held_back;
  // The cheapest placement cost no less than PlacementOptions::cost_to_beat: `cost` is its
  // cost, and nothing else was worked out (no stage was written).
  bool unwritten = false;
  std::string Explain() const;
};

struct PlacementOptions {
  int tasks = 1;
  // The rates the costs are worked out from (cost.hpp).
  CostModel cost;
  // What a node may hold in memory (DuckDB's memory_limit there): of the nodes the tasks run on,
  // the least; and the asking node's. A join's hash table and an aggregate's groups are weighed
  // against it (cost.hpp). 0: not known, and nothing is weighed.
  double task_memory_bytes = 0;
  double single_memory_bytes = 0;
  // What the cluster knows of a scan. Null: every scan runs on the asking node only.
  std::function<ScanInfo(duckdb::LogicalGet& get, int tasks)> scan;
  // A SELECT giving a stage's rows to one reader, under the names the stage gave them.
  // `written` holds the stages written so far, the one read among them.
  std::function<std::string(const InputRef& input, const std::vector<Stage>& written)> input_sql;
  // One statement per stage for all its tasks, instead of one each: a task is told from the
  // others by `task_name_sql` (an expression that gives, where a task runs, its name among
  // `task_names`). Empty: one statement per task.
  std::vector<std::string> task_names;
  std::string task_name_sql;
  // The snapshot a catalog table is read at wherever a stage reads it, as the text of an
  // integer, or "" for a table that needs none. Null: none.
  std::function<std::string(duckdb::LogicalGet& get)> at_version;
  // For a gather whose transport does not carry aggregate states as they are: the expression
  // that combines the values of the state column `column`, of the bound type `state`, into one
  // state. Null: combine_aggr(column), which is also what reads an exchange between the tasks
  // (it carries a state as it is).
  std::function<std::string(const std::string& column, const duckdb::LogicalType& state)> combine_states;
  // The same transport for a state that a gathered stage gives as one of its rows' columns (the
  // optimizer's own split of an aggregate over grouping sets): SQL that makes `column` a state
  // again. Null: the column as it is.
  std::function<std::string(const std::string& column, const duckdb::LogicalType& state)> restore_state;
  // Binds the SQL of every stage that feeds an exchange, for Stage::names and Stage::types:
  // `input_sql` must then give SQL that binds in the planning session.
  bool bind_exchange_stages = false;
  // A bind of SQL the placer wrote, for a stage's columns alone: runs `bind` (unset: it is just
  // run). A caller whose input SQL does work when it is bound (it starts the stage it reads)
  // makes that SQL answer with declared columns, and nothing else, for the time of `bind`.
  std::function<void(const std::function<void()>& bind)> shape_bind;
  // Before such a bind of a stage that reads a gathered stage of the tasks: that stage, with
  // its columns as its own SQL binds (Stage::names, Stage::types), for the caller to declare.
  std::function<void(const Stage& gathered)> declare_gathered;
  // Prefer the cheapest plan with a stage on the tasks to a cheaper one without (a caller
  // that insists on the cluster); without such a plan, the cheapest.
  bool across = false;
  // An unmeasured filter can make a semi join appear to keep too many groups.
  std::set<const duckdb::LogicalOperator*> unmeasured_filters;
  // With `across`: the cheapest plan with nothing on the tasks is still taken when it costs
  // under the cheapest plan with a stage there divided by this (0: never). For a statement too
  // big to race, which the cluster usually wins but not always: TPC-DS Q67 at SF1000 gathers
  // 578M rows to one thread of the asking node (300 s) where one node takes 86 s.
  double one_node_margin = 0;
  // A write's source (INSERT ... SELECT, CREATE TABLE AS): the result's rows are written to
  // files where they are, each task writing its own, rather than gathered to the asking node.
  // Seconds a byte of the result takes to write (encoded and stored) per thread: a plan whose
  // rows end spread over the tasks pays its busiest task's share of the bytes and no gather;
  // a plan whose rows end on the asking node pays all of them there. 0: the result is
  // gathered, as a SELECT's is. (StagePlan::rows_stage is the stage whose tasks write.)
  double written_byte_seconds = 0;
  // A DELETE's or UPDATE's rows to change (row ids, an UPDATE's new values): the asking node
  // changes them by row id, which reads this many rows of the table (their row ids) again and
  // looks each up among the rows found. A plan that finds them on the tasks pays that as well;
  // one that finds them on the asking node is the statement run there as it is, which does not.
  // 0: not such a statement.
  double applied_by_row_id = 0;
  // A plan that is to be kept only if it is cheaper than another (one way of planning a
  // statement against another way): when the placement chosen costs no less than this, Place
  // returns its cost alone (StagePlan::unwritten), and writes and binds none of its stages.
  double cost_to_beat = std::numeric_limits<double>::infinity();
  // Runtime filters (design §8.2): where one side of an equi-join leaves its tasks (a gather
  // or a hash exchange of its rows) and the join drops that side's rows without a match, a
  // filter of the other side's keys is built first, and the moving side's stage drops the rows
  // whose keys fail it before they move. The filter is built by a stage of its own over the
  // other side's scans, or, when the other side moves through a hash exchange on the join's
  // keys too, by that exchange's sink as it sends (then the moving side's stage starts once
  // the other side's has ended). Each such plan is an alternative beside the one without; the
  // cost decides. Unset: no runtime filters.
  struct RuntimeFilters {
    // Whether a filter pays, from the optimizer's estimates: the rows that would move, the
    // rows of them the join keeps, the rows of the side it is built from. Its size and
    // expected pass rate; nullopt: no filter.
    // `reread`: the filter is built by a stage of its own that reads the build side again;
    // otherwise by the sink of the build side's own hash exchange (Stage::sink_filter_bytes).
    // `move_cost`: the placement's cost of moving one probe row by the exchange the side takes
    // without the filter (a gather's, or a hash exchange's share of one). `build_keys`: the
    // distinct keys among the build rows, what the filter holds (at most build_rows).
    // `on_workers`: a filter built by every task (false: by the asking node alone).
    std::function<std::optional<RuntimeFilterPlan>(double probe_rows, double passing_rows, double build_rows, bool reread,
                                                   double move_cost, double build_keys, bool on_workers)>
        choose;
    // A task's filter, one row with the column f, over the rows of `rows_sql`: `hash_sql`
    // hashes their keys, each of `keys` (SQL over the same columns) must not be NULL.
    std::function<std::string(const std::string& rows_sql, const std::string& hash_sql, const std::vector<std::string>& keys,
                              const RuntimeFilterPlan& plan)>
        build_sql;
    // The predicate a probing stage adds: `hash_sql` (over its rows) tested against the merged
    // filter of the filter stage `stage`, among `written`.
    std::function<std::string(int stage, const std::vector<Stage>& written, const std::string& hash_sql)> probe_sql;
    // For tests: every filter `choose` allows is taken, whatever the cost says; and with
    // `scan_builds` false, only filters an exchange's sink builds are planned.
    bool always = false;
    bool scan_builds = true;
  };
  std::optional<RuntimeFilters> runtime_filters;
  // Distinct counts of scanned columns and overlaps of join keys (cluster_ndv.hpp sketches):
  // before placing, the optimizer's estimates of equi-joins and grouped aggregates are replaced
  // by ones from them (estimates.hpp), so every choice made by cost follows: how a join's
  // sides move, whether a runtime filter pays (its pass rate is the probe side's share of keys
  // the build side has), and a partial aggregate on the nodes against gathering rows to
  // aggregate once (by the groups' count). Unset, or "ndv" in `off`: DuckDB's estimates.
  std::optional<NdvSource> ndv;
  // Rules not to use: "single-scan" (a scan that can be shared out is read whole in one
  // place), "replicated" (every task reads a table whole), "broadcast", "hash", "colocated",
  // "partial" (partial aggregates, limits and DISTINCTs), "local" (an aggregate, window or
  // DISTINCT complete in each task), "except" (EXCEPT on matching hash partitions),
  // "runtime-filter", "ndv".
  std::set<std::string> off;
};

// Call inside InTransaction, with the plan alive. Throws NotPlaced.
StagePlan Place(duckdb::ClientContext& context, OptimizedPlan& plan, const PlacementOptions& options);

}  // namespace hardcharger::plan
