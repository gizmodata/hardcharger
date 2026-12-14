// A cluster: several Hardcharger servers (nodes) that act as one. This is the membership
// half: each node records itself and reads the others, so every node knows the cluster's
// nodes, their versions, roles and health, and a node can be found by its peers. The
// node-to-node listener (the cluster port, main.cc) is a Chargewire server of its own on
// which only the cluster's nodes may connect: with node certificates chained to the cluster
// CA (ClusterAuthenticator signs them in), or, for development, a plaintext port on the
// shared secret key (cluster_insecure_peers).
//
// Where membership lives:
//  - a PostgreSQL store (rbac_store_uri): a members table every node heartbeats into and
//    reads back, reached through a private in-process DuckDB instance (as the
//    access-control store is), so no client session sees the connection string;
//  - or, without one, the static list cluster_peers: the node asks each peer for its own
//    row over the cluster port (SELECT * FROM hardcharger_cluster_members() WHERE this_node);
//  - a node with neither sees only itself (and says so at startup).
// Both can be on at once; rows are told apart by instance_id.
//
// Nothing here runs a query on another node yet: distributed statements build on this.
#pragma once

#include "internal_sql.hpp"
#include "cluster_admission.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <map>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <arrow/table.h>

#include "chargewire/backend.hpp"

namespace chargewire::client {
class Client;
class ResultReader;
struct TlsOptions;
}

