// The exchange through object storage (cluster_exchange_mode = object_store).
//
// Direct mode pushes a stage's rows over node-to-node connections (exchange_net.hpp). Here the nodes never talk to
// each other: every producing task writes its rows to shared object storage and every consuming task reads the
// partitions it owns from there. For nodes that can only dial out (edge devices behind NAT), and for long jobs on
// spot capacity, where a finished task's output must survive the node that wrote it.
//
// Layout under the location (cluster_exchange_location: s3://, gs://, azure://, or a local directory):
//
//   <location>/hcx-<created, unix seconds, hex>-<128-bit random>/      one per statement (not guessable)
//     x<exchange>/t<task>/a<attempt>.arrows                         ONE object per producing task attempt
//     x<exchange>/t<task>/a<attempt>.commit                         its commit marker (small JSON)
//     x<exchange>/manifest.json                                     the coordinator's choice of attempts
//
// An object: "HCXO" u32 version, a JSON header, then each partition's batches, each batch a complete Arrow IPC
// stream (schema, dictionaries, one record batch, end of stream), then the footer (the same JSON the marker carries),
// u32 footer length, "HCXF". A partition is a byte range of the object: a consumer range-reads only the partitions it owns (the
// partitions of one consumer are contiguous, so one read per producing task). Arrow IPC is versioned and stable
// across releases, unlike the direct mode's DuckDB serialization: nodes of different releases read each other's
// objects, and a reader that meets an object format it does not know fails the statement saying so.
//
// Visibility and attempts: an object becomes visible through its commit marker, written after the object is
// complete. The coordinator records the first attempt of each task that reported success to it and writes
// manifest.json once every task has one; consumers wait for the manifest (bounded: cluster_exchange_object_wait
// seconds), then read exactly the attempts it names. A later or duplicate attempt is never read. A task that
// failed is run again (a new attempt); the outputs of tasks that finished are not produced again.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "exchange.hpp"

namespace duckdb {
class DatabaseInstance;
class FileSystem;
}  // namespace duckdb

namespace hardcharger::exchange {

// The object format this build writes, and the only one it reads.
constexpr uint32_t kObjectFormatVersion = 1;

// ---------------------------------------------------------------------------------------------------------------
// Object storage

class ObjectWriter {
 public:
  virtual ~ObjectWriter() = default;
  virtual void Write(const void* data, uint64_t size) = 0;
  // The object is complete and visible under its name (until then it is not, or is under a temporary name).
  virtual void Close() = 0;
};

class ObjectStore {
 public:
  virtual ~ObjectStore() = default;
  // The location as configured (no credentials in it; logs and errors may show it).
  virtual std::string location() const = 0;
  // `name` is relative to the location ("hcx-.../x0/t1/a0.arrows").
  virtual std::unique_ptr<ObjectWriter> Create(const std::string& name) = 0;
  void Put(const std::string& name, const std::string& bytes);
  // The whole object, or nothing when it does not exist.
  virtual std::optional<std::string> Get(const std::string& name) = 0;
  virtual std::string GetRange(const std::string& name, uint64_t offset, uint64_t length) = 0;
  // Names (relative to the location) of the objects under `prefix`, at any depth.
  virtual std::vector<std::string> List(const std::string& prefix) = 0;
  // Removes every object under `prefix`; returns how many.
  virtual uint64_t RemovePrefix(const std::string& prefix) = 0;
  // Counts of requests made (tests, logs).
  std::atomic<uint64_t> puts{0}, gets{0}, lists{0}, removes{0};
};

// A local directory (tests, a shared mount). Objects are written under a temporary name and renamed.
std::shared_ptr<ObjectStore> MakeLocalObjectStore(const std::string& directory);
// An object store URL through DuckDB's file systems (httpfs for s3:// and gs://, azure for azure:// / az://),
// with the database's own secrets: whatever credentials the server is configured with. Never through a user's
// session: the store has a connection of its own.
std::shared_ptr<ObjectStore> MakeDuckDbObjectStore(duckdb::DatabaseInstance& database, const std::string& location);
// Local directory or URL by the location's form.
std::shared_ptr<ObjectStore> MakeObjectStore(duckdb::DatabaseInstance* database, const std::string& location);
bool IsObjectStoreUrl(const std::string& location);

// Retries `op` on failure with exponential backoff (50 ms doubling, at most `attempts` tries); rethrows the last.
template <typename F>
auto WithRetries(F&& op, int attempts = 5) -> decltype(op());

// ---------------------------------------------------------------------------------------------------------------
// Statement prefixes

// A new statement prefix: "hcx-<seconds hex>-<32 hex random>".
std::string NewStatementPrefix();
// When a statement prefix was made (0: not one of ours).
int64_t StatementPrefixCreated(const std::string& prefix);
std::string ExchangePrefix(const std::string& statement_prefix, uint32_t exchange);
std::string ObjectName(const std::string& exchange_prefix, uint32_t task, uint32_t attempt);
std::string MarkerName(const std::string& exchange_prefix, uint32_t task, uint32_t attempt);
std::string ManifestName(const std::string& exchange_prefix);
// Removes statement prefixes older than `age` (the sweeper; a statement removes its own prefix when it ends).
uint64_t SweepOldPrefixes(ObjectStore& store, std::chrono::seconds age);

// ---------------------------------------------------------------------------------------------------------------
// Where one role of one stage task reads or writes (ExchangeSpec::object).

struct ObjectRoute {
  std::shared_ptr<ObjectStore> store;
  std::string prefix;          // the exchange's prefix (ExchangePrefix)
  uint32_t task = 0;           // producer: the task it writes as (ExchangeSpec::senders are task numbers)
  uint32_t attempt = 0;        // producer: the attempt
  uint32_t consumer = 0;       // consumer: the owner number it reads as (ExchangeSpec::owners are consumer numbers)
  std::chrono::milliseconds wait{std::chrono::seconds(300)};  // consumer: how long to wait for the manifest
  duckdb::DatabaseInstance* database = nullptr;  // for the Arrow conversion's context
  std::string writer_version;  // the server's release, written into the marker for error messages
  // Test hook: the format version written into markers (a node of another release).
  uint32_t format_version = kObjectFormatVersion;
  // Filled while running (tests, logs).
  std::atomic<uint64_t> bytes_written{0}, bytes_read{0};
};

// Contiguous owners: consumer c owns partitions [c*P/C, (c+1)*P/C).
std::vector<NodeId> ContiguousOwners(uint32_t partitions, uint32_t consumers);

// The writer side of one task attempt: frames (DuckDB serialization) are re-encoded as Arrow record batches on the
// sending thread and retained (spillable) until Commit writes the object and its marker.
class ObjectSink {
 public:
  ObjectSink(std::shared_ptr<ObjectRoute> route, const ExchangeSpec& spec, duckdb::BufferManager* manager);
  ~ObjectSink();
  // Thread safe. Returns the Arrow bytes' size.
  void Add(uint32_t partition, const std::string& native_payload, uint64_t rows);
  // Writes the object and then the marker. `counts`: rows and batches per partition.
  void Commit(const std::vector<PartitionCount>& counts);
  uint64_t retained_bytes() const;

