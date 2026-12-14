// Stage sessions of the push-based exchange, and the node's exchange service (network + exchange node).
//
// A stage session is a session the server opens on a node for one statement's stage, never one a user opens:
// the coordinator mints a token for the user who asked (a stage runs as that user, under their privileges) that
// carries the claim kExchangeStageClaim: the statement, the participating nodes and their exchange endpoints, the
// statement's secret (the per-frame credentials derive from it), the exchange's partitioning and the stage's role
// (produce or consume), signed with the cluster's secret key over the principal's name. A session opened with it
// registers the statement with the exchange network and node, and is marked (exchange_operators.hpp) as allowed
// to use that statement's exchange; no other session is.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <set>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <atomic>
#include <condition_variable>
#include <thread>

#include <boost/json.hpp>

#include "duckdb_v2.hpp"
#include "exchange_net.hpp"
#include "exchange_object.hpp"
#include "plan_stages.hpp"
#include "chargewire/backend.hpp"

namespace arrow {
class RecordBatch;
}

namespace hardcharger {

struct Runtime;
class Session;

constexpr const char* kExchangeStageClaim = "hardcharger_exchange_stage";

// What PlanClaims gives: the claim of each stage's sessions, by stage id.
struct PlanClaims {
  std::string statement;  // what hardcharger_exchange_scan('<statement>', <number>) names
  std::map<int, boost::json::object> claims;
  // The claim of a session that lets go of the statement's stages on the node it opens on: what still reads
  // or sends there fails with `why` ("": the statement is over).
  std::function<boost::json::object(const std::string& why)> end;
  // Through object storage (cluster_exchange_mode object_store, or auto with a node this one can't reach): the
  // statement's prefix in cluster_exchange_location, and how many tasks feed each exchange (by its number). The
  // node that runs the statement writes an exchange's manifest once every task of its feeding stage succeeded
  // (WriteManifest), and removes the prefix when the statement ends. Empty prefix: direct mode.
  std::shared_ptr<exchange::ObjectStore> store;
  std::string prefix;
  std::map<uint32_t, uint32_t> tasks;
};

class ExchangeService {
 public:
  ExchangeService(Runtime& runtime, exchange::NetworkOptions options);
  ~ExchangeService();
  void Start();
  // Only the thread that keeps the leases (stages here, and the sessions other nodes opened here): a node
  // that opens no exchange port (object_store mode) still ends what a lost node left on it.
  void StartReaper();
  void Stop();
  exchange::ExchangeNetwork& network() { return *network_; }
  exchange::ExchangeNode* node();

  // Makes the database's exchange node, operators and gate (once; every session calls it, so the gate refuses
  // the same way before and after the first stage ran).
  void Attach(duckdb_v2_connection_handle connection);
  // For a session whose principal carries the stage claim: verifies it, registers the statement, marks the
  // connection. Returns what keeps the stage registered (nullptr for any other session). Throws when the claim
  // does not verify.
  std::shared_ptr<void> OpenStage(const chargewire::Principal& principal, duckdb_v2_connection_handle connection,
                                  const std::string& session_id);

  // The signed claim value (coordinator side).
  boost::json::object SignStage(const std::string& principal_name, const std::string& payload) const;
  // The same for a stage of placed plan `statement`: a spec longer than kInlineStageSpecBytes is not put in
  // the claim (a claim travels in a request's headers, which a wide plan's column lists would overflow): it is
  // posted here, and the claim carries its keyed hash and this node's name; the node that opens the stage asks
  // for it by that hash (hardcharger_exchange_stage_spec) and checks it. Withdrawn by WithdrawSpecs.
  static constexpr size_t kInlineStageSpecBytes = 4096;
  boost::json::object SignOrPostStage(const std::string& principal_name, const std::string& statement, const std::string& payload);
  void WithdrawSpecs(const std::string& statement);
  uint64_t specs_posted() const { return specs_posted_.load(); }
  // hardcharger_exchange_stage_spec(hash): a posted spec, for a node of the cluster (`node_caller`) only.
  std::string PostedSpec(const std::string& hash, bool node_caller);

