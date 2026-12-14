// Push-based exchange (plan-based distributed planner, milestone 1).
//
// Rows of a producing stage are hash partitioned on every pipeline thread (exchange_operators.hpp) and pushed to
// the node that owns each partition (partition p lives on node p mod N unless remapped). This file holds the
// pieces that do not depend on how DuckDB runs the operators:
//
//   - PartitionHash / PartitionOf: the hash every node computes the same way;
//   - Frame / Transport / FrameHandler: what crosses between two nodes, and the interface the connection layer
//     (one persistent connection per node pair, built separately) implements;
//   - LoopbackNetwork: an in-process Transport for tests (per-receiver delivery thread, optional slow landing,
//     node loss);
//   - ExchangeNode: one per node; it owns every Outbound (sender side of an exchange: byte credits, retained
//     output, counts, re-send) and Inbound (receiver side: the spillable store, count checks, credit grants).
//
// Flow control is in bytes: a receiver grants each sender a window when it opens the exchange and gives credit
// back as soon as a frame has landed in its store. Landing never waits for the consumer (the store spills to
// DuckDB's temporary directory), so credits bound bytes in flight, not progress.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/parallel/interrupt.hpp"
#include "duckdb/storage/buffer_manager.hpp"

namespace hardcharger::exchange {

using NodeId = uint32_t;

// ---------------------------------------------------------------------------------------------------------------
// Partitioning

// Hashes the key columns of `chunk` into `hashes` (LogicalType::HASH, at least chunk.size() long). DuckDB's own
// vector hash: deterministic for a build, NULL hashes to a constant, so every node of a release computes the same
// value for the same key. Both sides of a join must exchange keys of the same type (the planner casts first:
// INTEGER 1 and BIGINT 1 hash differently).
void PartitionHash(duckdb::DataChunk& chunk, const std::vector<duckdb::idx_t>& keys, duckdb::Vector& hashes);

// The partition of a hash: multiply-shift on the high 32 bits (no division per row).
inline uint32_t PartitionOf(uint64_t hash, uint32_t partitions) {
  return static_cast<uint32_t>((static_cast<uint64_t>(static_cast<uint32_t>(hash >> 32)) * partitions) >> 32);
}

// ---------------------------------------------------------------------------------------------------------------
// Frames and the transport interface

// Identifies an exchange across the cluster.
struct ExchangeKey {
  std::string statement;
  uint32_t exchange = 0;
  bool operator<(const ExchangeKey& o) const {
    return statement < o.statement || (statement == o.statement && exchange < o.exchange);
  }
  bool operator==(const ExchangeKey& o) const { return statement == o.statement && exchange == o.exchange; }
  std::string ToString() const { return statement + "/" + std::to_string(exchange); }
};

struct PartitionCount {
  uint32_t partition = 0;
  uint64_t rows = 0;
  uint64_t batches = 0;  // DATA frames
};

// What a DATA frame's payload is written as. A receiver reads only its own format: while the
// nodes of a cluster run different versions (a rolling upgrade), an exchange between two of
// them fails with an error that names both formats, and no row is misread.
struct PayloadFormat {
  uint32_t layout = 0;  // this server's layout; 1: [u32 length][DuckDB BinarySerializer(DataChunk)] repeated
  uint64_t duckdb = 0;  // the DuckDB storage version the chunks are serialized for
  bool operator==(const PayloadFormat& o) const { return layout == o.layout && duckdb == o.duckdb; }
  bool operator!=(const PayloadFormat& o) const { return !(*this == o); }
  std::string ToString() const { return "native-" + std::to_string(layout) + "/duckdb-storage-" + std::to_string(duckdb); }
  // What this build writes and reads.
  static PayloadFormat Local();
};

enum class FrameKind : uint8_t {
  kData = 1,    // sender -> receiver: rows of one partition (payload: serialized DataChunks)
  kFinal = 2,   // sender -> receiver: the sender is done; rows and batches per partition the receiver owns
  kCredit = 3,  // receiver -> sender: `credit` more bytes may be sent
  kAbort = 4,   // either way: the exchange failed (`error`)
};

struct Frame {
  FrameKind kind = FrameKind::kData;
  ExchangeKey key;
  NodeId sender = 0;     // the producing node (for kCredit: the node the credit is for)
  uint32_t partition = 0;
  uint64_t sequence = 0;  // per (sender, exchange), for the transport's ordering checks and logs
  uint64_t rows = 0;      // kData
  uint64_t credit = 0;    // kCredit
  std::vector<PartitionCount> counts;  // kFinal
  std::string error;                   // kAbort
  std::shared_ptr<const std::string> payload;  // kData
  // Stage attempts (ExchangeSpec::commit_on_final): which attempt of which producer task sent it. `task` is
  // the sender slot the frame stands for (-1: the sending node itself); a retry of a lost or straggling
  // producer runs on another node and sends under the lost one's slot with a higher attempt.
  uint32_t attempt = 0;
  int64_t task = -1;
  PayloadFormat format;                        // kData: what the payload is written as

