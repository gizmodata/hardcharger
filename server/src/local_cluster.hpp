// A cluster on one machine for trying distributed queries: `hardcharger-server --local-cluster N`
// (or `local_cluster: N`, or HARDCHARGER_LOCAL_CLUSTER=N).
//
// This server becomes node-1 of a cluster of N nodes and starts node-2 ... node-N as child
// processes of its own executable. At load time (PrepareLocalCluster) it
//  - takes the local cluster directory (local_cluster_directory; default <database>-local-cluster
//    beside a file database, else hardcharger-local-cluster-<port> under the temp directory),
//    which one server at a time may use (a lock file);
//  - mints a throwaway cluster CA and a certificate per node under <dir>/pki (keys 0600, the
//    CA's key removed once the node certificates are signed: nothing can sign another node),
//    with a new cluster id at every start;
//  - picks the cluster, client and exchange ports together, respecting configured listeners;
//  - gives every node an equal share of this machine's threads and of the memory limit;
//  - fills in this server's cluster options (the workers are its peers; its cluster and
//    exchange listeners bind 127.0.0.1 whatever `host` says).
// LocalCluster then runs the workers: each with its own directory (<dir>/node-K: its log,
// DuckDB's temp files, its instrumentation file when this server records instrumentation), an
// in-memory database, a random administrator password nobody needs
// (nodes sign in to each other with their certificates), the shared secret key in its
// environment (never on a command line), and its stdin on a pipe this server holds: when this
// server exits, crashes or is killed, the pipe closes and every worker stops at once
// (stop_on_stdin_close, without a graceful drain). On Windows the workers are also in a job
// object that is closed with this process.
//
// SQL (unrestricted administrators): hardcharger_local_cluster() lists the nodes and their
// processes; hardcharger_local_cluster_stop('node-2'[, 'kill']) and
// hardcharger_local_cluster_start('node-2') take a worker out and bring it back;
// hardcharger_local_cluster_sample(1) writes TPC-H at that scale factor as a DuckLake in
// <dir>/samples/tpch_sf<scale> and attaches it read-only on every node as tpch_sf<scale>.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "config.hpp"

namespace hardcharger {

struct Runtime;

inline constexpr int64_t kLocalClusterMaxNodes = 8;

struct LocalClusterWorker {
  std::string name;          // node-2, node-3, ...
  int64_t client_port = 0;   // 127.0.0.1
  int64_t cluster_port = 0;  // 127.0.0.1
  int64_t exchange_port = 0;  // 127.0.0.1, unused for object_store
  std::filesystem::path directory;
  std::string temp_directory;  // DuckDB spill path, empty to disable spilling
  std::string cert;
  std::string key;
};

struct LocalClusterPlan {
  int64_t nodes = 0;
  std::filesystem::path directory;
  std::filesystem::path pki;
  std::string cluster_id;
  std::string ca_cert;
  std::string coordinator_name = "node-1";
  int64_t coordinator_cluster_port = 0;
  std::vector<LocalClusterWorker> workers;
  int64_t threads_per_node = 1;
  int64_t memory_per_node_bytes = 0;
  std::string executable;  // this program, which the workers run
  // Settings the workers take from this server (cluster_* tuning, as flags).
  std::vector<std::string> forwarded_flags;
  std::vector<std::string> duckdb_environment;
  std::vector<std::string> option_variables;  // HARDCHARGER_<option> names the workers don't inherit
  std::string secret_key;  // the key every node shares (in the workers' environment)
  std::string store_uri;   // a PostgreSQL access-control store every node shares; empty: none
  // This server's enable_instrumentation: every worker records its statements too (in a DuckDB
  // file of its own, <dir>/node-K/hardcharger_instrumentation.db), so the query timeline and
  // profiles have every node's timings, as on a cluster whose nodes are configured alike.
  bool instrumentation = false;
  std::shared_ptr<void> lock;  // the directory's lock, held while this process lives
};

// Fills in loaded.config's cluster options for a local cluster of loaded.config.local_cluster
// nodes (above). Throws std::invalid_argument for a configuration that can't have one.
void PrepareLocalCluster(Loaded& loaded);

// The ATTACH statements for the finished sample lakes under `directory` (one per line,
// each ending in ';'): what every node runs at its start.
std::string LocalClusterSampleAttachSql(const std::filesystem::path& directory);

struct LocalClusterNodeState {
  std::string name;
  std::string role;   // coordinator | worker
  std::string state;  // running | stopping | stopped | exited
  int64_t pid = 0;
  int64_t client_port = 0;
  int64_t cluster_port = 0;
  int64_t restarts = 0;
  std::optional<int64_t> exit_code;  // how it last ended
  std::optional<std::chrono::system_clock::time_point> started_at;
  std::string log_file;
};

struct LocalClusterSampleTable {
  std::string table;
  int64_t rows = 0;
  int64_t files = 0;
};

class LocalCluster {
 public:
  explicit LocalCluster(std::shared_ptr<const LocalClusterPlan> plan);
  ~LocalCluster();  // stops every worker
  LocalCluster(const LocalCluster&) = delete;
  LocalCluster& operator=(const LocalCluster&) = delete;

  void StartAll();
  // Stops every worker and waits for them (at most `wait`, then kills what is left).
  void StopAll(std::chrono::milliseconds wait = std::chrono::seconds(10));

  std::vector<LocalClusterNodeState> Nodes() const;
  // `kill`: at once, as a crash would (SIGKILL / TerminateProcess); else the worker stops
  // itself promptly (its stdin pipe is closed). Throws std::invalid_argument for a name that
  // is not a worker.
  LocalClusterNodeState Stop(const std::string& name, bool kill);
  LocalClusterNodeState Start(const std::string& name);

  // Writes the TPC-H sample lake for `scale` (0.01, 0.1, 1 or 10) unless it exists, and
  // attaches it read-only on every live node. Throws std::invalid_argument / runtime_error.
  std::vector<LocalClusterSampleTable> CreateSample(Runtime& runtime, const std::string& scale);

  const LocalClusterPlan& plan() const { return *plan_; }

 private:
  struct Process;
  void Spawn(Process& process);           // mutex_ held
  void Reap();                            // mutex_ held
  LocalClusterNodeState StateOf(const Process& process) const;  // mutex_ held
  void Watch();

  std::shared_ptr<const LocalClusterPlan> plan_;
  mutable std::mutex mutex_;
  std::vector<std::unique_ptr<Process>> processes_;
  std::mutex sample_mutex_;  // one sample build at a time
  std::chrono::system_clock::time_point started_at_;
  bool stopping_ = false;
  std::thread watcher_;
#ifdef _WIN32
  void* job_ = nullptr;  // HANDLE
#endif
};

}  // namespace hardcharger
