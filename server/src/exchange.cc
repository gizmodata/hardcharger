#include "exchange.hpp"
#include "exchange_object.hpp"

#include <set>

#include <algorithm>
#include <stdexcept>

#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/common/storage_compatibility.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/storage/buffer/block_handle.hpp"

namespace hardcharger::exchange {

namespace dd = duckdb;

// ---------------------------------------------------------------------------------------------------------------
// Partitioning

void PartitionHash(dd::DataChunk& chunk, const std::vector<dd::idx_t>& keys, dd::Vector& hashes) {
  if (keys.empty()) throw std::invalid_argument("a hash exchange needs at least one key column");
  const auto count = chunk.size();
  dd::VectorOperations::Hash(chunk.data[keys[0]], hashes, count);
  for (size_t i = 1; i < keys.size(); ++i) dd::VectorOperations::CombineHash(hashes, chunk.data[keys[i]], count);
}

std::vector<NodeId> ExchangeSpec::ModuloOwners(uint32_t partitions, uint32_t nodes) {
  std::vector<NodeId> owners(partitions);
  for (uint32_t p = 0; p < partitions; ++p) owners[p] = p % nodes;
  return owners;
}

// ---------------------------------------------------------------------------------------------------------------
// Payload format: [u32 length][BinarySerializer(DataChunk)] repeated.

PayloadFormat PayloadFormat::Local() {
  // AppendChunk's serializer writes for DuckDB's default storage compatibility.
  return PayloadFormat{1, static_cast<uint64_t>(dd::StorageCompatibility::Default().GetStorageVersionCompatibility())};
}

void AppendChunk(dd::MemoryStream& stream, dd::DataChunk& chunk) {
  const auto at = stream.GetPosition();
  uint32_t length = 0;
  stream.WriteData(reinterpret_cast<const dd::data_t*>(&length), sizeof(length));
  dd::BinarySerializer serializer(stream);
  serializer.Begin();
  chunk.Serialize(serializer);
  serializer.End();
  length = static_cast<uint32_t>(stream.GetPosition() - at - sizeof(length));
  std::memcpy(stream.GetData() + at, &length, sizeof(length));
}

std::string SerializeChunks(const std::vector<std::reference_wrapper<dd::DataChunk>>& chunks) {
  dd::MemoryStream stream;
  for (auto& chunk : chunks) AppendChunk(stream, chunk.get());
  return std::string(reinterpret_cast<const char*>(stream.GetData()), stream.GetPosition());
}

void ForEachChunk(const uint8_t* data, uint64_t size, dd::Allocator& allocator,
                  const std::function<void(dd::DataChunk&)>& each) {
  (void)allocator;
  uint64_t at = 0;
  while (at < size) {
    if (size - at < sizeof(uint32_t)) throw std::runtime_error("exchange frame: truncated chunk header");
    uint32_t length = 0;
    std::memcpy(&length, data + at, sizeof(length));
    at += sizeof(length);
    if (size - at < length) throw std::runtime_error("exchange frame: truncated chunk");
    dd::MemoryStream stream(const_cast<dd::data_ptr_t>(data + at), length);
    dd::BinaryDeserializer deserializer(stream);
    dd::DataChunk chunk;
    deserializer.Begin();
    chunk.Deserialize(deserializer);
    deserializer.End();
    each(chunk);
    at += length;
  }
}

// ---------------------------------------------------------------------------------------------------------------
// StoredBytes

StoredBytes::StoredBytes(dd::BufferManager* manager, const std::string& bytes)
    : manager_(manager), size_(bytes.size()) {
  if (!manager_) {
    heap_ = std::make_shared<const std::string>(bytes);
    return;
  }
  dd::BufferHandle handle;
  try {
    // not destroyable: evicted, the block is written to the engine's temporary directory
    handle = manager_->Allocate(dd::MemoryTag::EXTENSION, std::max<dd::idx_t>(size_, 8), false);
  } catch (const std::exception& e) {
    throw std::runtime_error(std::string("no room in the engine's memory for exchanged rows: ") + e.what());
  }
  std::memcpy(handle.GetDataMutable(), bytes.data(), size_);
  block_ = handle.GetBlockHandle();
  handle.Destroy();  // unpinned: evictable from here on
}

StoredBytes::~StoredBytes() = default;

StoredBytes::View StoredBytes::Load() const {
  View view;
  view.size = size_;
  if (heap_) {
    view.heap = heap_;
    view.data = reinterpret_cast<const uint8_t*>(heap_->data());
    return view;
  }
  view.handle = manager_->Pin(block_);
  view.data = view.handle.Ptr();
  return view;
}

bool StoredBytes::evicted() const {
  return block_ && block_->GetMemory().IsUnloaded();
}

// ---------------------------------------------------------------------------------------------------------------
// LoopbackNetwork

struct LoopbackNetwork::Endpoint {
  std::mutex mutex;
  std::condition_variable cv;
  std::deque<std::pair<NodeId, Frame>> queue;
  FrameHandler* handler = nullptr;
  std::function<void(const Frame&)> delay;
  bool dead = false;
  bool stop = false;
  bool delivering = false;  // a frame is being handed to `handler` outside the lock
  std::thread thread;
};

class LoopbackNetwork::Port : public Transport {
 public:
  Port(LoopbackNetwork& net, NodeId self) : net_(net), self_(self) {}
  NodeId self() const override { return self_; }
  void Send(NodeId to, Frame frame) override { net_.Deliver(self_, to, std::move(frame)); }

