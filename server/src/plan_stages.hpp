// A placed plan's exchanges between nodes and the stages around them, as the node that runs the statement
// describes them to the nodes (exchange_stage.hpp opens a session for each). Plain data: the planner's adapter
// fills it (cluster_placement.cc), the engine runs it.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace hardcharger {

// An exchange is numbered by the stage that feeds it.
struct PlanExchange {
  uint32_t number = 0;
  bool broadcast = false;   // every row to every node; otherwise each row to the node its keys' hash names
  bool from_nodes = true;   // fed by a task on every node; otherwise by the asking node alone
  std::vector<uint64_t> keys;             // the hash keys' positions among the feeding stage's columns
  std::vector<std::string> types, names;  // the feeding stage's columns, the types as DuckDB writes them
  // A hash exchange whose sink also builds a runtime filter of the keys it sends, of this many bytes (0: none);
  // each node keeps its own under SinkFilterId (exchange_operators.hpp) for the statement's coordinator to merge.
  uint64_t filter_bytes = 0;
};
struct PlanStage {
  int id = 0;
  bool on_nodes = true;             // one task per node; otherwise one on the asking node
  std::vector<PlanExchange> in;     // the exchanges it reads
  std::optional<PlanExchange> out;  // the one it feeds
};
}  // namespace hardcharger
