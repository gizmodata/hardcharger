// Rows held in the engine's buffer pool.
//
// What a distributed statement keeps between its parts (its staged rows) is
// written into blocks of DuckDB's buffer manager instead of living on the process heap:
// the engine's memory_limit covers them, an unpinned block is evictable like any other
// (DuckDB writes it to its temp_directory when it needs the room and reads it back on the
// next pin), and when nothing can be evicted the statement fails with the engine's own
// out-of-memory error instead of the kernel killing the process.
//
// A block holds a run of record batches as Arrow IPC messages. Load() pins it and returns
// the batches without copying: their buffers are the block's memory, and the pin lasts as
// long as any of them does. Each comes back with the schema it was stored with (never one
// a reader supplies: a stage's declared shape and its batches' own can differ in more
// than names).
//
// The interface is all there is to it, so that an exchange operator of a plan can write
// to and read from the pool directly (Store / Load), not only through ClusterStages and
// the hardcharger_cluster_* table functions; an operator working in DataChunks converts
// at this boundary (ArrowConverter), as results do on their way out.
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include <arrow/api.h>

namespace hardcharger {

class StoredRows {
 public:
  virtual ~StoredRows() = default;  // gives the block back, and its temporary file
  virtual int64_t bytes() const = 0;
  virtual int64_t batches() const = 0;
  // Whether the engine has written the block out and dropped it from memory.
  virtual bool evicted() const = 0;
  // Throws (std::runtime_error) when the block cannot be brought back or read.
  virtual std::vector<std::shared_ptr<arrow::RecordBatch>> Load() const = 0;
};

class RowBuffers {
 public:
  virtual ~RowBuffers() = default;
  // One block with these batches (without dictionaries). Throws
  // (std::runtime_error) when the engine has no room for it and nothing left to evict.
  virtual std::shared_ptr<StoredRows> Store(const std::vector<std::shared_ptr<arrow::RecordBatch>>& batches) = 0;
};

}  // namespace hardcharger