  // What the frame costs against a credit window.
  uint64_t bytes() const { return payload ? payload->size() : 0; }
};

// Receives frames for one node. Called on the transport's threads; must not block for long (landing is a copy
// into the store).
class FrameHandler {
 public:
  virtual ~FrameHandler() = default;
  virtual void OnFrame(NodeId from, Frame frame) = 0;
  // The connection to `peer` is gone for good (heartbeats missed, connection refused after retries).
  virtual void OnPeerLost(NodeId peer, const std::string& why) = 0;
  // A peer reported lost is reachable again for exchanges opened from now on (a statement registered after the
  // loss). Exchanges that were open at the loss stay failed: the transport drops their frames (epochs).
  virtual void OnPeerBack(NodeId) {}
};

// One node's side of the node-to-node connections. Implemented by the network layer (one persistent mutual-TLS
// connection per ordered node pair, frames multiplexed and tagged with ExchangeKey/partition/sender/sequence)
// and by LoopbackNetwork for tests.
//
// Contract:
//   - Send() queues and returns; it never waits for the peer. Credits bound what a sender queues for data frames;
//     control frames (credit, final, abort) are small and unbounded.
//   - Frames from one node to another arrive in the order sent, each exactly once, or the peer is reported lost.
//   - Send() to a lost peer drops the frame (the sender learns of the loss through OnPeerLost).
//   - Never called with to == self(): ExchangeNode lands its own partitions directly.
class Transport {
 public:
  virtual ~Transport() = default;
  virtual NodeId self() const = 0;
  virtual void Send(NodeId to, Frame frame) = 0;
  // How errors name a node (the network transport: the node's cluster name).
  virtual std::string NodeName(NodeId node) const { return std::to_string(node); }
};

// In-process network of `nodes` endpoints. Each node has a delivery thread draining its inbound queue in order.
class LoopbackNetwork {
 public:
  explicit LoopbackNetwork(uint32_t nodes);
  ~LoopbackNetwork();
  Transport& transport(NodeId node);
  // nullptr detaches; returns once no frame is being handed to the previous handler.
  void Attach(NodeId node, FrameHandler* handler);
  // Called by `node`'s delivery thread before each data frame is handed to its handler (a slow receiver).
  void SetLandingDelay(NodeId node, std::function<void(const Frame&)> delay);
  // The node is gone: queued frames to it are dropped, every other attached node gets OnPeerLost.
  void Kill(NodeId node);
  // Counts data frames dropped because their destination was killed (tests).
  uint64_t dropped() const { return dropped_.load(); }

 private:
  struct Endpoint;
  class Port;
  void Deliver(NodeId from, NodeId to, Frame frame);
  std::vector<std::unique_ptr<Endpoint>> endpoints_;
  std::vector<std::unique_ptr<Port>> ports_;
  std::atomic<uint64_t> dropped_{0};
};

// ---------------------------------------------------------------------------------------------------------------
// Bytes in the engine's buffer pool (spillable): received frames and senders' retained output.

class StoredBytes {
 public:
  // manager == nullptr keeps the bytes on the heap (registry-only unit tests).
  StoredBytes(duckdb::BufferManager* manager, const std::string& bytes);
  ~StoredBytes();
  StoredBytes(const StoredBytes&) = delete;
  StoredBytes& operator=(const StoredBytes&) = delete;
  uint64_t size() const { return size_; }
  // The bytes, pinned while the returned view lives.
  struct View {
    duckdb::BufferHandle handle;
    std::shared_ptr<const std::string> heap;
    const uint8_t* data = nullptr;
    uint64_t size = 0;
  };
  View Load() const;
  bool evicted() const;

