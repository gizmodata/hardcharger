// The plan-based planner's cost model (design §4): what a placement alternative costs, in
// seconds of wall time, from the optimizer's row estimates, the width of the rows that move and
// measured rates. The placement (placement.cc) adds, per alternative:
//   - work: each operator's rows times its rate, divided by the threads of a task and, where
//     the rows are spread over the tasks, by the tasks (the busiest node does its share: the
//     maximum over the nodes of a stage, for evenly shared rows); a node that holds every row
//     (a single node, or a table every task reads whole) does all of it;
//   - moving rows: bytes over the busiest link (an exchange between the nodes: what one node
//     sends or receives; a gather: what the asking node receives; a broadcast from the asking
//     node: what it sends to every other node);
//   - latency: a fixed time per stage on the statement's critical path; the stages that feed
//     one operator start together, so their latencies do not add (the longest counts);
//   - memory: a join's hash table and an aggregate's groups are held by the node that builds
//     them. What of them is over that node's memory (the least of the nodes' for a stage on
//     every node, the asking node's for work there) is written to disk and read back, which
//     costs time; a node with too little memory to do that cannot build them at all, and a
//     plan that asks it to is taken only when every plan does.
// The rates below are the defaults, measured as their comments say; PlacementOptions::cost
// carries them, so a test can set its own.
#pragma once

#include <cstdint>
#include <initializer_list>

namespace hardcharger::plan {

inline constexpr int64_t kSpillFloorBytes = int64_t{128} << 20;

// The threads that read a gather's rows on the asking node (hardcharger_cluster_fragments), of
// the node's `threads`: a quarter. Each waits for the nodes' rows while it has none, so the
// rest stay free for what the asking node runs itself (its own share of the stages): with every
// thread reading the gather, TPC-DS Q4 at SF1000 waited 145 s for its own node's fragment.
inline int GatherThreads(int threads) { return threads >= 4 ? threads / 4 : 1; }

struct CostModel {
  // Measured 2026-12-07 on an Apple M-series laptop: three nodes on loopback, each one DuckDB
  // 2.0.1 with 2 threads, over the harness's TPC-H SF1 lake (32 files a table), each statement
  // run five times (the median kept), its plan forced by turning placement rules off. Loopback
  // between processes moves about what a 15-25 Gbit/s link between hosts does.

  // Seconds per row (per value, for a scan) and thread, from one node's timings: sum() of four
  // lineitem columns 33 ms (2.75 ns a value), GROUP BY l_orderkey 64-80 ms (6M rows into 1.5M
  // groups: 21-27 ns a row), lineitem JOIN orders 63-84 ms (1.5M built, 6M probed), a top-10 of
  // lineitem 14 ms, row_number() over 6M rows in 10,000 partitions 300 ms.
  double scan_row = 2.5e-9;  // a value of a column a scan reads (before the scan's filters)
  double row = 2e-9;         // a row through a filter, a projection, a LIMIT or a top-N
  double build_row = 20e-9;  // a row into a join's hash table or an aggregate's groups
  // A row into an aggregate's groups when they are few enough to stay in a core's cache.
  double few_groups_row = 5e-9;
  double few_groups = 10000;
  double probe_row = 10e-9;  // a row looked up in a join's hash table
  // A row's key hashed and set in, or tested against, a runtime filter (a split-block Bloom
  // filter, cluster_runtime_filter.hpp). One node, 2 threads, TPC-H SF1's 6M lineitem rows:
  // hash() and the test added 12 ms over the scan with a 2 KiB filter, 21 ms with a 1 MiB one
  // (cache misses): 4-7 ns a row and thread.
  double filter_row = 6e-9;
  double sort_row = 80e-9;   // a row through a sort (ORDER BY, a window's partitions)
  // A byte of text into a hash table (an aggregate's groups or values, a join's build side):
  // hashed, compared, copied. One node, 2 threads: customer grouped by its key and four text
  // columns (131 bytes a row) 20 ms against 6 ms by its key alone; lineitem by order, line and
  // l_comment (27 bytes) 358 ms against 176 ms: 1.4-2.2 ns a byte and thread.
  double build_byte = 1.5e-9;
  // Evaluating an expression, a row: a call that makes text (a cast to text, lower(), ||, substr())
  // 7-9 ns; a digest (md5, sha1, sha256) 100 ns; arithmetic and comparisons under 1 ns, not
  // counted. One thread, 3M rows: md5(md5(md5(md5(id::VARCHAR)))) 390 ns a row.
  double text_call = 8e-9;
  double digest_call = 100e-9;
  // A byte of text a call makes beyond the first kShortText (written, then read by what takes
  // it). One thread, 3M rows: hash(repeat(id::VARCHAR, n)) 25 ns a row at n = 1, 217 ns at 60
  // (about 400 bytes), 416 ns at 120; lower() of the 400 bytes 245 ns more: 0.5-0.6 ns a byte.
  double text_byte = 0.5e-9;