namespace hardcharger {

struct Runtime;
struct HttpResponse;

struct AdmissionUnsupported : std::runtime_error { using std::runtime_error::runtime_error; };

// One node as the cluster sees it.
struct ClusterMember {
  std::string cluster_id;
  std::string instance_id;  // the process (a new UUID per start); empty for a peer that doesn't answer
  std::string node_name;    // the stable name (cluster_node_name)
  std::string url;          // its cluster port, as peers reach it
  std::string client_url;   // its client port's base URL, as clients reach it (cluster_client_url); empty: not for clients
  std::string role;         // coordinator | worker | both
  std::string state;        // joining | ready | draining | gone | unreachable
  std::string source;       // self | store | peer
  std::string hardcharger_version;
  std::string duckdb_version;
  std::string hostname;
  std::optional<std::chrono::system_clock::time_point> started_at;
  std::optional<std::chrono::system_clock::time_point> heartbeat_at;
  std::optional<double> heartbeat_age_seconds;  // from the store's clock, or since this node heard from it
  std::optional<int32_t> threads;
  std::optional<int64_t> memory_limit_bytes;
  std::optional<int32_t> fragment_slots;
  std::optional<int32_t> running_fragments;
  std::string error;  // why a peer is unreachable, or the store's last complaint about it
};

// The cluster port's member endpoint: a node's own row as JSON, which a peer's poll reads. It is
// answered on an I/O thread, so a poll never waits behind the statements that fill the node's
// engine threads (a node whose stage parts took them all looked dead to its peers, which then
// ended its sessions: TPC-DS q58 on a 4-CPU runner). Served on a TLS cluster port only, behind its
// node certificates. Explicitly insecure development peers use a separate signed control request.
// A peer without either endpoint (404 on its listener) is polled over SQL.
inline constexpr const char* kMemberPath = "/hardcharger/cluster/v1/member";
// The cluster port's engine threads: max(128, 16 per core). Its statements are mostly stage parts
// waiting on other nodes' rows, a thread each and no CPU while they wait.
int ClusterPortEngineThreads();
std::string MemberJson(const ClusterMember& member);
// Throws std::runtime_error when `json` is not a member row.
ClusterMember MemberFromJson(const boost::json::value& json);
// What becomes of a session this node let go of on a node that was not answering (nothing
// was sent to end it there), from the node's row as this node has it now (null: the node is
// in the membership no more) and how long ago the session was let go of.
enum class AbandonedSession {
  kForget,  // the node left the membership, or recorded itself as gone: its sessions went with it
  kWait,    // not heard from since
  kEnd,     // heard from since: the node is asked to end the session
};
AbandonedSession WhatOfAbandonedSession(const ClusterMember* member, std::chrono::duration<double> since_let_go);

// The node identity a node certificate carries as its SAN URI: hardcharger://<cluster_id>/<node_name>.
std::string NodeIdentityUri(std::string_view cluster_id, std::string_view node_name);
// The (cluster_id, node_name) of such a URI; nullopt for anything else.
std::optional<std::pair<std::string, std::string>> ParseNodeIdentityUri(std::string_view uri);
// Whether `identity` is a node identity at all (any cluster): such a certificate signs in
// on the cluster port only, never on the client port.
bool IsNodeIdentity(std::string_view identity);

// The bytes a DuckDB memory_limit means ("8GB", "512MiB", "75%" of `total_memory_bytes`);
// nullopt when it can't be read. Exposed for the unit tests.
std::optional<int64_t> MemoryLimitBytes(std::string_view limit, int64_t total_memory_bytes);

struct ClusterOptions {
  std::string cluster_id;
  std::string node_name;
  std::string advertise_url;
  std::string client_url;  // cluster_client_url; empty: this node's shares go through the coordinator
  std::string role = "both";
  std::chrono::seconds heartbeat{2};
  // A PostgreSQL connection string (the access-control store's), or empty: no store.
  std::string store_uri;
  std::chrono::milliseconds store_timeout{10000};
  std::vector<std::string> peers;  // the other nodes' cluster URLs
  // How this node reaches a peer: node certificates over TLS, or (insecure) a token it
  // mints with the shared key.
  bool tls = true;
  std::string ca_cert;
  std::string cert;
  std::string key;
  // cluster_crl_file: a peer whose certificate it revokes is refused, and is no live member.
  std::string crl_file;
  // cluster_identity_source subject_cn: a node certificate names its node in its CN, not in a
  // hardcharger://<cluster_id>/<node> URI.
  bool identity_is_cn = false;
  std::function<std::string()> mint_token;  // insecure mode: an access token for a peer
  // With node certificates: a token for the member endpoint's poll (kMemberPath), bound to this
  // node's certificate (a peer takes it only on a connection that shows that certificate).
  std::function<std::string(const std::string& thumbprint)> mint_member_token;
  std::string secret_key;  // the cluster's shared key: encrypts the objects log's statements
  std::chrono::milliseconds peer_timeout{3000};
  // How long a node may not answer on its cluster port before what waits for its rows
  // gives it up (cluster_node_timeout_seconds).
  std::chrono::seconds node_timeout{30};
  // What the node records about itself.
  std::string hardcharger_version;
  std::string duckdb_version;
  std::string hostname;
  int32_t threads = 0;
  std::optional<int64_t> memory_limit_bytes;
  // What the engine runs with now (its threads and memory_limit, after the init SQL and any
  // later SET GLOBAL): read at each report when set, else the two values above.
  std::function<std::optional<std::pair<int32_t, int64_t>>()> resources;
};

// One record of the cluster objects log (cluster_objects.hpp): a statement one node ran
// that every node runs too.
struct ClusterObjectRecord {
  int64_t seq = 0;
  std::string kind;
  std::string name;
  std::string created_by;
  std::string origin_node;
  std::string origin_instance;
  std::chrono::system_clock::time_point created_at;
  bool applied = false;  // on this node (its own records count as applied)
  std::string error;     // why this node could not apply it, if it couldn't
};

// One node's answer as a stream (ClusterRegistry::AskAsStreams): its rows as it sends
// them. `hold` keeps the node's session, and the link it runs on, until it is dropped:
// drop the reader first, then the hold.
using NodeProgress = std::function<void(const std::string&, const boost::json::object&)>;

struct NodeStream {
  std::string node_name;
  std::string url;
  std::string error;  // why there is no reader
  std::shared_ptr<chargewire::client::ResultReader> reader;  // null: no rows, or an error
  std::shared_ptr<void> hold;
  // Set to true by a reader that no longer wants the rows: a thread waiting for more of
  // them then stops waiting within a second or two (any thread may set it).
  std::shared_ptr<std::atomic<bool>> abandon;
  std::string retried_on;  // the node that ran this node's share after it failed
  std::string sql, retry_original_sql;  // redacted dispatched SQL, including a replaced attempt
  boost::json::array parameters, retry_original_parameters;
  std::string statement_id;  // dispatched worker statement for instrumentation lookup
};

// A statement one node runs and keeps for a client to read there (ClusterRegistry::HoldAs):
// the node serves its result at its client port under the asking node's ids. `hold` keeps
// the node's session, and so the result, until dropped (ClusterRegistry::ReleaseLater).
struct HeldStatement {
  std::string node_name;
  std::string url;         // the node's cluster port
  std::string client_url;  // where the client reads it (the node's client port)
  std::string statement_id;  // on the node
  std::string error;       // why it is not held
  std::shared_ptr<void> hold;
  std::string sql;  // redacted SQL actually submitted
  boost::json::array parameters;
  std::shared_ptr<void> progress;  // stop and join before releasing the owning execution/session
};

// One node's answer to a statement run on every node (ClusterRegistry::Ask).
struct NodeAnswer {
  std::string node_name;
  std::string url;
  std::shared_ptr<arrow::Table> table;  // the rows (a statement with none: an empty table)
  std::string error;                    // why there is no table
  double duration_ms = 0;               // the call, connect to last row
  std::string retried_on;               // the node that ran this node's share after it failed
  std::optional<int64_t> rows_affected; // a statement without rows: what it changed, when the node said
  std::string sql;  // redacted SQL actually dispatched
  boost::json::array parameters;
  std::string statement_id;
  bool stopped_siblings = false;  // the failure that cancelled the other parts of this stage
};

// The answer, stream or held statement of one node, named by its node and URL, the rest empty (field by field:
// positional braces would leave the later fields to -Wmissing-field-initializers).
inline NodeAnswer NamedAnswer(std::string node_name, std::string url, std::string error = {}) {
  NodeAnswer answer;
  answer.node_name = std::move(node_name);
  answer.url = std::move(url);
  answer.error = std::move(error);
  return answer;
}
inline NodeStream NamedStream(std::string node_name, std::string url) {
  NodeStream stream;
  stream.node_name = std::move(node_name);
  stream.url = std::move(url);
  return stream;
}
inline HeldStatement NamedHeld(std::string node_name, std::string url, std::string client_url) {
  HeldStatement held;
  held.node_name = std::move(node_name);
  held.url = std::move(url);
  held.client_url = std::move(client_url);
  return held;
}

// A statement started on one node by ClusterRegistry::StartAs, on a thread of its own: the
// caller waits for it as long as it likes, and cancels it when something else won.
class RemoteRun {
 public:
  ~RemoteRun();
  // Whether it ended (rows or an error) within `timeout`.
  bool WaitFor(std::chrono::milliseconds timeout);
  bool done() const;
  // Asks the node to stop the statement; the run ends with an error soon after.
  void Cancel();
  // Once done: its rows, or why there are none.
  const NodeAnswer& answer() const { return answer_; }

