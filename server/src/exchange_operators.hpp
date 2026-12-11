// DuckDB operators of the push-based exchange (see exchange.hpp for the node-level pieces).
//
//   PhysicalExchangeSink   parallel sink at the end of a producing pipeline: per thread, per chunk, hash the keys
//                          once and scatter rows into per-partition buffers; a buffer becomes a frame at
//                          `frame_bytes` and goes to its owner under byte credits. Out of credit, Sink/Combine
//                          return BLOCKED with the task's interrupt state (the thread goes back to the scheduler).
//                          The statement keeps its result columns and answers no rows.
//   LogicalExchangeSink    the logical node the planner inserts (LogicalExtensionOperator; CreatePlan builds the
//                          physical sink over the child's plan).
//   hardcharger_exchange_scan(statement, exchange)
//                          parallel table function over the partitions this node owns, reading frames as they
//                          land (parks the task with a taskless BLOCKED async result; waits on a condition in
//                          synchronous mode). Finishes when every sender's final frame is in and counts match.
//
// How stage SQL reaches the sink without a new statement form: the planner registers the sink's spec on the node
// (RegisterSink), sets `hardcharger_exchange_sink = '<statement>/<exchange>'` on the stage's session and runs the
// stage SELECT; an OptimizerExtension wraps the optimized plan's root in a LogicalExchangeSink. A planner that
// builds logical plans itself can call WrapInExchangeSink directly.
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"

#include "exchange.hpp"

namespace duckdb {
class ClientContext;
class DatabaseInstance;
class LogicalOperator;
}  // namespace duckdb

namespace hardcharger::exchange {

struct SinkSpec {
  ExchangeSpec exchange;
  std::vector<duckdb::idx_t> keys;     // key columns, positions in the stage's output
  uint64_t frame_bytes = 1ull << 20;   // a partition's buffer becomes a frame at this size
  uint64_t thread_buffer_bytes = 8ull << 20;  // per thread: past it the largest buffer is sent early
  bool retain = true;                  // keep output until Release (re-send to a replacement receiver)
  // Every row goes to every partition (one per receiving node), not to the one its keys' hash names.
  bool broadcast = false;
  // When set, the stage's statement is the one whose text carries this (FeedMarker): nothing else the session
  // runs is taken for it, and a statement that carries it with other columns than the exchange's fails.
  std::string marker;
  // A hash exchange's runtime filter of the keys it sends (cluster_runtime_filter.hpp), of `filter_bytes` bytes
  // (0: none): built beside the sending from the hashes the partitioning computes anyway (they are
  // hash(k0, k1, ...) of the key columns, as SQL's hash() gives), rows with a NULL key left out, its words in the
  // buffer pool (it passes every row when the pool cannot give them). Handed to `filter_done` once every row is
  // in it, before the final frames go: nullopt when no row had all its keys.
  uint64_t filter_bytes = 0;
  std::function<void(std::optional<std::string>)> filter_done;
};

// What the text of the one statement that feeds `key` carries, as an alias: SELECT * FROM (...) AS <marker>.
std::string FeedMarker(const ExchangeKey& key);

// The id (cluster_stages.hpp) a node keeps the runtime filter of the keys it sent into a hash exchange under
// (SinkSpec::filter_bytes): one row, column f, a filter BLOB or NULL (no keys); the caller's, like any stage.
inline std::string SinkFilterId(const ExchangeKey& key) { return key.statement + "-f" + std::to_string(key.exchange); }

// Makes `node` this database's exchange node: registers the optimizer hook, the
// `hardcharger_exchange_sink` setting and the hardcharger_exchange_scan table function. Call once per database.
void AttachExchange(duckdb::DatabaseInstance& database, ExchangeNode* node);
void DetachExchange(duckdb::DatabaseInstance& database);
ExchangeNode* ExchangeNodeOf(duckdb::DatabaseInstance& database);

// The access gate. `SET hardcharger_exchange_sink` (any scope), the optimizer hook that reads it, and
// hardcharger_exchange_scan work only on a connection the server itself marked as a stage session of the
// statement the exchange belongs to (a ClientContextState: no SQL can create one). Everyone else, the
// administrator included, is refused with kExchangeRefusal naming the entry point.
void AuthorizeExchangeStage(duckdb::ClientContext& context, const std::string& statement);
bool ExchangeStageAuthorized(duckdb::ClientContext& context, const std::string& statement);
// Throws duckdb::PermissionException unless authorized.
void RequireExchangeStage(duckdb::ClientContext& context, const std::string& statement, const std::string& what);

// The spec a later `SET hardcharger_exchange_sink = '<key>'` statement will use.
void RegisterSink(duckdb::DatabaseInstance& database, const SinkSpec& spec);
void UnregisterSink(duckdb::DatabaseInstance& database, const ExchangeKey& key);
// Whether a statement was wrapped in the registered sink (it sent, or failed sending). `unlike`, when given, is
// set to the columns of a statement of the stage's session that was not wrapped because they were not the
// exchange's.
bool SinkStarted(duckdb::DatabaseInstance& database, const ExchangeKey& key, std::string* unlike = nullptr);

// For the session that plans a statement: hardcharger_exchange_scan of `key` binds there to these columns, so
// the stages that read the exchange can be bound before any node runs one. Such a scan never runs (it throws).
// Only server code declares one; ForgetPlannedExchanges takes a statement's away when its plan is made.
void DeclarePlannedExchange(duckdb::ClientContext& context, const ExchangeKey& key,
                            const duckdb::vector<duckdb::LogicalType>& types, const std::vector<std::string>& names);
void ForgetPlannedExchanges(duckdb::ClientContext& context, const std::string& statement);

// A column's type as a stage's claim carries it: exactly the type (nested types, decimals, aggregate states),
// which its SQL spelling does not always give back. Throws when the text is not one.
std::string TypeToWire(const duckdb::LogicalType& type);
duckdb::LogicalType TypeFromWire(const std::string& text);

// Wraps an optimized plan in an exchange sink (for a planner that builds the plan itself).
duckdb::unique_ptr<duckdb::LogicalOperator> WrapInExchangeSink(duckdb::unique_ptr<duckdb::LogicalOperator> plan,
                                                               const SinkSpec& spec, ExchangeNode* node);

}  // namespace hardcharger::exchange