 private:
  LoopbackNetwork& net_;
  NodeId self_;
};

LoopbackNetwork::LoopbackNetwork(uint32_t nodes) {
  for (uint32_t n = 0; n < nodes; ++n) {
    endpoints_.push_back(std::make_unique<Endpoint>());
    ports_.push_back(std::make_unique<Port>(*this, n));
  }
  for (uint32_t n = 0; n < nodes; ++n) {
    auto* e = endpoints_[n].get();
    e->thread = std::thread([e] {
      std::unique_lock<std::mutex> lock(e->mutex);
      while (true) {
        e->cv.wait(lock, [e] { return e->stop || (!e->queue.empty() && e->handler); });
        if (e->stop) return;
        auto [from, frame] = std::move(e->queue.front());
        e->queue.pop_front();
        auto handler = e->handler;
        auto delay = e->delay;
        e->delivering = true;
        lock.unlock();
        if (delay && frame.kind == FrameKind::kData) delay(frame);
        handler->OnFrame(from, std::move(frame));
        lock.lock();
        e->delivering = false;
        e->cv.notify_all();
      }
    });
  }
}

LoopbackNetwork::~LoopbackNetwork() {
  for (auto& e : endpoints_) {
    {
      std::lock_guard<std::mutex> lock(e->mutex);
      e->stop = true;
    }
    e->cv.notify_all();
  }
  for (auto& e : endpoints_) e->thread.join();
}

Transport& LoopbackNetwork::transport(NodeId node) { return *ports_.at(node); }

void LoopbackNetwork::Attach(NodeId node, FrameHandler* handler) {
  auto& e = *endpoints_.at(node);
  {
    std::unique_lock<std::mutex> lock(e.mutex);
    e.handler = handler;
    // Detaching (or replacing) waits out a frame already handed to the old handler, so the caller
    // may destroy it as soon as this returns. Never called from the delivery thread itself.
    e.cv.wait(lock, [&e] { return !e.delivering; });
  }
  e.cv.notify_all();
}

void LoopbackNetwork::SetLandingDelay(NodeId node, std::function<void(const Frame&)> delay) {
  auto& e = *endpoints_.at(node);
  std::lock_guard<std::mutex> lock(e.mutex);
  e.delay = std::move(delay);
}

void LoopbackNetwork::Kill(NodeId node) {
  {
    auto& e = *endpoints_.at(node);
    std::lock_guard<std::mutex> lock(e.mutex);
    e.dead = true;
    e.queue.clear();
  }
  for (NodeId n = 0; n < endpoints_.size(); ++n) {
    if (n == node) continue;
    FrameHandler* handler;
    {
      std::lock_guard<std::mutex> lock(endpoints_[n]->mutex);
      if (endpoints_[n]->dead) continue;
      handler = endpoints_[n]->handler;
    }
    if (handler) handler->OnPeerLost(node, "node " + std::to_string(node) + " was lost");
  }
}

void LoopbackNetwork::Deliver(NodeId from, NodeId to, Frame frame) {
  auto& e = *endpoints_.at(to);
  {
    std::lock_guard<std::mutex> lock(e.mutex);
    if (e.dead || endpoints_.at(from)->dead) {
      if (frame.kind == FrameKind::kData) dropped_++;
      return;
    }
    e.queue.emplace_back(from, std::move(frame));
  }
  e.cv.notify_all();
}

// ---------------------------------------------------------------------------------------------------------------
// Outbound

namespace {
void Wake(std::vector<dd::InterruptState>& waiting) {
  auto tasks = std::move(waiting);
  waiting.clear();
  for (auto& t : tasks) t.Callback();
}
}  // namespace

Outbound::Outbound(ExchangeNode& node, ExchangeSpec spec, bool retain)
    : node_(node), spec_(std::move(spec)), retain_(retain) {
  counts_.resize(spec_.partitions);
  for (uint32_t p = 0; p < spec_.partitions; ++p) counts_[p].partition = p;
  retained_.resize(spec_.partitions);
  retained_rows_.resize(spec_.partitions);
  if (spec_.object) {
    // Nothing crosses the transport: the rows go to one object, written when the producer finishes.
    object_sink_ = std::make_unique<ObjectSink>(spec_.object, spec_, node_.manager_);
    return;
  }
  for (auto owner : spec_.owners) destinations_.try_emplace(owner);
}

Outbound::~Outbound() = default;

void Outbound::CheckLocked() const {
  if (!error_.empty()) throw std::runtime_error("exchange " + spec_.key.ToString() + ": " + error_);
}

bool Outbound::TrySendLocked(NodeId to, uint32_t partition, std::shared_ptr<const std::string>& payload,
                             uint64_t rows, bool count, std::unique_lock<std::mutex>& lock) {
  const auto bytes = static_cast<int64_t>(payload->size());
  const bool local = to == node_.self();
  auto& d = destinations_[to];
  if (!local && !d.lost) {
    if (!d.granted) return false;
    if (d.credit < bytes && d.in_flight > 0) return false;  // an oversized frame goes alone
    d.credit -= bytes;
    d.in_flight += bytes;
    max_in_flight_ = std::max<uint64_t>(max_in_flight_, static_cast<uint64_t>(d.in_flight));
  }
  if (count) {
    counts_[partition].rows += rows;
    counts_[partition].batches += 1;
    rows_sent_ += rows;
    if (retain_ && !local) {
      // Retained in the buffer pool (spillable); the copy is made outside the lock below would be nicer, but the
      // order of retained frames must match the send order for a re-send.
      retained_[partition].push_back(std::make_shared<StoredBytes>(node_.manager_, *payload));
      retained_rows_[partition].push_back(rows);
    }
  }
  Frame frame;
  frame.kind = FrameKind::kData;
  frame.key = spec_.key;
  frame.sender = node_.self();
  frame.partition = partition;
  frame.sequence = sequence_++;
  frame.rows = rows;
  frame.payload = payload;
  frame.attempt = spec_.attempt;
  frame.task = spec_.task;
  frame.format = node_.format_;
  if (d.lost && !local) return true;  // kept for a re-send, nothing to send to
  lock.unlock();
  node_.SendFrame(to, std::move(frame));
  lock.lock();
  return true;
}

bool Outbound::TrySend(uint32_t partition, std::shared_ptr<const std::string> payload, uint64_t rows,
                       const dd::InterruptState* waker) {
  if (object_sink_) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      CheckLocked();
    }
    object_sink_->Add(partition, *payload, rows);  // re-encoded on this thread, outside the lock
    std::lock_guard<std::mutex> lock(mutex_);
    counts_.at(partition).rows += rows;
    counts_[partition].batches += 1;
    rows_sent_ += rows;
    return true;
  }
  std::unique_lock<std::mutex> lock(mutex_);
  CheckLocked();
  const auto to = spec_.owners.at(partition);
  if (TrySendLocked(to, partition, payload, rows, true, lock)) return true;
  if (waker) destinations_[to].waiting.push_back(*waker);
  return false;
}

