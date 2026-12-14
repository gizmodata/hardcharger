// One memory budget for a cluster node.
//
// The rows a distributed statement keeps outside the engine's operators used to be Arrow
// buffers on the process heap, which DuckDB's memory_limit never sees, under budgets set
// beside the limit (a stage budget of a quarter of it, and streams bounded in batches, not
// bytes): a node with memory_limit 100 GB grew past 125 GB and the kernel killed it.
//
// Now memory_limit is the node's budget:
//
//   stages   the staged rows are held in the engine's buffer pool
//            (cluster_rows.hpp): DuckDB counts them against its limit and evicts them to
//            its temp_directory like its own blocks. cluster_stage_memory_bytes is a cap
//            on them within the pool (0: none); past it they go to cluster_spill_directory;
//   streams  the batches on their way between nodes are still on the heap. Their part of
//            the limit is set aside at startup (DivideNodeMemory) and DuckDB gets the rest
//            as its own memory_limit: readers reserve what they queue (StreamMemory) and
//            wait when there is no room, which holds the sending nodes back.
//
// So the limit is what the process may take, plus allocator slack and what no pool covers
// (the batches inside a stream's sender and receiver, and the little a reader with no room
// takes of its streams so that their nodes keep them). Outside a cluster nothing is divided.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>

#include <duckdb_v2.h>

#include "cluster_rows.hpp"

namespace hardcharger {

struct NodeMemory {
  int64_t limit = 0;    // the configured memory limit, as the engine read it
  int64_t engine = 0;   // DuckDB's memory_limit on this node: the limit less the streams' part
  int64_t stages = 0;   // ClusterStages' cap within the engine's pool (0: none)
  int64_t streams = 0;  // StreamMemory's budget
};

// The streams get a sixteenth of the limit, at least 64 MiB where an eighth of the limit
// is that much, at most 4 GiB. `stage_bytes` is cluster_stage_memory_bytes.
inline NodeMemory DivideNodeMemory(int64_t limit, int64_t stage_bytes) {
  constexpr int64_t kMiB = int64_t{1} << 20, kGiB = int64_t{1} << 30;
  NodeMemory memory;
  if (limit <= 0) return memory;
  memory.limit = limit;
  memory.stages = std::max<int64_t>(stage_bytes, 0);
  memory.streams = std::min({std::max(limit / 16, 64 * kMiB), limit / 8, 4 * kGiB});
  memory.engine = limit - memory.streams;
  return memory;
}

// The budget of the batches between nodes: a reader reserves what it queues ahead of the
// engine (and an estimate of what its streams' clients hold) and waits when there is no
// room. No budget (outside a cluster, unit tests): everything is granted.
class StreamMemory {
 public:
  void SetBudget(int64_t bytes) { budget_.store(bytes, std::memory_order_relaxed); }
  int64_t budget() const { return budget_.load(std::memory_order_relaxed); }

  bool TryReserve(int64_t bytes) {
    if (bytes <= 0) return true;
    const int64_t budget = budget_.load(std::memory_order_relaxed);
    int64_t now = reserved_.load(std::memory_order_relaxed);
    for (;;) {
      if (budget > 0 && now + bytes > budget) {
        refused_.fetch_add(1, std::memory_order_relaxed);
        return false;
      }
      if (reserved_.compare_exchange_weak(now, now + bytes, std::memory_order_relaxed)) return true;
    }
  }
  void Release(int64_t bytes) {
    if (bytes > 0) reserved_.fetch_sub(bytes, std::memory_order_relaxed);
  }

  int64_t reserved() const { return reserved_.load(std::memory_order_relaxed); }
  int64_t refused() const { return refused_.load(std::memory_order_relaxed); }

 private:
  std::atomic<int64_t> budget_{0};
  std::atomic<int64_t> reserved_{0};
  std::atomic<int64_t> refused_{0};
};

// The instance's memory limit in bytes, as DuckDB resolved it (a size, a percentage, or
// its default of 80% of the memory this process may use).
int64_t EngineMemoryLimitBytes(duckdb_v2_instance_handle instance);

// Bytes charged to the engine's buffer pool, including reservations while making room
// for a pending allocation. Samples the total counter across all memory tags.
uint64_t EngineMemoryUsageBytes(duckdb_v2_instance_handle instance);

// The instance's worker threads as DuckDB runs them now (its threads setting, after any SET).
int32_t EngineThreads(duckdb_v2_instance_handle instance);

// The instance's buffer pool as a place for rows (cluster_rows.hpp). Everything stored
// must be let go before the instance closes.
std::unique_ptr<RowBuffers> EngineRowBuffers(duckdb_v2_instance_handle instance);

}  // namespace hardcharger