 private:
  duckdb::BufferManager* manager_;
  mutable duckdb::shared_ptr<duckdb::BlockHandle> block_;
  std::shared_ptr<const std::string> heap_;
  uint64_t size_;
};

// Serializes chunks into a frame payload and reads them back.
std::string SerializeChunks(const std::vector<std::reference_wrapper<duckdb::DataChunk>>& chunks);
void AppendChunk(duckdb::MemoryStream& stream, duckdb::DataChunk& chunk);
// Calls `each` for every chunk in the payload.
void ForEachChunk(const uint8_t* data, uint64_t size, duckdb::Allocator& allocator,
                  const std::function<void(duckdb::DataChunk&)>& each);

// ---------------------------------------------------------------------------------------------------------------
// The registry of one node

struct ObjectRoute;  // exchange_object.hpp
class ObjectSink;

struct ExchangeOptions {
  uint64_t credit_window_bytes = 16ull << 20;  // per (sender, receiver, exchange)
};

struct ExchangeSpec {
  ExchangeKey key;
  uint32_t partitions = 1;
  std::vector<NodeId> owners;  // owners[p]: the node partition p is sent to (p mod N by default)
  std::vector<NodeId> senders; // nodes that produce into the exchange (the receivers wait for their finals)
  std::vector<duckdb::LogicalType> types;
  std::vector<std::string> names;  // optional, for the scan's column names (c0, c1, ... when empty)
  // Sender side: the attempt this producer is, and the sender slot it produces for (-1: its own node).
  uint32_t attempt = 0;
  int64_t task = -1;
  // Receiver side. false: rows are read as they land, one attempt per sender (a lost sender fails the
  // exchange). true: at-least-once producers, exactly-once rows. Each (partition, sender slot) takes exactly
  // one attempt: the first whose final frame arrives with counts equal to what landed for it. Its rows become
  // readable then; every other attempt's rows, landed before or after, are dropped. A lost sender or an
  // aborted attempt does not fail the exchange: the coordinator runs another attempt or fails it (Fail).
  bool commit_on_final = false;
  // commit_on_final: nodes besides `senders` that may run an attempt (granted their credit window at Open;
  // ExchangeNode::GrantAttempt admits one later).
  std::vector<NodeId> attempt_nodes;
  // Object-storage mode (exchange_object.hpp): rows go through object storage, never the transport. Then
  // `senders` are producing TASK numbers and `owners[p]` a CONSUMER number (not node ids); a producer writes as
  // object->task / object->attempt, a consumer reads the partitions of object->consumer.
  std::shared_ptr<ObjectRoute> object;

  static std::vector<NodeId> ModuloOwners(uint32_t partitions, uint32_t nodes);
};

class ExchangeNode;
class Inbound;
void FetchObjects(std::shared_ptr<ObjectRoute> route, const ExchangeSpec& spec, Inbound& inbound,
                  const std::atomic<bool>& stop);

// Sender side of one exchange on one node. Thread safe: every pipeline thread of the sink sends through it.
class Outbound {
 public:
  ~Outbound();
  // Sends a data frame of `partition`. Returns false when the destination's credit is spent: the frame was not
  // sent, and `waker` (when given) is called once credit arrives. A frame larger than the whole window is sent
  // when nothing else is in flight to that destination. Throws when the exchange was aborted or cancelled.
  bool TrySend(uint32_t partition, std::shared_ptr<const std::string> payload, uint64_t rows,
               const duckdb::InterruptState* waker);
  // Same, waiting on a condition variable (threads that are not DuckDB tasks). `cancelled` is polled every 10 ms.
  void SendBlocking(uint32_t partition, std::shared_ptr<const std::string> payload, uint64_t rows,
                    const std::function<bool()>& cancelled);
  // The producer is done: a final frame to every owner, counts for each partition it owns.
  void Finish();
  // Re-send the retained output of `partitions` to `to` (a replacement for a lost receiver): data frames under
  // credit, then a final frame. The producer does not run again.
  void Resend(const std::vector<uint32_t>& partitions, NodeId to, const std::function<bool()>& cancelled);
  // Fails every blocked and future send. `tell_receivers`: send an abort frame to every remote destination, so
  // their scans fail at once instead of waiting for a final frame (false when the abort came from a receiver).
  void Cancel(const std::string& why, bool tell_receivers = true);