 private:
  friend class ClusterRegistry;
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::shared_ptr<void> lease_;  // the node's session while it runs
  std::function<void()> cancel_;
  NodeAnswer answer_;
  bool done_ = false;
  bool cancelled_ = false;
  std::thread thread_;
};

class ClusterRegistry {
 public:
  // This node's row as the member endpoint answers it (MemberJson).
  std::string SelfMemberJson() const;
  int AdmissionRequest(const std::string& owner, std::string_view path, AdmissionBlock* blocked = nullptr);
  // A fresh attempt's grants, released when the last owner goes away.
  std::shared_ptr<void> Admit(const std::string& attempt, const std::map<std::string, int>& parts, std::stop_token stop,
                              GatherRecovery* recovery = nullptr, AdmissionWait* wait = nullptr);
  std::optional<std::string> ExchangeAddress(const std::string& node, const std::string& url);
  std::string StageSpec(const std::string& coordinator, const std::string& hash, uint64_t max_bytes);
  std::shared_ptr<void> PinAuxiliarySlot();
  std::shared_ptr<void> PinForwardedSession(const chargewire::Principal& principal, std::stop_token& cancellation);
  ClusterRegistry(Runtime& runtime, ClusterOptions options);
  ~ClusterRegistry();
  ClusterRegistry(const ClusterRegistry&) = delete;
  ClusterRegistry& operator=(const ClusterRegistry&) = delete;