void Outbound::SendBlocking(uint32_t partition, std::shared_ptr<const std::string> payload, uint64_t rows,
                            const std::function<bool()>& cancelled) {
  if (object_sink_) {
    TrySend(partition, std::move(payload), rows, nullptr);
    return;
  }
  std::unique_lock<std::mutex> lock(mutex_);
  while (true) {
    CheckLocked();
    if (TrySendLocked(spec_.owners.at(partition), partition, payload, rows, true, lock)) return;
    if (cancelled && cancelled()) throw std::runtime_error("exchange " + spec_.key.ToString() + ": cancelled");
    credit_arrived_.wait_for(lock, std::chrono::milliseconds(10));
  }
}

void Outbound::Finish() {
  if (object_sink_) {
    std::vector<PartitionCount> counts;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      CheckLocked();
      counts = counts_;
    }
    object_sink_->Commit(counts);  // the object, then its commit marker
    return;
  }
  std::map<NodeId, Frame> finals;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    CheckLocked();
    for (uint32_t p = 0; p < spec_.partitions; ++p) {
      auto& f = finals[spec_.owners[p]];
      f.counts.push_back(counts_[p]);
    }
  }
  for (auto& [to, f] : finals) {
    f.kind = FrameKind::kFinal;
    f.key = spec_.key;
    f.sender = node_.self();
    f.attempt = spec_.attempt;
    f.task = spec_.task;
    node_.SendFrame(to, std::move(f));
  }
}

