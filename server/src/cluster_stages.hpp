// The rows a distributed statement keeps between its parts, on the node that made them
// (hardcharger_cluster_stage reads them, from any node over the cluster port): the result
// of a stage the asking node ran first, declared (its shape, no rows) at planning so the
// statement that reads it binds, filled before that statement runs, let go when the result
// closes.
//
// Memory: on a server the rows are held in the engine's buffer pool (SetBuffers,
// cluster_rows.hpp): gathered into blocks of about kBlockBytes that DuckDB's memory_limit
// covers and that it evicts to its temp_directory like its own, so they are never an
// addition to the limit. Without buffers (unit tests) the rows stay on the heap.
//
// A budget of its own (cluster_stage_memory_bytes; 0: none, the engine's limit is the
// limit) caps what the stages hold that way. Past it, a stage goes to an Arrow file in
// cluster_spill_directory, read back memory-mapped; with nowhere to spill, the statement
// fails. Keyed by principal: a stage id names nothing to anyone but the user who made it.
#pragma once

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <arrow/ipc/api.h>

#include "cluster_rows.hpp"
#include "platform.hpp"

namespace hardcharger {

struct ClusterStageInfo {
  std::string id;
  std::string principal;
  int64_t rows = 0;
  int64_t bytes = 0;
  bool declared_only = false;  // the shape, no rows yet
  bool spilled = false;        // on disk, past the memory budget
  std::chrono::system_clock::time_point created_at;
};

class ClusterStages {
 public:
  ~ClusterStages() {
    while (!entries_.empty()) Drop(entries_.begin()->first);
    for (const auto& directory : owned_directories_) {
      std::error_code ec;
      std::filesystem::remove_all(PathFromUtf8(directory), ec);
    }
  }

  void SetMemoryLimit(int64_t bytes) {
    std::lock_guard lock(mutex_);
    memory_bytes_ = bytes;
  }

  // Where the rows within the budget are held: blocks of the engine's buffer pool, or,
  // with nullptr, the heap. Lets go of everything held first: a block must not outlive
  // its pool, so a server calls this with nullptr before its engine closes.
  void SetBuffers(RowBuffers* buffers) {
    std::lock_guard lock(mutex_);
    while (!entries_.empty()) Drop(entries_.begin()->first);
    buffers_ = buffers;
  }
  // A block's worth of batches: what a stage's rows are gathered into.
  static constexpr int64_t kBlockBytes = int64_t{4} << 20;

  // Switch atomically with respect to declaring/creating stages. Each process owns only
  // its random child, never the operator's parent directory or another node's files.
  void SetSpillDirectory(const std::string& root, const std::string& fallback,
                         const std::function<void(const std::string&)>& protect) {
    std::lock_guard lock(mutex_);
    if (root == spill_root_ && !directory_.empty()) return;
    if (!entries_.empty()) throw std::runtime_error("cannot change cluster_spill_directory while staged data is retained");
    if (root.find('\0') != std::string::npos) throw std::runtime_error("cluster_spill_directory must not contain NUL");
    std::string directory = fallback;
    if (!root.empty()) {
      auto parent = std::filesystem::absolute(PathFromUtf8(root));
      std::filesystem::create_directories(parent);
      directory = MakePrivateTempDirectory("hardcharger-spill-", Utf8Path(parent));
    }
    try {
      std::filesystem::create_directories(PathFromUtf8(directory));
      if (!IsWritableDirectory(directory)) throw std::runtime_error("cluster_spill_directory is not writable: " + directory);
      protect(directory);
      if (!root.empty()) owned_directories_.push_back(directory);
    } catch (...) {
      if (!root.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(PathFromUtf8(directory), ec);
      }
      throw;
    }
    directory_ = std::move(directory);
    spill_root_ = root;
  }
  std::string spill_root() const {
    std::lock_guard lock(mutex_);
    return spill_root_;
  }
  std::string directory() const {
    std::lock_guard lock(mutex_);
    return directory_;
  }

  int64_t memory_bytes() const {
    std::lock_guard lock(mutex_);
    return memory_bytes_;
  }
  int64_t in_memory_bytes() const {
    std::lock_guard lock(mutex_);
    return in_memory_;
  }

