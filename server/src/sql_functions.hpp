// The server's SQL functions, registered once on the instance's catalog through the v2
// C API:
//
//   HARDCHARGER_USER(), _ROLE(), _VERSION(), _CURRENT_SESSION(), _CURRENT_INSTANCE(),
//   _CURRENT_CLUSTER(), _INSTRUMENTATION_ENABLED(), _INSTRUMENTATION_CATALOG(),
//   _INSTRUMENTATION_SCHEMA(); is_role_active(name) and session_attribute(name), which
//   answer as a row or masking policy's calls do; table functions hardcharger_settings(),
//   hardcharger_sessions(), hardcharger_metrics(), and access control's introspection
//   (hardcharger_grants(), _role_members(), _roles(), _users(), _policies(),
//   _effective_privileges([user_name]); authz/introspection.hpp).
//
// They answer for the session whose statement is being bound: DuckDB binds a statement
// on the thread that runs it, and the engine marks that thread with its session.
#pragma once

#include <string>
#include <vector>

#include <duckdb_v2.h>

namespace hardcharger {

struct Runtime;

void RegisterSqlFunctions(duckdb_v2_connection_handle connection, Runtime& runtime);

// Whether an error says a node of the cluster could not be reached at all (killed, frozen past
// cluster_node_timeout_seconds, cut off, draining), as against an error the statement raised.
bool ClusterNodeUnreachable(const std::string& error);
// The node an error that ClusterNodeUnreachable accepts says was lost (the one it names last,
// where the error began), among `nodes` and other than `self`; none when it names none.
std::vector<std::string> ClusterLostNodeNamedIn(const std::string& error, const std::vector<std::string>& nodes,
                                                const std::string& self);

}  // namespace hardcharger