void Outbound::Resend(const std::vector<uint32_t>& partitions, NodeId to, const std::function<bool()>& cancelled) {
  if (!retain_) throw std::logic_error("exchange " + spec_.key.ToString() + ": output was not retained");
  Frame final;
  final.kind = FrameKind::kFinal;
  final.key = spec_.key;
  final.sender = node_.self();
  final.attempt = spec_.attempt;
  final.task = spec_.task;
  std::unique_lock<std::mutex> lock(mutex_);
  auto& d = destinations_[to];
  d.lost = false;
  for (auto p : partitions) spec_.owners.at(p) = to;
  for (auto p : partitions) {
    for (size_t i = 0; i < retained_[p].size(); ++i) {
      auto view = retained_[p][i]->Load();
      auto payload = std::make_shared<const std::string>(reinterpret_cast<const char*>(view.data), view.size);
      while (!TrySendLocked(to, p, payload, retained_rows_[p][i], false, lock)) {
        CheckLocked();
        if (cancelled && cancelled()) throw std::runtime_error("exchange " + spec_.key.ToString() + ": cancelled");
        credit_arrived_.wait_for(lock, std::chrono::milliseconds(10));
      }
    }
    final.counts.push_back(counts_[p]);
  }
  lock.unlock();
  node_.SendFrame(to, std::move(final));
}

void Outbound::Cancel(const std::string& why, bool tell_receivers) {
  std::vector<dd::InterruptState> waiting;
  std::vector<NodeId> tell;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool first = error_.empty();
    if (first) error_ = why;
    for (auto& [n, d] : destinations_) {
      for (auto& w : d.waiting) waiting.push_back(w);
      d.waiting.clear();
      if (first && tell_receivers && !d.lost && n != node_.self()) tell.push_back(n);
    }
  }
  credit_arrived_.notify_all();
  Wake(waiting);
  for (auto to : tell) {
    Frame abort;
    abort.kind = FrameKind::kAbort;
    abort.key = spec_.key;
    abort.sender = node_.self();
    abort.attempt = spec_.attempt;
    abort.task = spec_.task;
    abort.error = why;
    node_.SendFrame(to, std::move(abort));
  }
}

void Outbound::OnCredit(NodeId from, uint64_t bytes) {
  std::vector<dd::InterruptState> waiting;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& d = destinations_[from];
    d.granted = true;
    d.credit += static_cast<int64_t>(bytes);
    // the first grant (the window) arrives before anything was in flight
    d.in_flight = std::max<int64_t>(0, d.in_flight - static_cast<int64_t>(bytes));
    waiting.swap(d.waiting);
  }
  credit_arrived_.notify_all();
  Wake(waiting);
}

void Outbound::OnPeerLost(NodeId peer) {
  std::vector<dd::InterruptState> waiting;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = destinations_.find(peer);
    if (it == destinations_.end()) return;
    // Sends to it now only retain: the coordinator re-sends to a replacement (Resend). Credit is dropped.
    it->second.lost = true;
    it->second.credit = 0;
    it->second.in_flight = 0;
    waiting.swap(it->second.waiting);
  }
  credit_arrived_.notify_all();
  Wake(waiting);
}