  // Opens the store (if any), records this node, and starts the heartbeats. Throws when
  // the store can't be opened: a node that can't join is not a node.
  void Start();
  // Records this node as gone and stops the heartbeats. Safe to call twice.
  void Stop();

  // Every node this one knows of, itself first.
  std::vector<ClusterMember> Members() const;
  // Whether a member has been heard from within the last five heartbeats and takes work
  // (its row says ready or joining; a draining node refuses new sessions).
  bool Alive(const ClusterMember& member) const;
  // This node's index among the live nodes (itself included), by node name, and their count.
  std::pair<int64_t, int64_t> RankAmongLive() const;

  // Runs `sql` on every live node (this one too, over its own cluster port, when
  // `include_self`), as this node signs in there (the administrator), at once, and
  // returns each node's rows or its error. Takes at most the peer timeout, roughly.
  // `timeout`: how long each node gets (0: twice the peer timeout, a few seconds).
  std::vector<NodeAnswer> Ask(const std::string& sql, bool include_self,
                              std::chrono::milliseconds timeout = std::chrono::milliseconds(0));
  // The same, of one live node by name (its answer's error says when it is not one).
  NodeAnswer AskNode(const std::string& node, const std::string& sql,
                     std::chrono::milliseconds timeout = std::chrono::milliseconds(0));
  // The same, as whoever `token` names (a fragment runs as the user who asked): a connection
  // of its own per node, closed after.
  // `started`, when given, sees the nodes about to be asked, before any is. With `nodes`,
  // exactly those (by name; one that is not live fails with an error in its answer).
  // `partitions`: the result streams asked of each node (1: one; more for a bulk pull,
  // which the client then reads in parallel). `timeout_ms` bounds statement execution.
  // Control commands disable `fragment_setup`: they need no DuckDB query-worker tuning.
  // Parts of a named feeding stage share cancellation. Independent requests do not.
  std::vector<NodeAnswer> AskAs(const std::string& token, const InternalStatement& query, bool include_self,
                                const std::function<void(const std::vector<NodeAnswer>&)>& started = nullptr,
                                const std::vector<std::string>& nodes = {}, int partitions = 1, NodeProgress progress = {},
                                int64_t timeout_ms = 0, bool fragment_setup = true, const std::string& stage = {});
  // Starts `query` as `token` on `node` (a session with distribution off and `setup` run
  // first) and returns at once: what a race against the distributed plan runs on this node.
  // With `max_answer_bytes` above 0, a run whose rows come to more than that ends with an
  // error instead of holding them (the answer is read whole before the run is done).
  std::shared_ptr<RemoteRun> StartAs(const std::string& token, const InternalStatement& query, const std::string& node,
                                     const std::string& setup, int64_t max_answer_bytes = 0);
  // Takes a run StartAs started and nobody needs any more: cancels it and waits for it to
  // end on the registry's own thread (joined at Stop()), never the caller's. A run let go
  // while the registry stops is cancelled and joined here.
  void DropRun(std::shared_ptr<RemoteRun> run);
  // The same on exactly `nodes` (empty: every live node, this one included), each node's
  // rows as a stream the caller reads at its own pace (the statement is started on every
  // node at once, before this returns).
  std::vector<NodeStream> AskAsStreams(const std::string& token, const InternalStatement& query,
                                       const std::vector<std::string>& nodes, int partitions = 1, NodeProgress progress = {},
                                       const std::string& stage = {}, const std::vector<std::string>& unavailable = {});
  // One more statement on the session a stream of AskAsStreams ran on (its `hold`), once
  // that stream was read to its end: the first batch of its answer (null: no rows).
  // Throws chargewire::client::Error as the node answers it.
  std::shared_ptr<arrow::RecordBatch> AskOnStream(const NodeStream& stream, const InternalStatement& query);