  // Moving rows (writing, sending, reading back), bytes per second over one node's link.
  // Between the nodes: 6M lineitem rows of 16-51 bytes hashed by l_orderkey added 5-25 ms
  // over a third of the one-node time (about 2 GB/s a node). Into the asking node (Arrow over
  // HTTP): 6M rows of 8, 32 and 35 bytes gathered for a GROUP BY there added 26-136 ms over the
  // one-node time (0.6-1.2 GB/s).
  double exchange_bytes_per_s = 2e9;
  double gather_bytes_per_s = 1e9;
  // Seconds per aggregate state gathered to the asking node: the transport there (Arrow) does
  // not carry a state as it is, so each is rebuilt from its values before it is combined, one
  // at a time. lineitem summed per order, joined with orders and summed per customer, top 5:
  // 300,000 customer states gathered 229 ms, the same states hashed between the nodes 135 ms;
  // 30,000 supplier states gathered 65 ms, hashed 59 ms.
  double gathered_state = 300e-9;

  // A stage's fixed cost on the critical path (claims, a session on every node, binding its
  // SQL, its first rows through): a hash stage before the gather of a 4,000-row GROUP BY added
  // 13 ms. (Going to the nodes at all costs another 25-30 ms, the same for every plan with a
  // stage there.)
  double stage_seconds = 0.013;
  // Each further stage on a chain: every stage starts at once and pays its fixed cost meanwhile,
  // so one reading another's rows waits only for them to arrive. TPC-H Q16 (SF10) on 3 nodes:
  // its plans of 4 and 5 stages in a chain finished 89 and 86 ms after their stages started; a
  // stage reading 8 constants' stage finished 3.5 ms after it, both started together.
  double hop_seconds = 0.003;
  // Added per stage when the nodes exchange through object storage (cluster_exchange_mode
  // object_store, or a node the others can't reach): a stage reading an exchange polls for its
  // manifest every 50 ms, and its rows are objects written and read back (object store adds
  // 20-90 ms a statement over the direct exchange on a local 3-node cluster, objx2's runs).
  double object_stage_seconds = 0.05;

  // Bytes a row's value of a variable-width type (text, blobs, nested values) is counted as.
  double variable_bytes = 24;

  // Memory (PlacementOptions::task_memory_bytes, single_memory_bytes). A row in a join's hash
  // table or an aggregate's groups takes its bytes and the table's own (its hash, its place).
  double table_entry_bytes = 24;
  // What a node holds of them over its memory limit DuckDB writes to its temporary directory
  // and reads back: bytes per second. One node (DuckDB 2.0.1, 18 threads, a laptop's SSD), 60M
  // BIGINT keys, about 2 GB of groups or of a build side: grouped in 0.15 s with 8 GiB, 0.30 s
  // with 1280 MiB, 0.76 s with 640 MiB, 1.39 s with 256 MiB; joined to themselves in 0.22, 0.62,
  // 0.70 and 0.78 s (1.5-4 GB/s of what is over; with 4 threads 0.32, 0.44 and 1.1 s grouped).
  double spill_bytes_per_s = 2e9;
  // A node with less memory than this cannot write them out and fails the statement: 6M keys
  // (about 200 MB of groups, or of a build side) gave "Out of Memory" with 32 and 64 MiB at 2,
  // 4 and 18 threads, and ran with 128 MiB (60M keys ran with 256 MiB). Such a node holds a
  // hash table of up to this share of its memory, the rest being its threads' own buffers: with
  // 32, 64 and 100 MiB (18 threads) a join built of a quarter of the memory ran 8 times of 8,
  // and one of half of it never; groups of half of it ran, and of all of it never. What does
  // not fit such a node costs `no_spill_seconds` more, so that a plan which leaves it there is
  // the last one taken.
  double spill_floor_bytes = kSpillFloorBytes;
  double no_spill_share = 0.25;
  double no_spill_seconds = 1e9;

  // The threads one task's statement runs on (0: the asking node's DuckDB threads).
  int threads = 0;
  // The threads the asking node reads a gather's rows on, and so the threads of whatever those
  // rows pass through before an operator that holds them (0: GatherThreads of the node's). TPC-DS
  // Q67 at SF1000: its ROLLUP over 578M gathered rows ran 300 s on 8 nodes read on one thread,
  // 86 s when one node ran the whole statement on 32 threads.
  int gather_threads = 0;

  // An aggregate whose group count is the optimizer's guess (no distinct counts of its group
  // columns; DuckDB then says half or all of its input rows) is costed as the mean of its cost
  // with that many groups and with this many: the plan chosen is the one whose cost stays
  // bounded whichever is true, not the one that is cheapest only if the guess is.
  double guessed_few_groups = 1000;

  // The model as if every table were `times` larger (for tests over small tables that stand
  // for large ones): every row and byte costs that much more, and that many fewer groups count
  // as few; a stage's fixed cost stays. The nodes' memory is taken to be that much larger too:
  // what a node holds is weighed against its memory as it is.
  CostModel Scaled(double times) const {
    CostModel model = *this;
    for (double* rate :
         {&model.scan_row, &model.row, &model.build_row, &model.few_groups_row, &model.probe_row, &model.filter_row,
          &model.sort_row, &model.gathered_state, &model.build_byte, &model.text_call, &model.digest_call,
                         &model.text_byte}) {
      *rate *= times;
    }
    model.exchange_bytes_per_s /= times;
    model.gather_bytes_per_s /= times;
    model.few_groups /= times;
    model.guessed_few_groups /= times;
    return model;
  }
};

}  // namespace hardcharger::plan