  // Coordinator side of a placed plan: the claims of its stages that read or feed an exchange, for sessions of
  // `principal_name` on `nodes` (this node among them), under `statement` (PlanStatementFor: an id no other
  // statement has, which the plan's SQL names its exchanges by). Throws when a node does not say where its
  // exchange connections are.
  // PlanStatementFor: the id for a statement planned over `nodes`, or "" when rows can't go between them: in
  // direct mode a node without an exchange endpoint; in object_store mode, or auto with a node that has no
  // endpoint or that this node can't reach, no cluster_exchange_location (an id for which IsObjectPlanStatement
  // holds, otherwise: its stages exchange rows through the location). A statement with no id only ever sends rows
  // to the node that asked.
  std::string PlanStatementFor(const std::vector<std::string>& nodes);
  static bool IsObjectPlanStatement(const std::string& statement);
  PlanClaims SignPlan(const std::string& principal_name, const std::string& statement, const std::vector<std::string>& nodes,
                      const std::vector<PlanStage>& stages);
  // The nodes' exchange endpoints (host:port; "" for a node that has none), in `nodes`' order. Asked of a node
  // once per start of it.
  std::vector<std::string> Endpoints(const std::vector<std::string>& nodes);
  // The claim a stage's sessions are opened with, kept under the stage's label while its statement runs: what
  // hardcharger_cluster_fragments mints its token with when it runs that stage (the claim is never in SQL).
  // Only the session whose statement it is gets it (by its principal's name and its session id).
  void OfferClaim(const std::string& label, const std::string& principal_name, const std::string& session_id,
                  boost::json::object claim);
  std::optional<boost::json::object> ClaimOf(const std::string& label, const std::string& principal_name,
                                             const std::string& session_id);
  void WithdrawClaims(const std::vector<std::string>& labels);

  // A stage's lease: a stage none of whose sessions is open, and one of whose roles never
  // ran, is let go this long after its last session closed (its coordinator died, or gave
  // up on the statement, before it opened the other role here). Twice
  // cluster_node_timeout_seconds: a coordinator opens a statement's roles together.
  std::chrono::milliseconds lease() const;
  // How many statements have stages registered here, and how many were let go by the lease.
  size_t stage_count();
  uint64_t released_by_lease() const { return released_by_lease_.load(); }
  // Lets go of stages past their lease now (the reaper does it every second).
  void ReleaseExpired();
  // Ends the sessions here that another node opened (their token's kCoordinatorClaim) once that node has not
  // been a live member, as the same process, for half the lease: a fragment whose reader died before it
  // asked for the rows would otherwise sit with a full buffer until its idle timeout (the reaper, every
  // second). How many it ended so far.
  void EndSessionsOfLostCoordinators();
  uint64_t sessions_ended_by_lease() const { return sessions_ended_by_lease_.load(); }
  // The object store of cluster_exchange_location (null when none is configured). Made with the database's own
  // secrets on the first session; the location is guarded from SQL from then on, and swept every hour.
  std::shared_ptr<exchange::ObjectStore> object_store();
  // cluster_exchange_mode auto: the first of `nodes` whose exchange endpoint this node can't open a TCP connection
  // to within a second ("" when every one answers). Results are kept for a minute.
  std::string ProbeReach(const std::vector<std::string>& nodes, const std::vector<std::string>& endpoints);

 private:
  struct Stage {
    std::string principal;
    std::set<std::string> expected, ended;
    std::set<std::string> opened;  // a placed plan's roles that have (had) a session here
    int open = 0;
    std::vector<exchange::ExchangeKey> keys;
    std::chrono::steady_clock::time_point idle_since;  // when `open` last fell to 0
    std::string coordinator;
    std::optional<std::chrono::steady_clock::time_point> coordinator_gone_since;
    // A placed plan's stages: its consumers may start long after its producers ended (the result reads its
    // inputs in its own order), so idleness alone does not end it while its coordinator lives.
    bool plan = false;
    std::string secret;  // a placed plan's statement secret (its sessions through object storage check it)
  };
  void CloseStage(const std::string& statement, const std::string& role);
  void Release(const std::string& statement, const std::vector<exchange::ExchangeKey>& keys);