  // Runs `sql` as `token` on each of `nodes` (live, with a client URL), kept there unread
  // under the ids `serve_as_prefix`/<partition> names (Chargewire-Serve-As; the partition
  // is `first_partition` for the first node, counting up): a pass-through scan, whose
  // shares the client reads at the nodes' client ports. Started on every node at once;
  // a node that fails says so in its error.
  std::vector<HeldStatement> HoldAs(const std::string& token, const InternalStatement& query, const std::vector<std::string>& nodes,
                                    const std::string& serve_as_prefix, int64_t first_partition, NodeProgress progress = {});
  // Runs `sql` as `token` on `nodes` later, from a thread of the registry's own (joined at
  // Stop()): what a result's close asks for (letting an exchange's shares go) without
  // waiting on the network. Dropped when the registry is stopping.
  void AskLater(const std::string& token, const std::string& sql, const std::vector<std::string>& nodes);
  // Drops `holds` (held statements' sessions, which close over the network) from that
  // thread, never the caller's.
  void ReleaseLater(std::vector<std::shared_ptr<void>> holds);
  // Records a cluster object this node made (cluster_objects.hpp) for the others to
  // make; nothing without a store. Throws when the store refuses. `record`: what
  // Session::RecordClusterObject says the others replay (JSON: the statement, the catalog,
  // schema and search path it ran in, and its user), kept encrypted in the store.
  void RecordObject(const std::string& kind, const std::string& name, const std::string& record,
                    const std::string& created_by);
  // The log, with whether this node applied each record.
  std::vector<ClusterObjectRecord> Objects() const;
  // The distributed writes' journal (write_orphans.hpp), in the store: the files a write of
  // this cluster is about to have its nodes write into lake `lake` (WriteLakeIdentity), before
  // any is written; false when there is no store to keep it (the files are then never swept).
  // Throws when the store refuses.
  bool JournalWrite(const std::string& statement_id, const std::string& lake, const std::vector<std::string>& files);
  // The write committed, or took its files back: its files are nobody's to sweep.
  void ForgetWrite(const std::string& statement_id);
  // The write failed and took its files back: its entries are dated now, so the sweep's "not there
  // for twice the lease" counts from the failure, not from when the write began.
  void SettleWrite(const std::string& statement_id);
  // One file the sweep removed, or (`only_older_than` above zero) one that is not there, if its
  // entry is still older than that.
  void ForgetWriteFile(const std::string& file, std::chrono::seconds only_older_than = std::chrono::seconds(0));
  // The files journaled for `lake` longer ago than `older_than` (writes that never committed
  // nor took their files back); nullopt without a store.
  bool HasExpiredWrites(std::chrono::seconds older_than);
  std::optional<std::vector<std::string>> JournaledWrites(const std::string& lake, std::chrono::seconds older_than);
  // "store", "peers", "store+peers" or "self" (no store, no peers).
  std::string mode() const;
  // What the last store round trip said when it failed; empty when it worked.
  std::string store_error() const;

  const ClusterOptions& options() const { return options_; }

 private:
  struct Store;
  struct Peer;
  struct PeerLink;
  struct ClientLease;
  struct LeaseWatch;
  // How long a node has not answered on its cluster port, as this node sees it (0: it
  // answers, or nobody has asked lately). With `probe`, asks it when the last time is a
  // while ago: a new connection and one small request, one thread at a time per node.
  std::chrono::milliseconds SilentFor(Peer& peer, bool probe);
  bool Answers(const Peer& peer) const;
  // What a call to a node asks while it waits for it (the client's wait check): why to stop
  // waiting, or nothing. A node that computes for long answers on its cluster port all the
  // while and is waited for; one that died without closing its sockets, froze or cannot be
  // reached does not, and is given up after the node timeout. A statement that was
  // cancelled, or rows nobody wants any more, are not waited for either.
  std::string WhyStopWaiting(Peer& peer, const std::string& node, LeaseWatch& watch, std::chrono::milliseconds waited);
  std::atomic_flag hedge_in_flight_ = ATOMIC_FLAG_INIT;
  // A client for one call to `url` as `token`, from the peer's pool or new; back in the
  // pool when the lease ends. Throws when the URL is not one.
  std::shared_ptr<ClientLease> Lease(const std::string& node_name, const std::string& url, const std::string& token);