uint64_t Outbound::max_in_flight() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return max_in_flight_;
}
uint64_t Outbound::rows_sent() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return rows_sent_;
}
uint64_t Outbound::retained_bytes() const {
  std::lock_guard<std::mutex> lock(mutex_);
  uint64_t total = 0;
  for (auto& part : retained_)
    for (auto& s : part) total += s->size();
  return total;
}
bool Outbound::retained_evicted_any() const {
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto& part : retained_)
    for (auto& s : part)
      if (s->evicted()) return true;
  return false;
}

// ---------------------------------------------------------------------------------------------------------------
// Inbound

Inbound::Inbound(ExchangeNode& node, ExchangeKey key) : node_(node), key_(std::move(key)) {}

Inbound::~Inbound() { StopFetch(); }

NodeId Inbound::SelfLocked() const { return spec_.object ? spec_.object->consumer : node_.self(); }

void Inbound::StartFetch() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!spec_.object || fetcher_.joinable()) return;
  fetcher_ = std::thread([this, route = spec_.object, spec = spec_] { FetchObjects(route, spec, *this, stop_fetch_); });
}

void Inbound::StopFetch() {
  stop_fetch_ = true;
  if (fetcher_.joinable() && fetcher_.get_id() != std::this_thread::get_id()) fetcher_.join();
}

void Inbound::Open(ExchangeSpec spec) {
  std::vector<Frame> finals;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (opened_) return;
    spec_ = std::move(spec);
    opened_ = true;
    for (uint32_t p = 0; p < spec_.partitions; ++p) {
      if (spec_.owners[p] != SelfLocked()) continue;
      auto& part = partitions_[p];
      for (auto s : spec_.senders) part.senders.try_emplace(s);
    }
    finals.swap(early_finals_);
    for (const auto& d : early_data_) LandLocked(d);
    early_data_.clear();
  }
  for (auto& f : finals) OnFinal(f.sender, f);
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto& [p, part] : partitions_) CheckCompleteLocked(p);
  WakeLocked();
}

void Inbound::WakeLocked() {
  changed_.notify_all();
  Wake(waiting_);
}

void Inbound::LandLocked(const Landed& d) {
  rows_ += d.rows;
  bytes_ += d.bytes;
  auto& part = partitions_[d.partition];
  if (spec_.commit_on_final) {
    // Kept with its attempt until one attempt of the slot commits; rows of any other attempt are dropped.
    auto& slot = part.slots[d.task >= 0 ? static_cast<NodeId>(d.task) : d.from];
    const std::pair<NodeId, uint32_t> id{d.from, d.attempt};
    auto& a = slot.attempts[id];
    if ((slot.committed && *slot.committed != id) || a.dead) {
      ++discarded_;
      return;
    }
    a.rows += d.rows;
    a.batches += 1;
    a.frames.push_back(d.stored);
    return;
  }
  auto& s = part.senders[d.from];
  s.rows += d.rows;
  s.batches += 1;
  part.frames.push_back(d.stored);
}

void Inbound::OnData(NodeId from, Frame& frame) {
  if (frame.format != node_.format_) {
    // Written by another version of the server: not read. The exchange fails here, and the
    // sender is told, so its producer stops.
    const std::string why = "node " + node_.NodeName(from) + " sent rows in the payload format " + frame.format.ToString() +
                            " and node " + node_.NodeName(node_.self()) + " reads " + node_.format_.ToString() +
                            ": the two nodes run different versions of the server (is an upgrade of the cluster under way?); "
                            "run the statement again when they run the same";
    Fail(why);
    if (from != node_.self() && !spec_.object) {
      Frame abort;
      abort.kind = FrameKind::kAbort;
      abort.key = key_;
      abort.sender = node_.self();
      abort.error = why;
      node_.SendFrame(from, std::move(abort));
    }
    return;
  }
  // Land first (a copy into the buffer pool, possibly evicting older frames), then give the credit back.
  Landed landed{from, frame.partition, frame.rows, frame.bytes(), frame.attempt, frame.task,
                std::make_shared<StoredBytes>(node_.manager_, *frame.payload)};
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!opened_) {
      // Before the spec is known (whether attempts are kept apart): held as landed, filed at Open.
      early_data_.push_back(std::move(landed));
    } else {
      LandLocked(landed);
      WakeLocked();
    }
  }
  if (from != node_.self() && !spec_.object) {
    Frame credit;
    credit.kind = FrameKind::kCredit;
    credit.key = key_;
    credit.sender = from;
    credit.credit = frame.bytes();
    node_.SendFrame(from, std::move(credit));
  }
}