  const ExchangeSpec& spec() const { return spec_; }
  // Largest number of bytes that was ever in flight to one destination (sent, not yet credited back).
  uint64_t max_in_flight() const;
  uint64_t rows_sent() const;
  uint64_t retained_bytes() const;
  bool retained_evicted_any() const;

 private:
  friend class ExchangeNode;
  struct Destination {
    int64_t credit = 0;    // bytes it may still send
    int64_t in_flight = 0; // bytes sent and not credited back
    bool lost = false;
    bool granted = false;  // nothing is sent before the receiver's first grant (it opened the exchange)
    std::vector<duckdb::InterruptState> waiting;
  };
  Outbound(ExchangeNode& node, ExchangeSpec spec, bool retain);
  bool TrySendLocked(NodeId to, uint32_t partition, std::shared_ptr<const std::string>& payload, uint64_t rows,
                     bool count, std::unique_lock<std::mutex>& lock);
  void OnCredit(NodeId from, uint64_t bytes);
  void OnPeerLost(NodeId peer);
  void CheckLocked() const;

  ExchangeNode& node_;
  ExchangeSpec spec_;
  bool retain_;
  mutable std::mutex mutex_;
  std::condition_variable credit_arrived_;
  std::map<NodeId, Destination> destinations_;
  std::vector<PartitionCount> counts_;  // per partition, what was sent
  std::vector<std::vector<std::shared_ptr<StoredBytes>>> retained_;  // per partition
  std::vector<std::vector<uint64_t>> retained_rows_;
  std::unique_ptr<ObjectSink> object_sink_;  // object-storage mode
  uint64_t sequence_ = 0;
  uint64_t max_in_flight_ = 0;
  uint64_t rows_sent_ = 0;
  std::string error_;
};

// Receiver side of one exchange on one node: every partition this node owns.
class Inbound {
 public:
  enum class Next { kFrame, kBlocked, kFinished };
  // Takes the next stored frame of any of `partitions` not yet handed out (claims it). kBlocked: none yet, and
  // `waker` (when given) is called when one lands or the exchange completes/fails. Throws the exchange's error.
  // Each reader (NewReader) is handed every frame once: a statement whose plan reads the exchange in two places
  // has two readers, and each sees all of its rows.
  Next Take(const std::vector<uint32_t>& partitions, std::shared_ptr<StoredBytes>& frame,
            const duckdb::InterruptState* waker, uint32_t reader = 0);
  uint32_t NewReader();
  // Waits (condition variable, `cancelled` polled every 10 ms) until every partition in `partitions` completed.
  void WaitComplete(const std::vector<uint32_t>& partitions, const std::function<bool()>& cancelled);
  // Waits until something lands, completes or fails, at most `timeout` (synchronous scans).
  void WaitChange(std::chrono::milliseconds timeout);
  bool Complete(uint32_t partition) const;
  const ExchangeSpec& spec() const { return spec_; }
  std::vector<uint32_t> OwnedPartitions() const;
  uint64_t rows_received() const;
  uint64_t bytes_received() const;
  // For tests: number of stored frames whose block is out of memory now.
  uint64_t evicted_frames() const;
  // commit_on_final: frames of attempts that lost (landed and dropped), for tests and the Monitor.
  uint64_t discarded_frames() const;
  void Fail(const std::string& why);
  ~Inbound();