  // Declares (shape) or fills (rows) a stage. Replaces what the id held. Throws when the
  // rows fit neither the memory budget nor a spill (no directory, or a write that failed).
  void Put(const std::string& id, const std::string& principal, std::shared_ptr<arrow::Table> table, bool declared_only) {
    std::lock_guard lock(mutex_);
    RefuseForeign(id, principal);
    Sweep();
    Drop(id);
    Entry entry;
    entry.principal = principal;
    entry.declared_only = declared_only;
    entry.created_at = std::chrono::system_clock::now();
    entry.touched = std::chrono::steady_clock::now();
    entry.spilled_rows = Keep(id, std::move(table), entry);
    entries_[id] = std::move(entry);
  }

  // Fills a stage from `reader`, batch by batch: in memory while the budget allows, and
  // from the first batch that does not fit, all of it in an Arrow file (so a
  // stage larger than the budget never sits on the heap whole). Replaces what the id held.
  // Returns its rows and bytes. Throws what the reader does, and when the rows fit nowhere.
  std::pair<int64_t, int64_t> PutStream(const std::string& id, const std::string& principal,
                                        const std::shared_ptr<arrow::RecordBatchReader>& reader) {
    {
      std::lock_guard lock(mutex_);
      RefuseForeign(id, principal);
    }
    const std::shared_ptr<arrow::Schema> schema = reader->schema();
    std::vector<std::shared_ptr<arrow::RecordBatch>> batches;
    std::vector<std::shared_ptr<StoredRows>> stored;
    RowBuffers* buffers = nullptr;
    int64_t held = 0, rows = 0, bytes = 0;
    std::string path;
    std::shared_ptr<arrow::io::FileOutputStream> out;
    std::shared_ptr<arrow::ipc::RecordBatchWriter> writer;
    auto check = [&path](const arrow::Status& status) {
      if (!status.ok()) throw std::runtime_error("cannot spill a stage to " + path + ": " + status.ToString());
    };
    {
      // A spilled stage of the same id has the file this one would spill to.
      std::lock_guard lock(mutex_);
      auto found = entries_.find(id);
      if (found != entries_.end() && !found->second.path.empty()) Drop(id);
      buffers = buffers_;
    }
    try {
      for (;;) {
        std::shared_ptr<arrow::RecordBatch> batch;
        auto status = reader->ReadNext(&batch);
        if (!status.ok()) throw std::runtime_error(status.message());
        if (!batch) break;
        if (batch->num_rows() == 0) continue;
        const int64_t size = Bytes(batch);
        rows += batch->num_rows();
        bytes += size;
        if (!writer) {
          bool admitted = false;
          {
            std::lock_guard lock(mutex_);
            admitted = Admit(size);
            if (!admitted) path = SpillPath(id);
          }
          if (admitted) {
            held += size;
            if (buffers) {
              stored.push_back(buffers->Store({batch}));
            } else {
              batches.push_back(std::move(batch));
            }
            continue;
          }
          auto opened = arrow::io::FileOutputStream::Open(path);
          check(opened.status());
          out = *opened;
          std::error_code ec;
          std::filesystem::permissions(PathFromUtf8(path), std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                       std::filesystem::perm_options::replace, ec);
          auto made = arrow::ipc::MakeFileWriter(out, schema);
          check(made.status());
          writer = *made;
          for (const auto& kept : batches) check(writer->WriteRecordBatch(*kept));
          batches.clear();
          for (const auto& block : stored) {
            for (const auto& kept : block->Load()) check(writer->WriteRecordBatch(*kept));
          }
          stored.clear();
          std::lock_guard lock(mutex_);
          Forget(held);
          held = 0;
        }
        check(writer->WriteRecordBatch(*batch));
      }
      if (writer) {
        check(writer->Close());
        check(out->Close());
      }
    } catch (...) {
      {
        std::lock_guard lock(mutex_);
        Forget(held);
      }
      if (out) (void)out->Close();
      std::error_code ec;
      if (!path.empty()) std::filesystem::remove(PathFromUtf8(path), ec);
      throw;
    }
    Entry entry;
    entry.principal = principal;
    entry.created_at = std::chrono::system_clock::now();
    entry.touched = std::chrono::steady_clock::now();
    entry.bytes = bytes;
    entry.held = held;
    if (writer) {
      entry.path = path;
      entry.spilled_rows = rows;
    } else if (!stored.empty()) {
      entry.stored = std::move(stored);
      entry.stored_schema = schema;
      entry.stored_rows = rows;
    } else {
      auto table = arrow::Table::FromRecordBatches(schema, batches);
      if (!table.ok()) {
        std::lock_guard lock(mutex_);
        Forget(held);
        throw std::runtime_error("cannot assemble a stage: " + table.status().ToString());
      }
      entry.table = *table;
    }
    std::lock_guard lock(mutex_);
    if (auto old = entries_.find(id); old != entries_.end() && old->second.principal != principal) {
      // Taken by another principal while the rows were read: theirs stays, these go back.
      Forget(entry.held);
      std::error_code ec;
      if (!entry.path.empty()) std::filesystem::remove(PathFromUtf8(entry.path), ec);
      RefuseForeign(id, principal);
    }
    Sweep();
    if (auto old = entries_.find(id); old != entries_.end()) {
      if (old->second.path == path) old->second.path.clear();  // never this stage's own new file
      Drop(id);
    }
    entries_[id] = std::move(entry);
    return {rows, bytes};
  }

