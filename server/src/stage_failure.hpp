// A receiving stage can hear the sender's abort before the sender's SQL call returns.
#pragma once

#include "cluster.hpp"

#include <string_view>

namespace hardcharger {

enum class StageFailureKind { kStopped, kRelayed, kDirect };

inline StageFailureKind StageFailureOf(std::string_view error) {
  for (std::string_view prefix : {"execution_error: ", "Invalid Error: "}) {
    if (error.starts_with(prefix)) error.remove_prefix(prefix.size());
  }
  if (error.starts_with("statement_cancelled:") || error.starts_with("INTERRUPT Error:") ||
      error.starts_with("client_wait_abandoned: the statement was cancelled") ||
      error.starts_with("cancelled:") || error == "cancelled" || error == "fragment cancelled" ||
      error == "fragment cancelled before dispatch") return StageFailureKind::kStopped;

  // Abort frames arrive as "node <sender>: <reason>", optionally wrapped by the
  // outbound exchange. Peers on older versions can only say the producer stopped.
  if (error.starts_with("exchange ")) {
    const auto reason = error.find(": ");
    if (reason != std::string_view::npos) error.remove_prefix(reason + 2);
  }
  if (error == "cancelled") return StageFailureKind::kStopped;
  if (error.starts_with("node ")) {
    const auto separator = error.find(": ");
    if (separator != std::string_view::npos && error.substr(5, separator - 5).find(' ') == std::string_view::npos) {
      error.remove_prefix(separator + 2);
      if (error == "the producing statement ended before its final frame" ||
          (error.starts_with("stage ") && error.find(" sent nothing: ") != std::string_view::npos) ||
          error.starts_with("INTERRUPT Error:")) return StageFailureKind::kStopped;
      return StageFailureKind::kRelayed;
    }
  }
  return StageFailureKind::kDirect;
}

inline const NodeAnswer* FeedingStageFailure(const std::vector<NodeAnswer>& answers) {
  const NodeAnswer* best = nullptr;
  StageFailureKind kind = StageFailureKind::kStopped;
  for (const auto& answer : answers) {
    if (answer.error.empty()) continue;
    const auto candidate = StageFailureOf(answer.error);
    if (!best || candidate > kind || (candidate == kind && answer.stopped_siblings)) {
      best = &answer;
      kind = candidate;
    }
  }
  return best;
}

}  // namespace hardcharger