  ClusterMember Self() const;
  void HeartbeatLoop();
  void ReplayLoop();
  void PeerLoop();
  // One store round trip: this node's row written, every row of the cluster read.
  void StoreHeartbeat();
  void StoreWriteState(const std::string& state);
  // Reads the records this node has not applied and runs them, in order, through its own
  // cluster port. Returns how many it applied (or gave up on).
  int ApplyObjects();
  // Asks one peer of the static list for its row; records it, or why not.
  void PollPeer(Peer& peer);
  // The link to a node's cluster port, made on first use and kept.
  Peer& Link(const std::string& url, const std::string& node_name);
  // The node name a peer is known by (PollPeer and Link change it, under mutex_).
  std::string PeerName(const Peer& peer) const;
  // A question to a node (Ask, AskNode): over the link kept for them, or one of its own
  // when that is taken for longer than a moment; throws.
  std::shared_ptr<arrow::Table> AskOver(Peer& peer, const std::string& sql, std::chrono::milliseconds timeout);
  // Runs `sql` on one node, over one of its links (one caller at a time per link); throws.
  std::shared_ptr<arrow::Table> RunOn(Peer& peer, PeerLink& link, const std::string& sql,
                                      std::chrono::milliseconds timeout = std::chrono::milliseconds(0));
  // A client for this node's own questions to a node's cluster port, signed in as a node;
  // throws when the URL is not one.
  std::unique_ptr<chargewire::client::Client> NewPeerClient(const std::string& url, const std::string& node_name);
  // A session of a link that was let go of because the node did not answer (RunOn): nothing
  // was sent to end it, so it is still there when the node goes on. Kept by the node's link,
  // and ended there by end_thread_ once the node is heard from again (a bounded request on a
  // connection of its own, waited for by no statement), or forgotten when the node leaves
  // the membership. (Left alone, it stayed until the node's session_idle_timeout, and for as
  // long as the node ran where that is 0.)
  void LetGo(Peer& peer, const std::string& session_id);
  void EndAbandonedLoop();
  void EndAbandoned();
  std::atomic<int64_t> abandoned_sessions_ = 0;  // over every link; nothing to do at 0
  std::thread end_thread_;
  bool WaitOrStop(std::chrono::milliseconds how_long);

  ClusterPartBudget part_budget_{ClusterPortEngineThreads() / 2};
  // Legacy/unplanned forwarded sessions (including a race's local coordinator). Keep
  // their threads disjoint from the placed budget and leave control/cleanup headroom.
  std::atomic<int> forwarded_{0};
  int UpdatePartBudget(const ClusterPartBudget::Key& key, std::string_view action, int slots,
                       GatherRecovery* recovery = nullptr, AdmissionBlock* blocked = nullptr);
  HttpResponse PeerControl(const std::string& node, const std::string& url, const std::string& path,
                           uint64_t max_response_bytes = 0);
  Runtime& runtime_;
  ClusterOptions options_;
  std::unique_ptr<Store> store_;
  // Links by URL: the static peers from the start, the store's members as they are asked.
  mutable std::mutex links_mutex_;
  std::vector<std::unique_ptr<Peer>> links_;

  // How this node dials a peer over TLS: the cluster CA, its own certificate, the CRL, and the
  // peer's certificate checked to name a node of this cluster (`node_name`, when known). A
  // refused certificate marks the node (or, unnamed, the URL) refused.
  chargewire::client::TlsOptions PeerTls(const std::string& node_name, const std::string& url);
  // Why a node (by name or URL) was refused its certificate lately, or empty.
  std::string RefusedWhy(const std::string& node_name, const std::string& url) const;
  // Reads cluster_crl_file's state; when it changed, every kept link is made again (with the
  // new CRL) and every refusal is asked again. Once per peer round.
  void WatchCrl();
  // Asks each refused node again (a new connection): one that is accepted now is a member again.
  void AskRefusedAgain();
  mutable std::mutex refused_mutex_;
  std::map<std::string, std::string> refused_;  // node name or URL -> why
  std::atomic<uint64_t> tls_generation_{0};      // bumped when cluster_crl_file changes
  std::string crl_state_;                         // the file's size, time and digest, as last read