void Inbound::OnFinal(NodeId from, const Frame& frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!opened_) {
    early_finals_.push_back(frame);
    return;
  }
  if (spec_.commit_on_final) {
    const NodeId slot_id = frame.task >= 0 ? static_cast<NodeId>(frame.task) : from;
    const std::pair<NodeId, uint32_t> id{from, frame.attempt};
    for (const auto& c : frame.counts) {
      auto& part = partitions_[c.partition];
      auto& slot = part.slots[slot_id];
      auto& a = slot.attempts[id];
      if (slot.committed || a.dead) continue;  // decided already, or this attempt ended
      if (a.rows != c.rows || a.batches != c.batches) {
        // A complete attempt whose rows did not all arrive is a fault of the transport, not of the attempt:
        // the exchange fails, as without attempts.
        if (error_.empty())
          error_ = "exchange " + key_.ToString() + " partition " + std::to_string(c.partition) + ": node " +
                   node_.NodeName(from) + " (attempt " + std::to_string(frame.attempt) + ") sent " +
                   std::to_string(c.rows) + " rows in " + std::to_string(c.batches) + " batches, node " +
                   node_.NodeName(node_.self()) + " received " + std::to_string(a.rows) + " rows in " +
                   std::to_string(a.batches) + " batches";
        continue;
      }
      // The first complete attempt wins: its rows become readable, every other attempt's go.
      slot.committed = id;
      for (auto& frame_bytes : a.frames) part.frames.push_back(std::move(frame_bytes));
      a.frames.clear();
      for (auto& [other, b] : slot.attempts) {
        if (other == id) continue;
        discarded_ += b.frames.size();
        b.frames.clear();
      }
      CheckCompleteLocked(c.partition);
    }
    WakeLocked();
    return;
  }
  for (const auto& c : frame.counts) {
    auto& part = partitions_[c.partition];
    auto& s = part.senders[from];
    s.final = c;
    CheckCompleteLocked(c.partition);
  }
  WakeLocked();
}

bool Inbound::OnAttemptAbort(NodeId from, const Frame& frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!opened_ || !spec_.commit_on_final) return false;
  const NodeId slot_id = frame.task >= 0 ? static_cast<NodeId>(frame.task) : from;
  for (auto& [p, part] : partitions_) {
    auto& a = part.slots[slot_id].attempts[{from, frame.attempt}];
    a.dead = true;
    discarded_ += a.frames.size();
    a.frames.clear();
  }
  WakeLocked();
  return true;
}

void Inbound::CheckCompleteLocked(uint32_t p) {
  auto& part = partitions_[p];
  if (part.complete || !error_.empty()) return;
  if (spec_.commit_on_final) {
    // Every sender slot has committed one attempt.
    for (auto s : spec_.senders) {
      auto it = part.slots.find(s);
      if (it == part.slots.end() || !it->second.committed) return;
    }
    part.complete = true;
    return;
  }
  for (auto& [node, s] : part.senders)
    if (!s.final) return;
  for (auto& [node, s] : part.senders) {
    if (s.final->rows != s.rows || s.final->batches != s.batches) {
      error_ = "exchange " + key_.ToString() + " partition " + std::to_string(p) + ": " +
               (spec_.object ? "task " + std::to_string(node) + " wrote " : "node " + node_.NodeName(node) + " sent ") + std::to_string(s.final->rows) + " rows in " + std::to_string(s.final->batches) +
               " batches, " + (spec_.object ? "consumer " + std::to_string(SelfLocked()) + " read "
                                            : "node " + node_.NodeName(node_.self()) + " received ") + std::to_string(s.rows) +
               " rows in " + std::to_string(s.batches) + " batches";
      return;
    }
  }
  part.complete = true;
}

