// Capacity owned by one cluster port. All operations are short and never wait for a
// permit: the coordinator polls on its own thread, outside the serving node's engine pool.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "plan/cost.hpp"

namespace hardcharger {

inline constexpr const char* kAdmissionPath = "/hardcharger/cluster/v1/admission";
inline constexpr const char* kDevelopmentMemberPath = "/hardcharger/cluster/v1/admission/member";
inline constexpr const char* kExchangeAddressPath = "/hardcharger/cluster/v1/admission/exchange-address";
inline constexpr const char* kStageSpecPath = "/hardcharger/cluster/v1/admission/spec/";
inline constexpr const char* kDirectClusterSession = "hardcharger_direct_cluster_session";
inline constexpr const char* kAdmissionClaim = "hardcharger_admission";

// Only the coordinator may request a reduced grant. Once a peer has failed
// to answer, its replacement is already needed and we keep the full grant.
struct GatherRecovery {
  int required_slots = 0;         // includes mandatory spares, zero keeps the full reservation
  bool reserved = true;           // all requested slots were granted
  bool spare_if_reduced = false;  // the smaller grant covers one lost peer across all readers
  std::vector<std::string> unavailable;

  // A later peer can fail after the coordinator took its grant in node order.
  bool CanReplacePeer() const { return reserved || (spare_if_reduced && unavailable.empty()); }
};

// A snapshot taken under the grant lock. An older peer can queue the request
// without reporting either the limiting resource or the FIFO position.
struct AdmissionBlock {
  std::string resource = "capacity";
  int64_t ahead = -1;
  bool operator==(const AdmissionBlock&) const = default;
};

struct AdmissionWait {
  using Clock = std::chrono::steady_clock;
  std::chrono::seconds limit{300};
  Clock::duration elapsed{};
  std::function<void(const std::string&, int, const AdmissionBlock&)> report;
};

class ClusterPartBudget {
 public:
  using Clock = std::chrono::steady_clock;
  using Key = std::pair<std::string, std::string>;  // authenticated node, unique plan attempt
  static constexpr auto lease = std::chrono::seconds(60);

  explicit ClusterPartBudget(int capacity) : capacity_(capacity) {}

  // Membership is polled on an I/O thread. Count only actual worker pins,
  // including results that still occupy a slot after the grant was retired.
  int capacity() const { return capacity_; }
  int active() const { return active_.load(std::memory_order_relaxed); }

  // DuckDB's TemporaryMemoryManager targets 512 default blocks (128 MiB) per thread
  // for an operator state, capped at 1/16 of the engine limit. Keep at least the
  // measured spill floor per execution. Charge at most half the live engine pool
  // in these units: a worker can build a join and group its rows at the same time,
  // and scans, final reducers and independent local statements also pin blocks.
  static int64_t MemoryCapacity(int64_t engine_bytes, int32_t threads) {
    if (engine_bytes <= 0) return std::numeric_limits<int64_t>::max();
    const auto per_state = std::min(engine_bytes / 16, plan::kSpillFloorBytes * std::max(threads, 1));
    return engine_bytes / 2 / std::max(plan::kSpillFloorBytes, per_state);
  }

