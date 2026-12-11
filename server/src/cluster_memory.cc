#include "cluster_memory.hpp"

#include <stdexcept>
#include <string>
#include <utility>

#include <arrow/io/api.h>
#include <arrow/ipc/api.h>

#include <duckdb.hpp>
#include <duckdb/common/enums/memory_tag.hpp>
#include <duckdb/common/error_data.hpp>
#include <duckdb/main/capi_v2/capi_v2_internal.hpp>
#include <duckdb/main/database.hpp>
#include <duckdb/parallel/task_scheduler.hpp>
#include <duckdb/storage/buffer/block_handle.hpp>
#include <duckdb/storage/buffer/buffer_handle.hpp>
#include <duckdb/storage/buffer_manager.hpp>

namespace hardcharger {

int64_t EngineMemoryLimitBytes(duckdb_v2_instance_handle instance) {
  auto& database = *duckdb::capiv2::Convert(instance)->GetDatabase().instance;
  const duckdb::idx_t limit = duckdb::BufferManager::GetBufferManager(database).GetMaxMemory();
  // "No limit" is the largest idx_t: nothing to divide.
  return limit > static_cast<duckdb::idx_t>(INT64_MAX) ? 0 : static_cast<int64_t>(limit);
}

uint64_t EngineMemoryUsageBytes(duckdb_v2_instance_handle instance) {
  auto& database = *duckdb::capiv2::Convert(instance)->GetDatabase().instance;
  return duckdb::BufferManager::GetBufferManager(database).GetUsedMemory();
}

int32_t EngineThreads(duckdb_v2_instance_handle instance) {
  auto& database = *duckdb::capiv2::Convert(instance)->GetDatabase().instance;
  return static_cast<int32_t>(duckdb::TaskScheduler::GetScheduler(database).NumberOfThreads());
}

namespace {

constexpr int64_t kAlignment = 64;

[[noreturn]] void Rethrow(const char* what, const std::exception& e) {
  throw std::runtime_error(std::string(what) + ": " + duckdb::ErrorData(e).Message());
}
void Check(const char* what, const arrow::Status& status) {
  if (!status.ok()) throw std::runtime_error(std::string(what) + ": " + status.ToString());
}

// A pinned block as an Arrow buffer: the pin lasts as long as a batch read from it.
class PinnedBlock : public arrow::Buffer {
 public:
  PinnedBlock(duckdb::BufferHandle handle, int64_t size) : arrow::Buffer(handle.Ptr(), size), handle_(std::move(handle)) {}

 private:
  duckdb::BufferHandle handle_;
};

class EngineStoredRows : public StoredRows {
 public:
  EngineStoredRows(duckdb::BufferManager& manager, duckdb::shared_ptr<duckdb::BlockHandle> block,
                   std::vector<std::pair<int64_t, int64_t>> messages, std::vector<std::shared_ptr<arrow::Schema>> schemas,
                   int64_t bytes)
      : manager_(manager), block_(std::move(block)), messages_(std::move(messages)), schemas_(std::move(schemas)),
        bytes_(bytes) {}

  int64_t bytes() const override { return bytes_; }
  int64_t batches() const override { return static_cast<int64_t>(messages_.size()); }
  bool evicted() const override { return block_->GetMemory().IsUnloaded(); }

  std::vector<std::shared_ptr<arrow::RecordBatch>> Load() const override {
    std::shared_ptr<arrow::Buffer> whole;
    try {
      auto block = block_;  // Pin takes it by reference
      whole = std::make_shared<PinnedBlock>(manager_.Pin(block), bytes_);
    } catch (const std::exception& e) {
      Rethrow("cannot bring stored rows back into memory", e);
    }
    std::vector<std::shared_ptr<arrow::RecordBatch>> batches;
    batches.reserve(messages_.size());
    for (std::size_t i = 0; i < messages_.size(); ++i) {
      const auto [offset, length] = messages_[i];
      arrow::io::BufferReader reader(arrow::SliceBuffer(whole, offset, length));
      arrow::ipc::DictionaryMemo dictionaries;
      auto batch = arrow::ipc::ReadRecordBatch(schemas_[i], &dictionaries, arrow::ipc::IpcReadOptions::Defaults(), &reader);
      Check("cannot read stored rows", batch.status());
      batches.push_back(*batch);
    }
    return batches;
  }

 private:
  duckdb::BufferManager& manager_;
  duckdb::shared_ptr<duckdb::BlockHandle> block_;
  std::vector<std::pair<int64_t, int64_t>> messages_;  // offset, length of each batch's message
  std::vector<std::shared_ptr<arrow::Schema>> schemas_;  // each batch's own
  int64_t bytes_;
};

class EngineBuffers : public RowBuffers {
 public:
  explicit EngineBuffers(duckdb::BufferManager& manager) : manager_(manager) {}

  std::shared_ptr<StoredRows> Store(const std::vector<std::shared_ptr<arrow::RecordBatch>>& batches) override {
    const auto options = arrow::ipc::IpcWriteOptions::Defaults();
    std::vector<std::pair<int64_t, int64_t>> messages;
    std::vector<std::shared_ptr<arrow::Schema>> schemas;
    messages.reserve(batches.size());
    schemas.reserve(batches.size());
    int64_t total = 0;
    for (const auto& batch : batches) {
      schemas.push_back(batch->schema());
      int64_t size = 0;
      Check("cannot size rows to store", arrow::ipc::GetRecordBatchSize(*batch, options, &size));
      messages.emplace_back(total, size);
      total += (size + kAlignment - 1) / kAlignment * kAlignment;
    }
    if (total == 0) total = kAlignment;
    duckdb::BufferHandle handle;
    try {
      // Not destroyable: evicted, the block goes to the engine's temporary directory.
      handle = manager_.Allocate(duckdb::MemoryTag::EXTENSION, static_cast<duckdb::idx_t>(total), false);
    } catch (const std::exception& e) {
      Rethrow("no room in the engine's memory for exchanged rows", e);
    }
    arrow::io::FixedSizeBufferWriter writer(
        std::make_shared<arrow::MutableBuffer>(handle.GetDataMutable(), total));
    for (std::size_t i = 0; i < batches.size(); ++i) {
      Check("cannot store rows", writer.Seek(messages[i].first));
      Check("cannot store rows", arrow::ipc::SerializeRecordBatch(*batches[i], options, &writer));
      const auto end = writer.Tell();
      Check("cannot store rows", end.status());
      if (*end - messages[i].first != messages[i].second) {
        throw std::runtime_error("cannot store rows: a batch took " + std::to_string(*end - messages[i].first) +
                                 " bytes, not the " + std::to_string(messages[i].second) + " it was sized at");
      }
    }
    auto block = handle.GetBlockHandle();
    handle.Destroy();  // unpinned: evictable from here on
    return std::make_shared<EngineStoredRows>(manager_, std::move(block), std::move(messages), std::move(schemas), total);
  }

 private:
  duckdb::BufferManager& manager_;
};

}  // namespace

std::unique_ptr<RowBuffers> EngineRowBuffers(duckdb_v2_instance_handle instance) {
  auto& database = *duckdb::capiv2::Convert(instance)->GetDatabase().instance;
  return std::make_unique<EngineBuffers>(duckdb::BufferManager::GetBufferManager(database));
}

}  // namespace hardcharger