 private:
  friend class ExchangeNode;
  friend void FetchObjects(std::shared_ptr<ObjectRoute>, const ExchangeSpec&, Inbound&, const std::atomic<bool>&);
  // The number this side owns partitions as: the node, or in object-storage mode the consumer.
  NodeId SelfLocked() const;
  void StartFetch();
  void StopFetch();
  struct SenderState {
    uint64_t rows = 0;
    uint64_t batches = 0;
    std::optional<PartitionCount> final;  // what the sender's final frame claims
  };
  // commit_on_final: one attempt of one sender slot, kept apart until it commits.
  struct Attempt {
    uint64_t rows = 0;
    uint64_t batches = 0;
    std::vector<std::shared_ptr<StoredBytes>> frames;
    bool dead = false;  // its node was lost or it aborted: never commits
  };
  struct Slot {
    std::map<std::pair<NodeId, uint32_t>, Attempt> attempts;  // by (sending node, attempt)
    std::optional<std::pair<NodeId, uint32_t>> committed;
  };
  struct Partition {
    std::vector<std::shared_ptr<StoredBytes>> frames;
    std::map<uint32_t, size_t> taken;  // by reader: how many of `frames` it was handed
    std::map<NodeId, SenderState> senders;
    std::map<NodeId, Slot> slots;  // commit_on_final, by sender slot
    bool complete = false;
  };
  Inbound(ExchangeNode& node, ExchangeKey key);
  void Open(ExchangeSpec spec);
  void OnData(NodeId from, Frame& frame);
  struct Landed {
    NodeId from = 0;
    uint32_t partition = 0;
    uint64_t rows = 0, bytes = 0;
    uint32_t attempt = 0;
    int64_t task = -1;
    std::shared_ptr<StoredBytes> stored;
  };
  void LandLocked(const Landed& landed);
  void OnFinal(NodeId from, const Frame& frame);
  void OnPeerLost(NodeId peer, const std::string& why);
  // commit_on_final: an attempt's abort is that attempt's end, not the exchange's. Returns false otherwise.
  bool OnAttemptAbort(NodeId from, const Frame& frame);
  void CheckCompleteLocked(uint32_t partition);
  void WakeLocked();

  ExchangeNode& node_;
  ExchangeKey key_;
  ExchangeSpec spec_;
  bool opened_ = false;
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::map<uint32_t, Partition> partitions_;
  std::vector<duckdb::InterruptState> waiting_;
  std::vector<Frame> early_finals_;  // finals that arrived before Open
  std::vector<Landed> early_data_;   // data frames that arrived before Open
  uint64_t rows_ = 0;
  uint64_t bytes_ = 0;
  uint64_t discarded_ = 0;
  std::string error_;
  std::atomic<bool> stop_fetch_{false};
  uint32_t readers_ = 0;
  std::thread fetcher_;  // object-storage mode: reads the objects (FetchObjects)
};

class ExchangeNode : public FrameHandler {
 public:
  // `manager`: the engine's buffer manager (received frames and retained output live there); nullptr: heap.
  ExchangeNode(Transport& transport, duckdb::BufferManager* manager, ExchangeOptions options = {});
  ~ExchangeNode() override;

  NodeId self() const { return transport_.self(); }
  const ExchangeOptions& options() const { return options_; }

  // Sender side. `retain`: keep the output (spillable) until Release, so a lost receiver can be re-fed.
  std::shared_ptr<Outbound> OpenOutbound(const ExchangeSpec& spec, bool retain = true);
  // Receiver side: records the spec and grants every remote sender its window.
  std::shared_ptr<Inbound> OpenInbound(const ExchangeSpec& spec);
  std::shared_ptr<Inbound> FindInbound(const ExchangeKey& key);
  // commit_on_final: lets `node` send an attempt into this node's partitions (its credit window).
  void GrantAttempt(const ExchangeKey& key, NodeId node);
  std::shared_ptr<Outbound> FindOutbound(const ExchangeKey& key);
  // The consuming stage committed (or the statement ended): drop both sides' state and stored rows.
  void Release(const ExchangeKey& key);

  void OnFrame(NodeId from, Frame frame) override;
  void OnPeerLost(NodeId peer, const std::string& why) override;
  void OnPeerBack(NodeId peer) override;
  std::string NodeName(NodeId node) const { return transport_.NodeName(node); }
  // What this node writes its DATA payloads as, and the only format it reads. Set before any
  // exchange is opened; tests set another to stand in for a node that runs another version.
  const PayloadFormat& payload_format() const { return format_; }
  void SetPayloadFormat(PayloadFormat format) { format_ = format; }

 private:
  friend class Outbound;
  friend class Inbound;
  void SendFrame(NodeId to, Frame frame);  // to self: lands directly
  std::shared_ptr<Inbound> InboundFor(const ExchangeKey& key);

  Transport& transport_;
  duckdb::BufferManager* manager_;
  ExchangeOptions options_;
  PayloadFormat format_ = PayloadFormat::Local();
  std::mutex mutex_;
  std::map<ExchangeKey, std::shared_ptr<Outbound>> outbound_;
  std::map<ExchangeKey, std::shared_ptr<Inbound>> inbound_;
  std::map<ExchangeKey, std::vector<std::pair<NodeId, uint64_t>>> early_credit_;
  std::set<NodeId> lost_;  // peers reported lost; outbounds opened later treat them as lost too
};

}  // namespace hardcharger::exchange
