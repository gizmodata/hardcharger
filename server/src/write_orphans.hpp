// The files a distributed INSERT or CREATE TABLE AS leaves behind when it never commits.
//
// Such a write has every node write its rows as one Parquet file in the target table's directory
// of the lake, named hc-<statement id>-<node>.parquet, and registers them all in one DuckLake
// transaction on the node that runs the statement (the coordinator). Until that commit the files
// belong to no snapshot. When the write fails or is cancelled, the coordinator removes them itself
// (RemoveLakeFile, local or object storage alike). When it dies (or its commit fails), nothing does,
// so every node's sweeper takes them later:
//
//  - A file is taken only if this cluster's write journal names it (the coordinator journals every
//    file of a write in the cluster's store, with the lake's identity, before any node writes, and
//    forgets them once the write commits; a write that fails takes its files back and keeps its
//    entries, as a node may still be writing one), for this very lake (the same
//    metadata and data path, WriteLakeIdentity), and if DuckLake lists it as an orphan (ducklake_delete_orphaned_files with
//    dry_run: no snapshot of the lake, current or old, references it), its name is a distributed
//    write's (hc-q_...parquet; DuckLake's own files are never touched), and it was last modified more
//    than the lease (cluster_write_orphan_lease_seconds) ago.
//  - A coordinator never registers files whose write began more than half the lease ago: such a
//    write fails and removes its files. So a file older than the lease belongs to a write that can
//    no longer commit (half a lease of margin for the commit itself and for clock differences
//    between the nodes and the storage), and a write that commits is never swept.
//  - A node finishes its file only while its claim holds (half the lease from when the write
//    began): one that finishes later removes it itself and fails (Session::FenceClaimedWrite), so
//    no file of a write lands more than half the lease after its entries were journaled.
//  - A journaled file that is not there (never written, taken back, or removed by a sweep) is
//    forgotten only once its entry is more than twice the lease old (from the journal, or from the
//    write's failure, which dates them anew before it takes any file back), checked in the store as
//    it forgets: every file a node may still finish lands well within that time.
//  - One sweeper at a time does the work: the first node among the live ones (by name), every
//    quarter of the lease (at most hourly), over every DuckLake this node has attached.
//  A file no journal entry names (another lake's sharing the data path, another cluster's, one put
//  there by hand) is never taken, whatever DuckLake's list of this lake says; a cluster without a
//  store keeps no journal, and its sweep takes nothing.
#pragma once

#include <duckdb_v2.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace hardcharger {

struct Runtime;

// Whether `path`'s last part is the name of a file a node writes for a distributed write.
bool IsDistributedWriteFile(std::string_view path);

// The directory name of a table's distributed writes' files: the first 32 hex digits of the
// SHA-256 of "<schema>\n<table>" (a name of the server's making, whatever the table is called).
std::string DistributedWriteTableKey(std::string_view schema, std::string_view table);

// The one file node `node` writes for distributed write `statement_id` into the table whose key
// (DistributedWriteTableKey) is `table_key`, in the lake whose data path is `data_path`:
// <data path>/hardcharger-writes/<table key>/hc-<statement id>-<node>.parquet, never a path made
// of a schema's or table's name. Empty when `table_key` is not such a key, `statement_id` is not a
// statement id or `data_path` is empty.
std::string DistributedWriteFile(std::string_view data_path, std::string_view table_key, std::string_view statement_id,
                                 std::string_view node);

// Removes `path` (a local path or an object storage URL) through the instance's file system,
// as the server; true when it is gone afterwards (or was never there).
bool RemoveLakeFile(duckdb_v2_connection_handle connection, const std::string& path);

// What a node's file of a distributed write holds, from its footer: its rows, and its columns as
// DuckDB reads them ("name TYPE, ..."); or the error reading it gave.
struct WrittenFile {
  std::string rows;
  std::string columns;
  std::string error;
};

// Each of `files` read as above, all at once (each a footer read: of object storage, requests
// whose latency would otherwise add up file by file), as the server on the instance
// `connection` belongs to; in the order of `files`.
std::vector<WrittenFile> ReadWrittenFiles(duckdb_v2_connection_handle connection, const std::vector<std::string>& files);

// Which lake catalog `catalog` of the instance `connection` belongs to is, the same on every node
// that attached it: a digest of its metadata (DuckLake's own path, which may carry credentials,
// never kept itself) and its data path. Empty when it is no attached DuckLake.
std::string WriteLakeIdentity(duckdb_v2_connection_handle connection, const std::string& catalog);

// An ATTACH can publish a DuckLake's internal PostgreSQL catalog before its new metadata
// schema commits. Binding a query then can cache the missing schema on that whole node.
class WriteSweepCatalogs {
 public:
  class Change {
   public:
    explicit Change(WriteSweepCatalogs& catalogs) : catalogs_(catalogs) {
      ++catalogs_.changing_;
      // A sweep already in a catalog or filesystem operation yields at its next boundary.
      std::lock_guard wait(catalogs_.sweep_);
    }
    ~Change() { --catalogs_.changing_; }
    Change(const Change&) = delete;
    Change& operator=(const Change&) = delete;
   private:
    WriteSweepCatalogs& catalogs_;
  };
  bool Changing() const { return changing_.load() != 0; }
  std::unique_lock<std::mutex> TrySweep() {
    std::unique_lock lock(sweep_);
    if (Changing()) lock.unlock();
    return lock;
  }
 private:
  std::atomic<size_t> changing_{0};
  std::mutex sweep_;
};

// The write journal as the sweep reads it (ClusterRegistry::JournaledWrites, ForgetWriteFile).
struct WriteJournal {
  // The files journaled for a lake (by WriteLakeIdentity) longer than `older_than` ago; nullopt
  // when there is no journal.
  std::function<std::optional<std::vector<std::string>>(const std::string& lake, std::chrono::seconds older_than)> journaled;
  // Forgets one file's entry; with `only_older_than` above zero, only while the entry is still
  // older than that, as the store has it when it forgets (a write that failed since the sweep read
  // the journal dated its entries anew: they stay).
  std::function<void(const std::string& file, std::chrono::seconds only_older_than)> forget;
};

struct OrphanSweep {
  int64_t lakes = 0;    // DuckLakes looked at
  int64_t removed = 0;  // files removed
  std::vector<std::string> removed_paths;
  std::vector<std::string> errors;  // per lake or file; the sweep goes on
};

// One sweep over every DuckLake attached to the instance `connection` belongs to (a server
// connection, no caller's): the distributed writes' files `journal` names for that lake, that no
// snapshot references and last modified more than `lease` ago are removed.
OrphanSweep SweepDistributedWriteOrphans(duckdb_v2_connection_handle connection, std::chrono::seconds lease,
                                         const WriteJournal& journal, WriteSweepCatalogs& catalogs);

// The sweeper thread: sweeps every quarter of the lease (1 s to 1 h) while this node is the
// first live one; Stop() ends it.
class WriteOrphanSweeper {
 public:
  WriteOrphanSweeper(Runtime& runtime, duckdb_v2_instance_handle instance, std::chrono::seconds lease);
  ~WriteOrphanSweeper();
  WriteOrphanSweeper(const WriteOrphanSweeper&) = delete;
  WriteOrphanSweeper& operator=(const WriteOrphanSweeper&) = delete;
  void Start();
  void Stop();

 private:
  void Run();

  Runtime& runtime_;
  duckdb_v2_instance_handle instance_;
  std::chrono::seconds lease_;
  std::mutex mutex_;
  std::condition_variable wake_;
  bool stopping_ = false;
  std::thread thread_;
};

}  // namespace hardcharger