  // The stage's rows for its own principal; nullptr when there is no such stage or it is
  // someone else's (said the same way: a stage id names nothing to anyone else).
  std::shared_ptr<arrow::Table> Get(const std::string& id, const std::string& principal,
                                    std::optional<int64_t>* cardinality = nullptr) {
    std::lock_guard lock(mutex_);
    auto found = entries_.find(id);
    if (found == entries_.end() || found->second.principal != principal) return nullptr;
    Entry& entry = found->second;
    entry.touched = std::chrono::steady_clock::now();
    auto table = entry.table ? entry.table : !entry.stored.empty() ? StoredTable(entry) : entry.path.empty() ? nullptr : Load(entry.path);
    // Planning can bind a schema-only declaration before the producer has run.
    if (cardinality && table && !entry.declared_only) *cardinality = table->num_rows();
    return table;
  }

  // A stage held in the buffer pool, read block by block: one block is pinned at a time,
  // so a stage larger than the engine's memory reads like any other evicted data (Get()
  // would pin all of it at once). nullptr when the id is no such stage of this principal
  // (a shape, a stage on the heap or in a spill file: Get() reads those).
  std::shared_ptr<arrow::RecordBatchReader> Read(const std::string& id, const std::string& principal,
                                                 std::optional<int64_t>* cardinality = nullptr) {
    std::lock_guard lock(mutex_);
    auto found = entries_.find(id);
    if (found == entries_.end() || found->second.principal != principal || found->second.stored.empty()) return nullptr;
    Entry& entry = found->second;
    entry.touched = std::chrono::steady_clock::now();
    if (cardinality && !entry.declared_only) *cardinality = entry.stored_rows;
    return std::make_shared<StoredReader>(entry.stored, entry.stored_schema);
  }

  // Marks a stage as still needed (a statement whose later stages take long touches the
  // earlier ones as it goes).
  void Touch(const std::string& id) {
    std::lock_guard lock(mutex_);
    auto found = entries_.find(id);
    if (found != entries_.end()) found->second.touched = std::chrono::steady_clock::now();
  }

  void Remove(const std::string& id) {
    std::lock_guard lock(mutex_);
    Drop(id);
  }

  std::vector<ClusterStageInfo> List() const {
    std::lock_guard lock(mutex_);
    std::vector<ClusterStageInfo> out;
    for (const auto& [id, entry] : entries_) {
      ClusterStageInfo info;
      info.id = id;
      info.principal = entry.principal;
      info.rows = (entry.table ? entry.table->num_rows() : 0) + entry.stored_rows + entry.spilled_rows;
      info.bytes = entry.bytes;
      info.spilled = !entry.path.empty();
      info.declared_only = entry.declared_only;
      info.created_at = entry.created_at;
      out.push_back(std::move(info));
    }
    return out;
  }

  static int64_t Bytes(const std::shared_ptr<arrow::Table>& table) {
    if (!table) return 0;
    int64_t bytes = 0;
    for (const auto& column : table->columns()) {
      for (const auto& chunk : column->chunks()) bytes += Bytes(*chunk->data());
    }
    return bytes;
  }
  static int64_t Bytes(const std::shared_ptr<arrow::RecordBatch>& batch) {
    if (!batch) return 0;
    int64_t bytes = 0;
    for (const auto& column : batch->columns()) bytes += Bytes(*column->data());
    return bytes;
  }

 private:
  struct Entry {
    std::string principal;
    std::shared_ptr<arrow::Table> table;  // on the heap (a shape; or no buffers), or
    std::vector<std::shared_ptr<StoredRows>> stored;  // in blocks of the buffer pool, or
    std::shared_ptr<arrow::Schema> stored_schema;
    int64_t stored_rows = 0;
    std::string path;          // spilled
    int64_t bytes = 0;         // what it takes, in memory or on disk
    int64_t held = 0;          // what its rows take of the memory budget
    int64_t spilled_rows = 0;  // the rows of its spilled table (for the listing)
    bool declared_only = false;
    std::chrono::system_clock::time_point created_at;
    std::chrono::steady_clock::time_point touched;
  };

