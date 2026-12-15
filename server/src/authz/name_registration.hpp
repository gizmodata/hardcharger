#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace hardcharger::authz {

// First-start and ATTACH registration write in chunks. On a shared store a
// replica writing one name may have to refresh thousands of changed names
// before it can commit. If it loses to every chunk it repeats that work.
class NameRegistrationSchedule {
 public:
  using Clock = std::chrono::steady_clock;
  static constexpr std::size_t kMaxNames = 2000;

  explicit NameRegistrationSchedule(bool has_peer) : turns_left_(has_peer ? 1 : 0) {}

  std::size_t chunk_size() const { return chunk_size_; }

  // Returns the pause before another chunk. Only the successful attempt
  // measures the cost of this many names. Counting retries there can shrink
  // chunks on a busy store and cause still more competing commits.
  std::chrono::milliseconds AfterChunk(int64_t version, Clock::duration successful_attempt, Clock::duration total) {
    if (successful_attempt > kTarget) {
      chunk_size_ = std::max(kMinNames, chunk_size_ / 2);
    } else if (successful_attempt < kTarget / 2) {
      chunk_size_ = std::min(kMaxNames, chunk_size_ * 2);
    }

    // A live peer gets one opportunity even before it commits. A gap
    // between our own committed versions confirms competing writes. Offer
    // two pauses in that case. A writer using a stale snapshot can spend
    // the first on a failed attempt and need the next for its retry.
    if (previous_ != 0 && version - previous_ > 1) turns_left_ = 2;
    previous_ = version;
    if (!turns_left_) return kGap;

    // Retried work does count towards our turn. After one chunk's target
    // time, give another server as long as we spent, capped at two chunks.
    // Short pauses between successive chunks are outside this accounting.
    work_ += total;
    if (work_ < kTarget) return kGap;
    const auto pause = std::min(std::chrono::duration_cast<std::chrono::milliseconds>(work_), 2 * kTarget);
    work_ = Clock::duration::zero();
    --turns_left_;
    return pause;
  }

 private:
  static constexpr std::size_t kMinNames = 250;
  static constexpr auto kTarget = std::chrono::milliseconds(250);
  static constexpr auto kGap = std::chrono::milliseconds(50);
  int turns_left_;
  int64_t previous_ = 0;
  std::size_t chunk_size_ = kMaxNames;
  Clock::duration work_{};
};

}  // namespace hardcharger::authz
