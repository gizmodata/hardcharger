// What one Ranger audit event says: an access decision, as the plan check makes it and the
// session completes it (who, which statement). RangerAuditSink sends it.
#pragma once

#include <cstdint>
#include <string>

#include "authz/ranger/evaluator.hpp"

namespace hardcharger::authz::ranger {

// One access decision, one audit document.
struct AuditEvent {
  int64_t event_time_ms = 0;
  std::string user;
  Resource resource;         // as checked; a column request's last part lists the columns
  std::string access_type;   // select, create_table, ... (the service definition's access type)
  std::string action;        // the privilege as Hardcharger names it: SELECT, CREATE TABLE
  bool allowed = false;
  int64_t policy_id = -1;    // the deciding policy; -1: none (denied by default, or before Ranger)
  int64_t policy_version = 0;
  std::string reason;        // why, when Ranger did not decide (a native limit), or "as the owner of view v"
  std::string session_id;
  std::string client_ip;
  std::string request_data;  // the statement, as the log may show it (LoggableSql)
  int64_t repo_type = -1;    // the service definition's id in Ranger Admin (PolicySet::service_def_id)
};

}  // namespace hardcharger::authz::ranger