  // 200 granted, 202 queued, 409 expired or inconsistent, 422 could never fit.
  int Update(const Key& key, std::string_view action, int slots, Clock::time_point now = Clock::now(),
             int64_t memory_capacity = std::numeric_limits<int64_t>::max(), bool coordinator = false,
             GatherRecovery* recovery = nullptr, AdmissionBlock* blocked = nullptr) {
    std::unique_lock lock(mutex_);
    Sweep(now);
    auto it = entries_.find(key);
    if (action == "cancel") {
      if (it == entries_.end()) return 200;
      // Fence new workers before interrupting the ones already running. A
      // callback may itself drop a pin, so never invoke one under mutex_.
      auto cancellation = it->second.cancellation;
      Retire(it);
      lock.unlock();
      cancellation.request_stop();
      return 200;
    }
    if (action == "release") {
      if (it != entries_.end()) Retire(it);
      return 200;
    }
    if (action == "renew") {
      if (it == entries_.end() || !it->second.granted || it->second.closed) return 409;
      it->second.until = now + lease;
      return 200;
    }
    if (action != "acquire" || slots < 1 || slots > capacity_) return 422;
    if (it == entries_.end()) {
      it = entries_.emplace(key, Entry{slots, slots, int64_t{slots} + coordinator, now + lease}).first;
      try { queue_.push_back(key); }
      catch (...) { entries_.erase(it); throw; }
    }
    auto& entry = it->second;
    if (entry.closed || slots != entry.requested) return 409;
    entry.until = now + lease;
    // A wide plan that physically fits can use the engine on its own. Changing
    // memory_limit/threads affects new grants only, including one waiting at the head.
    if (!entry.granted && queue_.front() == key) {
      const auto fits = [&](int count, int64_t memory) {
        return count <= capacity_ - used_ && memory <= memory_capacity - used_memory_;
      };
      // Test both sizes under the same lock, at the same FIFO position. Never
      // count a missing peer as optional or lend a caller an uncharged pin.
      if (!fits(slots, entry.memory) && coordinator && recovery && recovery->unavailable.empty() &&
          recovery->required_slots > 0 && recovery->required_slots < slots &&
          fits(recovery->required_slots, int64_t{recovery->required_slots} + 1)) {
        entry.slots = recovery->required_slots;
        entry.memory = int64_t{entry.slots} + 1;
      }
      if (capacity_ - used_ < entry.slots || (used_memory_ && entry.memory > memory_capacity - used_memory_)) {
        if (blocked) *blocked = {capacity_ - used_ < entry.slots ? "slots" : "memory", 0};
        return 202;
      }
      used_ += entry.slots;
      used_memory_ += entry.memory;
      queue_.pop_front();
      entry.granted = true;
    }
    if (!entry.granted && blocked) {
      *blocked = {"fifo", std::find(queue_.begin(), queue_.end(), key) - queue_.begin()};
    }
    if (entry.granted && recovery) recovery->reserved = entry.slots == entry.requested;
    return entry.granted ? 200 : 202;
  }

  // A worker session pins one slot until its connection and result are finished. A
  // release/expired lease fences future opens, but a disconnected sender cannot free
  // the capacity of a worker that is still executing.
  std::shared_ptr<void> Pin(const Key& key, Clock::time_point now = Clock::now(), bool coordinator = false,
                            std::stop_token* cancellation = nullptr) {
    auto unpin = [this, key, coordinator](void*) {
      std::lock_guard lock(mutex_);
      auto it = entries_.find(key);
      if (coordinator) it->second.coordinator_active = false;
      else {
        --it->second.active;
        active_.fetch_sub(1, std::memory_order_relaxed);
        if (it->second.closed) --used_;
      }
      EraseIfIdle(it);
    };
    std::unique_lock lock(mutex_);
    Sweep(now);
    auto it = entries_.find(key);
    if (it == entries_.end() || !it->second.granted || it->second.closed) return {};
    auto& entry = it->second;
    if (coordinator) {
      if (entry.memory == entry.slots || entry.coordinator_active) return {};
      entry.coordinator_active = true;
    } else {
      if (entry.active == entry.slots) return {};
      if (cancellation) *cancellation = entry.cancellation.get_token();
      ++entry.active;
      active_.fetch_add(1, std::memory_order_relaxed);
    }
    lock.unlock();
    return std::shared_ptr<void>(this, std::move(unpin));
  }

 private:
  struct Entry {
    int requested;
    int slots;
    int64_t memory;
    Clock::time_point until;
    int active = 0;
    bool granted = false;
    bool closed = false;
    bool coordinator_active = false;
    std::stop_source cancellation{};
  };
  using Entries = std::map<Key, Entry>;

  // A result that outlives a release or a failed renewal can still pin working
  // data. Keep its whole memory charge until the last real local execution finishes.
  void EraseIfIdle(Entries::iterator it) {
    const auto& entry = it->second;
    if (entry.closed && entry.active == 0 && !entry.coordinator_active) {
      if (entry.granted) used_memory_ -= entry.memory;
      entries_.erase(it);
    }
  }

  void Retire(Entries::iterator it) {
    auto& entry = it->second;
    if (entry.closed) return;
    if (entry.granted) used_ -= entry.slots - entry.active;
    else std::erase(queue_, it->first);
    entry.closed = true;
    EraseIfIdle(it);
  }
  void Sweep(Clock::time_point now) {
    for (auto it = entries_.begin(); it != entries_.end();) {
      auto entry = it++;
      if (!entry->second.closed && entry->second.until <= now) Retire(entry);
    }
  }

  const int capacity_;
  std::atomic<int> active_{0};
  std::mutex mutex_;
  int used_ = 0;
  int64_t used_memory_ = 0;
  Entries entries_;
  std::deque<Key> queue_;
};

}  // namespace hardcharger
