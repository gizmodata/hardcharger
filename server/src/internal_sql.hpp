// SQL generated for distributed execution, with large literal payloads carried as binds.
#pragma once
#include <boost/json.hpp>
#include <duckdb_v2.h>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace hardcharger {
struct InternalStatement {
  InternalStatement(std::string text) : sql(std::move(text)) {}
  std::string sql;
  std::stop_token cancellation;  // local execution owning this peer request, never serialized
  int profile_mode = -1;  // inherit the worker default unless the caller requests capture or overrides it
  boost::json::value parameters;  // named scalar binds; null when none
  // Byte positions in the bound SQL, captured while the session can tokenize.
  // A replacement can run on a pump thread with no access to that connection.
  std::vector<std::size_t> node_calls;
  std::string PinnedSql(const std::string& node) const;
};
// Token-aware: filenames in scan arguments/assignment predicates, COPY destinations,
// registration lists, and nested SQL arguments of distributed helpers. Never user SQL.
InternalStatement BindInternalSql(duckdb_v2_connection_handle connection, std::string_view sql);
// Bounded, redacted parameter snapshots for distribution metadata (not execution).
boost::json::array InternalParameters(const InternalStatement& statement);
constexpr std::size_t kInternalSqlLimit = 100000;
}  // namespace hardcharger
