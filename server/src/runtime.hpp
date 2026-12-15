// What every session of one server shares: its configuration, its identity,
// the session table, the statement queue, metrics, and the settings an admin can change
// while it runs (SET GLOBAL hardcharger.*).
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <memory>
#include <optional>
#include <string>

#include "chargewire/backend.hpp"

#include "admission.hpp"
#include "cluster_memory.hpp"
#include "cluster_stages.hpp"
#include "config.hpp"
#include "instance_info.hpp"
#include "logging.hpp"
#include "metrics.hpp"
#include "sessions.hpp"
#include "write_orphans.hpp"

namespace chargewire {
class Server;
}

namespace hardcharger {

class CatalogLog;
class ClusterRegistry;
class LocalCluster;
class ExchangeService;
class HealthChecker;
class Instrumentation;
class LoginGuard;

// What the instrumentation writer has done, for hardcharger_server_info() and /metrics.
struct InstrumentationStats {
  std::atomic<uint64_t> written{0};  // events written to the tables
  std::atomic<uint64_t> dropped{0};  // events never written: the queue was full, or left at the drain deadline
  std::atomic<uint64_t> failed{0};   // events whose write failed (logged)
  std::atomic<int64_t> queued{0};    // events waiting now
};

struct Runtime {
  Runtime(const Config& config, std::string instance_id)
      : config(config),
        instance_id(std::move(instance_id)),
        sessions(config.max_sessions),
        query_timeout_seconds(config.query_timeout_seconds),
        distribution_admission_timeout(config.cluster_distribution_admission_timeout),
        idle_in_transaction_session_timeout(config.idle_in_transaction_session_timeout),
        query_log_level(ParseLogLevel(config.query_log_level)),
        auth_log_level(ParseLogLevel(config.auth_log_level)),
        session_log_level(ParseLogLevel(config.session_log_level)),
        graceful_shutdown(config.graceful_shutdown),
        shutdown_grace_period_seconds(config.shutdown_grace_period_seconds),
        capture_query_profile(config.capture_query_profile == "detailed"   ? 2
                              : config.capture_query_profile == "standard" ? 1
                                                                           : 0),
        started_at(std::chrono::system_clock::now()) {
    admission.SetLimit(config.max_concurrent_statements);
    admission.SetMaxQueued(config.max_queued_statements);  // -1: 8 x the limit, as it changes
    admission.SetDefaultMaxQueueWaitSeconds(EffectiveMaxQueueWait(config.max_queue_wait));
  }

  const Config& config;
  std::map<std::string, std::string> duckdb_startup;  // effective settings after init SQL, before clients
  const std::string instance_id;  // a UUID, new for every process

  SessionRegistry sessions;
  AdmissionController admission;
  Metrics metrics;
  HealthChecker* health = nullptr;  // set once the backend has started it
  Instrumentation* instrumentation = nullptr;  // set while instrumentation runs
  InstrumentationStats instrumentation_stats;  // kept after it stops
  CatalogLog* catalog_log = nullptr;           // set while catalog logging runs
  // The Chargewire server, for the SQL functions that see and cancel its sessions (set before
  // it starts; null in a process that serves nothing).
  chargewire::Server* server = nullptr;
  // The cluster port's server (main.cc), on which the cluster's other nodes connect; null
  // when this server is in no cluster. Its sessions are sessions like any other.
  chargewire::Server* cluster_server = nullptr;
  ClusterRegistry* cluster = nullptr;  // set while the node is a cluster member
  // The workers this server started for --local-cluster (local_cluster.hpp); null otherwise.
  LocalCluster* local_cluster = nullptr;
  // The engine's DuckDB instance, for the server's own connections (set by the backend).
  duckdb_v2_instance_handle engine_instance = nullptr;
  // The exchange network and node (exchange_stage.hpp); null outside a cluster.
  ExchangeService* exchange = nullptr;
  // Whether statements run across the nodes (SET GLOBAL hardcharger.distribution): 0 off,
  // 1 auto (when the planner can), 2 force (fail what it can't).
  std::atomic<int> distribution{1};
  std::atomic<int64_t> exchange_bloom_max_bytes{kDefaultBloomMaxBytes};
  // An access token for `principal` that any node of the cluster accepts, so a fragment
  // runs on another node as the user who asked (main.cc sets it; null outside a cluster).
  std::function<std::string(const chargewire::Principal&)> mint_token;
  // The staged results of distributed statements this node asked for (cluster_stages.hpp):
  // what hardcharger_cluster_stage() serves to the fragments that read them.
  ClusterStages stages;
  // How this node's memory limit is divided between the engine, the stages and the
  // batches between nodes (cluster_memory.hpp; the backend decides it when it opens the
  // instance, all zero outside a cluster), and the budget of the last.
  NodeMemory node_memory;
  StreamMemory stream_memory;
  std::function<void(const std::string&)> set_cluster_spill_directory;  // backend-owned path protection
  // The limits on failed password sign-ins (login_guard.hpp), for the SQL functions that
  // list and clear them; null in a process that serves nothing.
  std::shared_ptr<LoginGuard> login_guard;
  // The access-control store's versions for hardcharger_server_info(): its format, its data
  // version (read now; nullopt when the store doesn't answer) and the data version of the
  // grants this server enforces. Unset without a store (main.cc sets it).
  struct RbacVersions {
    std::string schema_version;
    std::optional<int64_t> data_version;
    int64_t loaded_data_version = 0;
  };
  std::function<RbacVersions()> rbac_versions;
  // What this instance is and runs on, collected at startup (the backend fills it).
  InstanceInfo instance_info;

  // Live-adjustable with SET GLOBAL.
  std::atomic<int64_t> query_timeout_seconds;
  std::atomic<int64_t> distribution_admission_timeout;
  std::atomic<int64_t> idle_in_transaction_session_timeout;  // seconds; 0 = never
  std::atomic<LogLevel> query_log_level;
  const LogLevel auth_log_level;
  const LogLevel session_log_level;
  std::atomic<bool> graceful_shutdown;
  std::atomic<int64_t> shutdown_grace_period_seconds;
  std::atomic<bool> draining = false;
  // 0 off, 1 standard, 2 detailed (SET GLOBAL hardcharger.capture_query_profile).
  std::atomic<int> capture_query_profile;
  std::string scratch_dir;  // the server's private directory (query profiles)
  WriteSweepCatalogs write_sweep_catalogs;
  // The write claims (engine.cc WriteClaim) this node's sessions were opened with: each one
  // opens one session only (by its id, kept until it expires).
  std::mutex write_claims_mutex;
  std::map<std::string, int64_t> write_claims_used;
  // Where new sessions start (default_catalog / default_schema, or the init SQL's final
  // USE, or the database's own catalog and schema): set once by the backend at startup.
  std::string default_catalog;
  std::string default_schema;

  const std::chrono::system_clock::time_point started_at;
};

}  // namespace hardcharger