void Inbound::OnPeerLost(NodeId peer, const std::string& why) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (spec_.object) return;  // no node sends to it: its senders are tasks writing to object storage
  if (spec_.commit_on_final) {
    // The peer's uncommitted attempts end; the coordinator runs the slot again elsewhere (or fails the exchange).
    for (auto& [p, part] : partitions_)
      for (auto& [slot_id, slot] : part.slots)
        for (auto& [id, a] : slot.attempts)
          if (id.first == peer && !(slot.committed && *slot.committed == id)) {
            a.dead = true;
            discarded_ += a.frames.size();
            a.frames.clear();
          }
    WakeLocked();
    return;
  }
  for (auto& [p, part] : partitions_) {
    auto it = part.senders.find(peer);
    if (it != part.senders.end() && !it->second.final && error_.empty())
      error_ = "exchange " + key_.ToString() + " partition " + std::to_string(p) + ": node " + node_.NodeName(peer) +
               " was lost before its final frame" + (why.empty() ? std::string() : ": " + why);
  }
  WakeLocked();
}

void Inbound::Fail(const std::string& why) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (error_.empty()) error_ = why;
  WakeLocked();
}

uint32_t Inbound::NewReader() {
  std::lock_guard<std::mutex> lock(mutex_);
  return ++readers_;  // 0 is the reader of a caller that asks for none
}

Inbound::Next Inbound::Take(const std::vector<uint32_t>& partitions, std::shared_ptr<StoredBytes>& frame,
                            const dd::InterruptState* waker, uint32_t reader) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!error_.empty()) throw std::runtime_error(error_);
  bool all_complete = opened_;
  for (auto p : partitions) {
    auto& part = partitions_[p];
    auto& taken = part.taken[reader];
    if (taken < part.frames.size()) {
      frame = part.frames[taken++];
      return Next::kFrame;
    }
    if (!part.complete) all_complete = false;
  }
  if (all_complete) return Next::kFinished;
  if (waker) waiting_.push_back(*waker);
  return Next::kBlocked;
}

void Inbound::WaitComplete(const std::vector<uint32_t>& partitions, const std::function<bool()>& cancelled) {
  std::unique_lock<std::mutex> lock(mutex_);
  while (true) {
    if (!error_.empty()) throw std::runtime_error(error_);
    bool done = opened_;
    for (auto p : partitions) done = done && partitions_[p].complete;
    if (done) return;
    if (cancelled && cancelled()) throw std::runtime_error("exchange " + key_.ToString() + ": cancelled");
    changed_.wait_for(lock, std::chrono::milliseconds(10));
  }
}

void Inbound::WaitChange(std::chrono::milliseconds timeout) {
  std::unique_lock<std::mutex> lock(mutex_);
  changed_.wait_for(lock, timeout);
}

bool Inbound::Complete(uint32_t partition) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = partitions_.find(partition);
  return it != partitions_.end() && it->second.complete;
}

std::vector<uint32_t> Inbound::OwnedPartitions() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<uint32_t> out;
  for (uint32_t p = 0; p < spec_.partitions; ++p)
    if (spec_.owners[p] == SelfLocked()) out.push_back(p);
  return out;
}
uint64_t Inbound::rows_received() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return rows_;
}
uint64_t Inbound::bytes_received() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return bytes_;
}
uint64_t Inbound::discarded_frames() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return discarded_;
}
uint64_t Inbound::evicted_frames() const {
  std::lock_guard<std::mutex> lock(mutex_);
  uint64_t n = 0;
  for (auto& [p, part] : partitions_)
    for (auto& f : part.frames) n += f->evicted() ? 1 : 0;
  return n;
}

// ---------------------------------------------------------------------------------------------------------------
// ExchangeNode

ExchangeNode::ExchangeNode(Transport& transport, dd::BufferManager* manager, ExchangeOptions options)
    : transport_(transport), manager_(manager), options_(options) {}

ExchangeNode::~ExchangeNode() = default;

std::shared_ptr<Outbound> ExchangeNode::OpenOutbound(const ExchangeSpec& spec, bool retain) {
  if (spec.owners.size() != spec.partitions) throw std::invalid_argument("exchange spec: owners != partitions");
  std::shared_ptr<Outbound> out(new Outbound(*this, spec, retain));
  std::vector<std::pair<NodeId, uint64_t>> early;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto peer : lost_) out->OnPeerLost(peer);
    auto [it, inserted] = outbound_.emplace(spec.key, out);
    if (!inserted) return it->second;
    auto e = early_credit_.find(spec.key);
    if (e != early_credit_.end()) {
      early = std::move(e->second);
      early_credit_.erase(e);
    }
  }
  for (auto& [from, bytes] : early) out->OnCredit(from, bytes);
  return out;
}