  // Reads a stage's blocks one after the other. It holds the blocks, not the entry: the
  // rows stay readable when the stage is let go meanwhile.
  class StoredReader : public arrow::RecordBatchReader {
   public:
    StoredReader(std::vector<std::shared_ptr<StoredRows>> blocks, std::shared_ptr<arrow::Schema> schema)
        : blocks_(std::move(blocks)), schema_(std::move(schema)) {}
    std::shared_ptr<arrow::Schema> schema() const override { return schema_; }
    arrow::Status ReadNext(std::shared_ptr<arrow::RecordBatch>* out) override {
      out->reset();
      while (index_ >= loaded_.size()) {
        loaded_.clear();  // unpins the block before the next one comes in
        index_ = 0;
        if (block_ >= blocks_.size()) return arrow::Status::OK();  // the end
        try {
          loaded_ = blocks_[block_]->Load();
        } catch (const std::exception& e) {
          return arrow::Status::IOError(e.what());
        }
        blocks_[block_++].reset();
      }
      *out = loaded_[index_++];
      return arrow::Status::OK();
    }

   private:
    std::vector<std::shared_ptr<StoredRows>> blocks_;
    std::shared_ptr<arrow::Schema> schema_;
    std::vector<std::shared_ptr<arrow::RecordBatch>> loaded_;
    std::size_t block_ = 0, index_ = 0;
  };

  // A stage id another principal holds is refused, never replaced: what the id names stays
  // theirs (a stage id names nothing to anyone but the user who made it, and taking one over
  // would hand that user's producer's rows to the taker). Says nothing of whose it is.
  void RefuseForeign(const std::string& id, const std::string& principal) const {
    auto found = entries_.find(id);
    if (found != entries_.end() && found->second.principal != principal) {
      throw std::runtime_error("the stage id " + id + " is in use");
    }
  }

  static int64_t Bytes(const arrow::ArrayData& data) {
    int64_t bytes = 0;
    for (const auto& buffer : data.buffers) {
      if (buffer) bytes += buffer->size();
    }
    for (const auto& child : data.child_data) bytes += Bytes(*child);
    if (data.dictionary) bytes += Bytes(*data.dictionary);
    return bytes;
  }

  // A file name under the directory, nothing else: a letter, digit, '-' or '_' each.
  std::string SpillPath(const std::string& name) const {
    if (directory_.empty()) {
      throw std::runtime_error("the staged rows do not fit the stage memory budget (" + std::to_string(memory_bytes_) +
                               " bytes, " + std::to_string(in_memory_) + " in use: cluster_stage_memory_bytes), and there is "
                               "nowhere to spill them (cluster_spill_directory)");
    }
    if (name.empty() || name.size() > 160 ||
        !std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_'; })) {
      throw std::runtime_error("a stage name is letters, digits, '-' and '_' only, not '" + name + "'");
    }
    return directory_ + "/" + name + ".arrow";
  }

  // A stage held in blocks as one table. Under the lock.
  static std::shared_ptr<arrow::Table> StoredTable(const Entry& entry) {
    std::vector<std::shared_ptr<arrow::RecordBatch>> batches;
    for (const auto& block : entry.stored) {
      auto loaded = block->Load();
      batches.insert(batches.end(), loaded.begin(), loaded.end());
    }
    auto table = arrow::Table::FromRecordBatches(entry.stored_schema, batches);
    if (!table.ok()) throw std::runtime_error("cannot assemble a stage: " + table.status().ToString());
    return *table;
  }
  // Whether `bytes` more may stay in memory (then counted): within the budget. Under the lock.
  bool Admit(int64_t bytes) {
    if (bytes <= 0) return true;
    if (memory_bytes_ > 0 && in_memory_ + bytes > memory_bytes_) return false;
    in_memory_ += bytes;
    return true;
  }
  void Forget(int64_t bytes) {
    if (bytes > 0) in_memory_ -= bytes;
  }