 private:
  struct State;
  std::unique_ptr<State> state_;
};

// The reader side: waits for the manifest, then reads every named attempt's partitions this consumer owns and lands
// them in `inbound` (as frames of this node's format) with the marker's counts as each task's final frame.
// Runs on its own thread (Inbound starts it); stops when `stop` turns true.
void FetchObjects(std::shared_ptr<ObjectRoute> route, const ExchangeSpec& spec, Inbound& inbound,
                  const std::atomic<bool>& stop);

// Coordinator: records the chosen attempt of every task. Written once per exchange.
void WriteManifest(ObjectStore& store, const std::string& exchange_prefix, const std::map<uint32_t, uint32_t>& winners);
// Coordinator: the producing stage failed; consumers waiting for the manifest fail at once with `why`.
void WriteManifestFailure(ObjectStore& store, const std::string& exchange_prefix, const std::string& why);

// The exchange location's guard: a file system on DuckDB's virtual file system that claims every path under the
// location and refuses it to every statement (administrators included). The exchange's own reads and writes do not
// go through the virtual file system, so they are not affected. Registered ahead of the server's other guards.
void GuardExchangeLocation(duckdb::DatabaseInstance& database, const std::string& location);
// Whether `path`, as a statement names it, is `location` or under it: an object-store URL compared as (provider,
// bucket or container, key) across the spellings the extensions take (s3a, gcs, az, abfss, the providers' https
// endpoints; "." and ".." segments, %-escapes, repeated slashes), a local path made absolute and canonical, compared
// without case where the file system ignores it, and by file identity of its existing ancestors.
bool ExchangeLocationCovers(const std::string& location, const std::string& path);

// ---------------------------------------------------------------------------------------------------------------

template <typename F>
auto WithRetries(F&& op, int attempts) -> decltype(op()) {
  std::chrono::milliseconds wait(50);
  for (int i = 1;; ++i) {
    try {
      return op();
    } catch (...) {
      if (i >= attempts) throw;
    }
    std::this_thread::sleep_for(wait);
    wait *= 2;
  }
}

}  // namespace hardcharger::exchange