  mutable std::mutex mutex_;
  std::vector<ClusterMember> from_store_;  // the other nodes, as the store last had them
  // When from_store_ was read: its heartbeat ages grow from there while the store is away.
  std::chrono::steady_clock::time_point store_read_at_{};
  std::string store_error_;
  std::string self_state_ = "joining";
  int64_t applied_seq_ = 0;  // the last record this node applied, or skipped
  // The records seen lately, by seq: a record whose seq was given before a later one was
  // committed turns up after it, and is read by its time rather than its seq.
  std::map<int64_t, std::chrono::system_clock::time_point> seen_seqs_;
  std::vector<ClusterObjectRecord> objects_;  // as last read, with this node's outcome
  // Records this node could not apply, tried again with a growing wait between tries.
  struct Retry {
    std::size_t index;  // into objects_
    std::string sql;
    int attempts = 0;
    std::chrono::steady_clock::time_point due;
    std::string object;  // the view, macro or type it makes or drops (ObjectKey), if it names one
  };
  std::vector<Retry> retries_;
  // The views, macros and types this node's replay made, by object (ObjectKey: its kind's
  // namespace and catalog.schema.name, lowercase): who made it and what it was (its oid here). A later DROP of it by the same
  // user's record drops that object as the node, whoever owns the name now.
  struct MadeHere {
    std::string creator;
    std::string oid;
  };
  std::map<std::string, MadeHere> made_here_;
  // Runs one record's statement through this node's own cluster port, as the user who
  // made it; throws.
  void ApplyRecord(ClusterObjectRecord& record, const std::string& payload);
  // The oid(s) of a view, macro or type in this node's catalog ("" when there is none,
  // nullopt when this node could not say).
  std::optional<std::string> LocalObjectId(const std::string& kind, const std::array<std::string, 3>& target);
  std::chrono::system_clock::time_point started_at_;

  std::mutex wake_mutex_;
  std::condition_variable wake_;
  std::atomic<bool> stopping_ = false;
  std::atomic<bool> stopped_ = false;
  std::thread heartbeat_thread_;
  std::thread replay_thread_;
  std::thread peer_thread_;
  // Deferred asks (AskLater), run in order by later_thread_.
  struct LaterAsk {
    std::string token, sql;
    std::vector<std::string> nodes;
    std::vector<std::shared_ptr<void>> holds;  // a release: dropped instead of asking
  };
  std::mutex later_mutex_;
  std::condition_variable later_wake_;
  std::vector<LaterAsk> later_;
  std::vector<std::shared_ptr<RemoteRun>> dropped_runs_;  // DropRun's, not yet cancelled by later_thread_
  std::thread later_thread_;
  void LaterLoop();
};

// Sign-in on the cluster port. A node certificate (SAN URI hardcharger://<cluster_id>/<node>)
// of this cluster signs in as the administrator, which is what a node is to another node:
// it reads the cluster's state and, later, runs fragments. Anything else a node certificate
// says (another cluster's id) is refused. The other grants (the password, a token) are the
// server's own, so that a node's self-minted token (insecure mode) and an administrator's
// tools work on this port too.
class ClusterAuthenticator : public chargewire::Authenticator {
 public:
  // `names_only`: the identity is the node's name itself (a certificate's CN), the cluster
  // CA alone saying which cluster; else it is the hardcharger://<cluster_id>/<node> URI.
  ClusterAuthenticator(std::string cluster_id, std::string administrator,
                       std::shared_ptr<chargewire::Authenticator> inner, bool node_certificates, bool names_only = false);

  chargewire::Principal AuthenticatePassword(std::string_view username, std::string_view password) override;
  chargewire::Principal ExchangeToken(std::string_view subject_token) override;
  chargewire::Principal AuthenticateCertificate(std::string_view identity,
                                                const chargewire::ClientCertificate& certificate) override;
  boost::json::array GrantTypes() override;

 private:
  std::string cluster_id_;
  std::string administrator_;
  std::shared_ptr<chargewire::Authenticator> inner_;
  bool node_certificates_;
  bool names_only_;
};

namespace test_hooks {
// Adds a stage identifier to the internal query tag only in a test-hooks build with an active fixture.
void TagStage(std::string& query_tag, const std::string& stage);
}  // namespace test_hooks

}  // namespace hardcharger