  // Keeps `table` in memory when the budget allows, else as an Arrow file under `name`.
  // Returns the rows spilled (0 when kept in memory). Under the lock.
  int64_t Keep(const std::string& name, std::shared_ptr<arrow::Table> table, Entry& entry) {
    std::shared_ptr<arrow::Table>& in_memory = entry.table;
    std::string& path = entry.path;
    int64_t& bytes = entry.bytes;
    int64_t& held = entry.held;
    bytes = Bytes(table);
    held = 0;
    if (!table || table->num_rows() == 0) {
      in_memory = std::move(table);  // a shape: nothing to account for
      return 0;
    }
    if (Admit(bytes)) {
      held = bytes;
      if (!buffers_) {
        in_memory = std::move(table);
        return 0;
      }
      try {
        arrow::TableBatchReader reader(*table);
        std::vector<std::shared_ptr<arrow::RecordBatch>> run;
        int64_t run_bytes = 0;
        for (;;) {
          std::shared_ptr<arrow::RecordBatch> batch;
          auto status = reader.ReadNext(&batch);
          if (!status.ok()) throw std::runtime_error("cannot read a stage's rows: " + status.ToString());
          const bool end = batch == nullptr;
          if (!end && batch->num_rows() > 0) {
            run_bytes += Bytes(batch);
            run.push_back(std::move(batch));
          }
          if (!run.empty() && (end || run_bytes >= kBlockBytes)) {
            entry.stored.push_back(buffers_->Store(run));
            run.clear();
            run_bytes = 0;
          }
          if (end) break;
        }
      } catch (...) {
        Forget(held);
        held = 0;
        entry.stored.clear();
        throw;
      }
      entry.stored_schema = table->schema();
      entry.stored_rows = table->num_rows();
      return 0;
    }
    path = SpillPath(name);
    auto out = arrow::io::FileOutputStream::Open(path);
    if (!out.ok()) throw std::runtime_error("cannot spill a stage to " + path + ": " + out.status().ToString());
    auto writer = arrow::ipc::MakeFileWriter(*out, table->schema());
    if (!writer.ok()) throw std::runtime_error("cannot spill a stage to " + path + ": " + writer.status().ToString());
    auto wrote = (*writer)->WriteTable(*table);
    if (wrote.ok()) wrote = (*writer)->Close();
    if (wrote.ok()) wrote = (*out)->Close();
    if (!wrote.ok()) {
      std::error_code ec;
      std::filesystem::remove(PathFromUtf8(path), ec);
      throw std::runtime_error("cannot spill a stage to " + path + ": " + wrote.ToString());
    }
    std::error_code ec;
    std::filesystem::permissions(PathFromUtf8(path), std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::replace, ec);
    return table->num_rows();
  }

  static std::shared_ptr<arrow::Table> Load(const std::string& path) {
    auto file = arrow::io::MemoryMappedFile::Open(path, arrow::io::FileMode::READ);
    if (!file.ok()) throw std::runtime_error("cannot read a spilled stage from " + path + ": " + file.status().ToString());
    auto reader = arrow::ipc::RecordBatchFileReader::Open(*file);
    if (!reader.ok()) throw std::runtime_error("cannot read a spilled stage from " + path + ": " + reader.status().ToString());
    std::vector<std::shared_ptr<arrow::RecordBatch>> batches;
    for (int i = 0; i < (*reader)->num_record_batches(); ++i) {
      auto batch = (*reader)->ReadRecordBatch(i);
      if (!batch.ok()) throw std::runtime_error("cannot read a spilled stage from " + path + ": " + batch.status().ToString());
      batches.push_back(*batch);
    }
    auto table = arrow::Table::FromRecordBatches((*reader)->schema(), batches);
    if (!table.ok()) throw std::runtime_error("cannot read a spilled stage from " + path + ": " + table.status().ToString());
    return *table;
  }

  // Forgets an entry and what it took, in memory or on disk. Under the lock.
  void Drop(const std::string& id) {
    auto found = entries_.find(id);
    if (found == entries_.end()) return;
    Entry& entry = found->second;
    std::error_code ec;
    Forget(entry.held);
    if (!entry.path.empty()) std::filesystem::remove(PathFromUtf8(entry.path), ec);
    entries_.erase(found);
  }

  // A stage nobody has read or touched for six hours belongs to an execution that never
  // let go of it (a node that died mid-statement): dropped, under the lock.
  void Sweep() {
    const auto now = std::chrono::steady_clock::now();
    std::vector<std::string> old;
    for (const auto& [id, entry] : entries_) {
      if (now - entry.touched > std::chrono::hours(6)) old.push_back(id);
    }
    for (const auto& id : old) Drop(id);
  }

  mutable std::mutex mutex_;
  std::map<std::string, Entry> entries_;
  int64_t memory_bytes_ = 0;
  std::string directory_;
  std::string spill_root_;
  std::vector<std::string> owned_directories_;
  int64_t in_memory_ = 0;
  RowBuffers* buffers_ = nullptr;
};

}  // namespace hardcharger