  Runtime& runtime_;
  std::unique_ptr<exchange::ExchangeNetwork> network_;
  std::once_flag attached_;
  void* database_ = nullptr;  // duckdb::DatabaseInstance*
  std::unique_ptr<exchange::ExchangeNode> node_;
  std::mutex mutex_;
  std::map<std::string, Stage> stages_;
  // The sink filters (SinkFilterId) kept here for each statement: let go with its stages.
  std::map<std::string, std::set<std::string>> filter_ids_;
  // Statements whose stages the lease let go, and when: a role that comes later is refused
  // (its other half is gone), not registered as a new stage that would wait for nothing.
  std::map<std::string, std::chrono::steady_clock::time_point> expired_;
  std::atomic<uint64_t> released_by_lease_{0};
  // Coordinators ("node/instance") the sessions here name that were seen gone, and since when (reaper only).
  std::map<std::string, std::chrono::steady_clock::time_point> lost_coordinators_;
  std::atomic<uint64_t> sessions_ended_by_lease_{0};
  std::mutex reaper_mutex_;
  std::condition_variable reaper_wake_;
  bool reaper_stop_ = false;
  std::thread reaper_;
  // object_store mode
  std::shared_ptr<exchange::ObjectStore> store_;
  std::string store_error_;
  std::thread sweeper_;
  std::mutex sweeper_mutex_;
  std::condition_variable sweeper_wake_;
  bool stopping_ = false;
  std::map<std::string, std::pair<std::chrono::steady_clock::time_point, bool>> reach_;  // endpoint -> (when, ok)
  std::map<std::string, std::pair<std::string, std::string>> endpoints_;  // node -> (its instance, its endpoint)
  bool asking_endpoints_ = false;  // one statement asks the nodes for them at a time (Endpoints)
  std::condition_variable endpoints_asked_;
  std::map<std::string, std::pair<std::string, boost::json::object>> offered_;  // stage label -> (principal, claim)
  struct Posted {
    std::string statement, payload;
    std::chrono::steady_clock::time_point at;
  };
  std::map<std::string, Posted> posted_;  // stage specs too long for a claim, by keyed hash
  std::atomic<uint64_t> specs_posted_{0};
  // The spec a claim names, from here or from the coordinator that posted it, checked against its hash.
  std::string SpecOf(const boost::json::object& claim, const std::string& principal_name);
};

// hardcharger_cluster_exchange_run(producer, keys, consumer): runs `producer` on every live node,
// (object_store mode: as one task per live node, `{task}` and `{tasks}` in it replaced by the task's number and the
// count; a failed task runs again on another node as a new attempt, and so does a failed consumer), pushes its rows
// hash-partitioned on `keys` (comma-separated column names) over the exchange network, and runs `consumer` on
// every node over the rows it received ({exchange} in it names them). The rows: each node's consumer rows, with
// the node's name first. A diagnostic of the transport until the planner builds stages itself.
std::shared_ptr<arrow::RecordBatch> ClusterExchangeRunTable(Runtime& runtime, const Session& caller,
                                                            const std::string& producer, const std::string& keys,
                                                            const std::string& consumer);
// hardcharger_cluster_exchange_endpoint(): this node's name and exchange endpoint (host:port).
std::shared_ptr<arrow::RecordBatch> ClusterExchangeEndpointTable(Runtime& runtime);
// hardcharger_exchange_stage_spec(hash): the stage spec a coordinator posted (ExchangeService::SignOrPostStage),
// for another node's stage session; refused to anyone but a node of the cluster.
std::shared_ptr<arrow::RecordBatch> ExchangeStageSpecTable(Runtime& runtime, const Session& caller, const std::string& hash);

}  // namespace hardcharger
