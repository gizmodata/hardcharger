// Apache Ranger's policies for one Hardcharger service, as downloaded from Ranger Admin and
// compiled for evaluation: access, row-filter and data-mask policies, Ranger's roles, and its
// user-to-group map. Immutable once built; a new download builds a new PolicySet.
//
// Nothing here depends on DuckDB or Arrow: policy SQL is checked through the validator the
// caller passes (authz::ValidatePolicySql in the server), so this layer can be tested alone.
// What a policy means for one request (match scopes, deny over allow, priorities) is the
// evaluator's (evaluator.hpp); this file answers "does this value match", "is this policy in
// effect now", and "who is in which group and role".
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace hardcharger::authz::ranger {

// The documents Ranger Admin serves a plugin, as JSON text. `roles` and `user_store` may be
// empty (an older Ranger Admin that has no such endpoint); `tags` is downloaded only when
// PolicySet::NeedsTags says the policies need it, and is empty otherwise.
struct Downloads {
  std::string policies;    // ServicePolicies: /service/plugins/.../policies/download/{service}
  std::string roles;       // RangerRoles: /service/roles/.../download/{service}
  std::string user_store;  // RangerUserStore: /service/xusers/.../download/{service}
  std::string tags;        // ServiceTags: /service/tags/.../download/{service}
};

// Checks one SQL expression a policy carries: a row filter (mask_parameter empty), or a mask
// body in which `mask_parameter` stands for the column. nullopt when it may be used, else why
// not.
using PolicySqlValidator =
    std::function<std::optional<std::string>(const std::string& sql, const std::string& mask_parameter)>;

// The identifier a mask body's column is written as when it is validated and applied: Ranger's
// {col} placeholder is replaced by it.
inline constexpr const char* kMaskParameter = "ranger_col";

enum class PolicyType { kAccess = 0, kDataMask = 1, kRowFilter = 2 };

// One resource of a policy (catalog, schema, table, ...): the values it names, matched as the
// service definition says (wildcards * and ?, case-insensitively), or everything but them.
class ResourceMatcher {
 public:
  ResourceMatcher(std::vector<std::string> values, bool excludes);

  // Does `value` (as the request names it) match, for the request's `user` ({USER})?
  bool Matches(const std::string& value, const std::string& user) const;
  // Does it match every value ("*" and not excluded)?
  bool MatchesAll() const { return all_ && !excludes_; }
  bool excludes() const { return excludes_; }
  const std::vector<std::string>& values() const { return values_; }

 private:
  std::vector<std::string> values_;  // folded
  bool excludes_ = false;
  bool all_ = false;  // one of the values is "*"
};

// A policy's resources, by resource name. A policy has one such set, or several (Ranger's
// additionalResources), any of which it covers.
using ResourceSet = std::map<std::string, ResourceMatcher>;

// One policy item: who (users, groups, roles), and what (access types), plus what the item
// carries for its policy type.
struct PolicyItem {
  std::set<std::string> accesses;  // access types the item allows (or denies); "all" kept as is
  std::set<std::string> users;
  std::set<std::string> groups;  // "public" is everyone
  std::set<std::string> roles;
  bool owner = false;     // {OWNER} among the users: the resource's owner
  bool any_user = false;  // {USER} among the users: whoever asks
  // The item has conditions this service does not evaluate (its service definition declares
  // none). The evaluator treats such an item as never matching an allow and always matching
  // a deny.
  bool unsupported_conditions = false;
  // Data mask items: the mask type (MASK_HASH, CUSTOM, ...) and the mask body, with {col} as
  // kMaskParameter; empty body with MASK_NULL (NULL) and MASK_NONE (no mask).
  std::string mask_type;
  std::string mask_expression;
  // Row filter items: the filter expression; empty for none.
  std::string row_filter;

  // Is `user`, holding `groups` and `roles`, one of the item's principals? `owner_name`: the
  // resource's owner, when known.
  bool Covers(const std::string& user, const std::set<std::string>& groups, const std::set<std::string>& roles,
              const std::string& owner_name = "") const;
};

struct Policy {
  int64_t id = 0;
  std::string name;
  int64_t version = 0;
  PolicyType type = PolicyType::kAccess;
  bool override_priority = false;  // policyPriority 1 (OVERRIDE) over 0 (NORMAL)
  bool deny_all_else = false;      // isDenyAllElse: what the policy does not allow on its resources is denied
  bool audit = true;               // isAuditEnabled
  std::vector<ResourceSet> resources;
  std::vector<PolicyItem> allow;
  std::vector<PolicyItem> deny;
  std::vector<PolicyItem> allow_exceptions;
  std::vector<PolicyItem> deny_exceptions;
  std::vector<PolicyItem> masks;        // dataMaskPolicyItems, in order
  std::vector<PolicyItem> row_filters;  // rowFilterPolicyItems, in order
  // Conditions on the policy itself that this service does not evaluate: treated as for items.
  bool unsupported_conditions = false;
  // validitySchedules: [start, end) in ms since the epoch (0: open-ended). Empty: always.
  std::vector<std::pair<int64_t, int64_t>> schedules;
  // A schedule this service cannot read (recurrences, an unknown time zone): the policy is in
  // effect for its denies and not for its allows, as with unsupported conditions.
  bool unsupported_schedule = false;
  // Not empty: why this policy cannot be enforced as written (an expression that does not
  // validate, an unknown resource or mask type). It is kept, not dropped, so the evaluator can
  // refuse access to its resources rather than act as if it did not exist.
  std::string unusable;

  // Is the policy in effect at `now_ms` by its schedules (an unsupported schedule: no)?
  bool InEffect(int64_t now_ms) const;
};

struct Role {
  std::string name;
  std::set<std::string> users;
  std::set<std::string> groups;
  std::set<std::string> roles;  // roles whose members are members of this one
};

class PolicySet {
 public:
  // Parses and compiles `downloads` for `service`. Throws std::invalid_argument when the
  // policies document is not a ServicePolicies document for `service`, or the roles or user
  // store document is malformed. A policy that cannot be enforced as written does not make it
  // throw: it is kept, marked unusable (Policy::unusable), and listed in warnings().
  static std::shared_ptr<const PolicySet> Build(const Downloads& downloads, const std::string& service,
                                                const PolicySqlValidator& validator);

  const std::string& service() const { return service_; }
  int64_t policy_version() const { return policy_version_; }
  int64_t role_version() const { return role_version_; }
  int64_t user_store_version() const { return user_store_version_; }
  int64_t tag_version() const { return tag_version_; }  // -1: no tag download
  // The service definition's id in Ranger Admin (serviceDef.id; -1 when not served): audit
  // events carry it as repoType.
  int64_t service_def_id() const { return service_def_id_; }
  const Downloads& downloads() const { return downloads_; }

  // Enabled policies of the service, in Ranger's order, by type.
  const std::vector<Policy>& access_policies() const { return access_; }
  const std::vector<Policy>& mask_policies() const { return masks_; }
  const std::vector<Policy>& row_filter_policies() const { return row_filters_; }
  // What this server cannot evaluate as Ranger would, so it refuses every access to it and to
  // everything under it: each resource of a security zone, and each resource carrying a tag
  // that a tag-based policy which denies, masks or filters names (every resource, when which
  // resources carry tags was not downloaded). Each is an unusable, override-priority Policy
  // whose id is 0 and whose name says why.
  const std::vector<Policy>& refused() const { return refused_; }
  const std::map<std::string, Role>& roles() const { return roles_; }
  // What could not be compiled as written, one line each, for the log.
  const std::vector<std::string>& warnings() const { return warnings_; }

  // Does this policy download (ServicePolicies JSON) have tag-based policies that take access
  // away, so that which resources carry tags must be downloaded too? False for text that is
  // not a policy download (Build reports that).
  static bool NeedsTags(const std::string& policies);

  // The user's groups in Ranger's user store (none when it is not known there).
  std::set<std::string> GroupsOf(const std::string& user) const;
  // The Ranger roles a user with `groups` holds: directly, through a group, or through a role
  // that is a member of another role (transitively).
  std::set<std::string> RolesOf(const std::string& user, const std::set<std::string>& groups) const;

 private:
  PolicySet() = default;

  std::string service_;
  int64_t policy_version_ = -1;
  int64_t role_version_ = -1;
  int64_t user_store_version_ = -1;
  int64_t tag_version_ = -1;
  int64_t service_def_id_ = -1;
  Downloads downloads_;
  std::vector<Policy> access_;
  std::vector<Policy> masks_;
  std::vector<Policy> row_filters_;
  std::vector<Policy> refused_;
  std::map<std::string, Role> roles_;
  std::map<std::string, std::set<std::string>> user_groups_;
  std::vector<std::string> warnings_;
};

// Ranger's validity schedule time ("2026/01/31 23:59:59") in `time_zone` ("" for this host's
// local time, "UTC", "GMT", or a fixed offset such as "GMT+05:30"), as ms since the epoch;
// nullopt when either can't be read.
std::optional<int64_t> ParseScheduleTime(const std::string& text, const std::string& time_zone);

// Matches `value` against a pattern with * (any run) and ? (any one character), both already
// folded the same way.
bool WildcardMatch(const std::string& pattern, const std::string& value);

}  // namespace hardcharger::authz::ranger