std::shared_ptr<Inbound> ExchangeNode::InboundFor(const ExchangeKey& key) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto& slot = inbound_[key];
  if (!slot) slot.reset(new Inbound(*this, key));
  return slot;
}

std::shared_ptr<Inbound> ExchangeNode::OpenInbound(const ExchangeSpec& spec) {
  auto in = InboundFor(spec.key);
  in->Open(spec);
  if (spec.object) {
    in->StartFetch();  // no credits: the rows are read from object storage
    return in;
  }
  bool owns = false;
  for (auto o : spec.owners) owns = owns || o == self();
  if (owns) {
    std::set<NodeId> granted(spec.senders.begin(), spec.senders.end());
    if (spec.commit_on_final) granted.insert(spec.attempt_nodes.begin(), spec.attempt_nodes.end());
    for (auto s : granted) {
      if (s == self()) continue;
      Frame credit;
      credit.kind = FrameKind::kCredit;
      credit.key = spec.key;
      credit.sender = s;
      credit.credit = options_.credit_window_bytes;
      SendFrame(s, std::move(credit));
    }
  }
  return in;
}

void ExchangeNode::GrantAttempt(const ExchangeKey& key, NodeId node) {
  if (node == self()) return;
  Frame credit;
  credit.kind = FrameKind::kCredit;
  credit.key = key;
  credit.sender = node;
  credit.credit = options_.credit_window_bytes;
  SendFrame(node, std::move(credit));
}

std::shared_ptr<Inbound> ExchangeNode::FindInbound(const ExchangeKey& key) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = inbound_.find(key);
  return it == inbound_.end() ? nullptr : it->second;
}

std::shared_ptr<Outbound> ExchangeNode::FindOutbound(const ExchangeKey& key) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = outbound_.find(key);
  return it == outbound_.end() ? nullptr : it->second;
}

void ExchangeNode::Release(const ExchangeKey& key) {
  std::lock_guard<std::mutex> lock(mutex_);
  outbound_.erase(key);
  inbound_.erase(key);
  early_credit_.erase(key);
}

void ExchangeNode::SendFrame(NodeId to, Frame frame) {
  if (to == self()) {
    OnFrame(to, std::move(frame));
    return;
  }
  transport_.Send(to, std::move(frame));
}

void ExchangeNode::OnFrame(NodeId from, Frame frame) {
  switch (frame.kind) {
    case FrameKind::kData:
      InboundFor(frame.key)->OnData(from, frame);
      break;
    case FrameKind::kFinal:
      InboundFor(frame.key)->OnFinal(from, frame);
      break;
    case FrameKind::kCredit: {
      std::shared_ptr<Outbound> out;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = outbound_.find(frame.key);
        if (it == outbound_.end()) {
          early_credit_[frame.key].emplace_back(from, frame.credit);
          break;
        }
        out = it->second;
      }
      out->OnCredit(from, frame.credit);
      break;
    }
    case FrameKind::kAbort: {
      const std::string why = "node " + NodeName(from) + ": " + frame.error;
      if (auto in = FindInbound(frame.key)) {
        if (!in->OnAttemptAbort(from, frame)) in->Fail(why);
      }
      if (auto out = FindOutbound(frame.key)) out->Cancel(why, false);
      break;
    }
  }
}

void ExchangeNode::OnPeerBack(NodeId peer) {
  std::lock_guard<std::mutex> lock(mutex_);
  lost_.erase(peer);
}

void ExchangeNode::OnPeerLost(NodeId peer, const std::string& why) {
  std::vector<std::shared_ptr<Outbound>> outs;
  std::vector<std::shared_ptr<Inbound>> ins;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    lost_.insert(peer);
    for (auto& [k, o] : outbound_) outs.push_back(o);
    for (auto& [k, i] : inbound_) ins.push_back(i);
  }
  for (auto& o : outs) o->OnPeerLost(peer);
  for (auto& i : ins) i->OnPeerLost(peer, why);
}

}  // namespace hardcharger::exchange
