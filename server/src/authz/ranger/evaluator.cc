#include "authz/ranger/evaluator.hpp"

#include <algorithm>
#include <map>
#include <sstream>

namespace hardcharger::authz::ranger {

namespace {

// Each resource's parent in the service definition (servicedef-hardcharger.json).
const std::map<std::string, std::string>& Parents() {
  static const std::map<std::string, std::string> kParents = {{"catalog", ""},        {"schema", "catalog"},
                                                              {"table", "schema"},    {"column", "table"},
                                                              {"sequence", "schema"}, {"table_function", ""}};
  return kParents;
}

// The access types "all" stands for: every one but execute (EXECUTE is never part of ALL).
bool AccessMatches(const PolicyItem& item, const std::string& access) {
  if (access == kAnyAccess) return !item.accesses.empty();
  if (item.accesses.contains(access)) return true;
  return access != "execute" && item.accesses.contains("all");
}

bool Covers(const PolicyItem& item, const Subject& subject, const std::string& owner) {
  return item.Covers(subject.user, subject.groups, subject.roles, owner);
}

// The items' verdict for the subject and access. `honour_conditions`: an item with conditions
// this service does not evaluate counts (deny items, allow exceptions: they only take access
// away) or does not (allow items, deny exceptions: they would give it).
bool AnyItem(const std::vector<PolicyItem>& items, const Subject& subject, const std::string& access,
             const std::string& owner, bool count_unsupported) {
  for (const auto& item : items) {
    if (item.unsupported_conditions && !count_unsupported) continue;
    if (AccessMatches(item, access) && Covers(item, subject, owner)) return true;
  }
  return false;
}

std::string Describe(const Policy& policy) {
  return "Ranger policy " + std::to_string(policy.id) + (policy.name.empty() ? "" : " (" + policy.name + ")");
}

// The access types the allow items of `policies` could give (for a listing: any of them).
std::set<std::string> CandidateAccesses(const std::vector<const Policy*>& policies) {
  static const std::vector<std::string> kAllButExecute = {
      "select",        "insert",          "update",        "delete",      "create_table",   "create_view",
      "create_schema", "drop_table",      "drop_view",     "drop_schema", "alter_table",    "alter_view",
      "create_macro",  "drop_macro",      "create_type",   "drop_type",   "create_trigger", "drop_trigger",
      "usage",         "create_sequence", "drop_sequence", "maintain"};
  std::set<std::string> out;
  for (const Policy* policy : policies) {
    for (const auto& item : policy->allow) {
      for (const auto& access : item.accesses) {
        if (access == "all") {
          out.insert(kAllButExecute.begin(), kAllButExecute.end());
        } else {
          out.insert(access);
        }
      }
    }
  }
  return out;
}

// One access decided over the policies that match the request, in Ranger's order.
Decision Decide(const std::vector<const Policy*>& matched, const std::string& access, const Subject& subject,
                const std::string& owner, int64_t now_ms, const Resource& resource) {
  for (const bool override_pass : {true, false}) {
    std::optional<Decision> allow, deny;
    for (const Policy* policy : matched) {
      if (policy->override_priority != override_pass) continue;
      if (!policy->unusable.empty()) {
        // A refusal of the server's own (PolicySet::refused, id 0) says why in its own words.
        deny = Decision{false, policy->id, policy->version,
                        policy->id == 0 ? "refused: " + policy->unusable
                                        : Describe(*policy) + " cannot be enforced (" + policy->unusable + ")"};
        continue;
      }
      // A schedule it can read and that is not running now: the policy does not apply.
      if (!policy->unsupported_schedule && !policy->InEffect(now_ms)) continue;
      if (AnyItem(policy->deny, subject, access, owner, true) &&
          !AnyItem(policy->deny_exceptions, subject, access, owner, false)) {
        deny = Decision{false, policy->id, policy->version, "denied by " + Describe(*policy)};
        continue;
      }
      const bool may_allow = !policy->unsupported_schedule && !policy->unsupported_conditions;
      if (may_allow && AnyItem(policy->allow, subject, access, owner, false) &&
          !AnyItem(policy->allow_exceptions, subject, access, owner, true)) {
        if (!allow) allow = Decision{true, policy->id, policy->version, "allowed by " + Describe(*policy)};
      } else if (policy->deny_all_else) {
        deny = Decision{false, policy->id, policy->version, "denied by " + Describe(*policy) + " (deny all else)"};
      }
    }
    if (deny) return *deny;
    if (allow) return *allow;
  }
  return Decision{false, -1, 0, "no Ranger policy allows " + access + " on " + resource.ToString()};
}

}  // namespace

std::string Resource::ToString() const {
  std::string out;
  for (const auto& [name, value] : parts) out += (out.empty() ? "" : ", ") + name + "=" + value;
  return out;
}

std::string AccessTypeOf(Privilege privilege) {
  std::string name = PrivilegeName(privilege);
  for (char& c : name) c = c == ' ' ? '_' : static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
  return name;
}

MappedRequest MapRequest(const ObjectPath& object, ObjectType type, Privilege privilege) {
  MappedRequest out;
  out.access_type = AccessTypeOf(privilege);
  auto& parts = out.resource.parts;
  if (privilege == Privilege::kExecute || type == ObjectType::kTableFunction) {
    parts = {{"table_function", object.object_name}};
    return out;
  }
  const auto schema_level = [&](const std::vector<std::string>& path) {
    parts = {{"catalog", object.catalog}};
    if (!path.empty()) parts.emplace_back("schema", SchemaPathText(path));
  };
  switch (privilege) {
    case Privilege::kCreateSchema: {
      std::vector<std::string> parent = object.schema_path;
      if (!parent.empty()) parent.pop_back();
      schema_level(parent);
      return out;
    }
    case Privilege::kDropSchema:
    case Privilege::kCreateTable:
    case Privilege::kCreateView:
    case Privilege::kCreateMacro:
    case Privilege::kDropMacro:
    case Privilege::kCreateType:
    case Privilege::kDropType:
    case Privilege::kCreateTrigger:
    case Privilege::kDropTrigger:
    case Privilege::kCreateSequence:
      schema_level(object.schema_path);
      return out;
    case Privilege::kUsage:
    case Privilege::kDropSequence:
      schema_level(object.schema_path);
      if (type == ObjectType::kSequence && !object.object_name.empty())
        parts.emplace_back("sequence", object.object_name);
      return out;
    default:  // select, insert, update, delete, maintain, alter/drop of a table or view
      schema_level(object.schema_path);
      if (!object.object_name.empty() && type != ObjectType::kSchema) parts.emplace_back("table", object.object_name);
      return out;
  }
}

MatchScope Match(const ResourceSet& policy, const Resource& request, const std::string& user) {
  std::set<std::string> named;
  bool policy_stops_above = false;
  for (const auto& [name, value] : request.parts) {
    named.insert(name);
    auto matcher = policy.find(name);
    if (matcher == policy.end()) {
      policy_stops_above = true;
      continue;
    }
    if (policy_stops_above) return MatchScope::kNone;  // a gap: another hierarchy
    if (!matcher->second.Matches(value, user)) return MatchScope::kNone;
  }
  // What the policy names below (or beside) the request.
  bool all_below = true;
  bool any_below = false;
  for (const auto& [name, matcher] : policy) {
    if (named.contains(name)) continue;
    if (policy_stops_above) return MatchScope::kNone;
    // It must hang under the request's resource: its parents lead to the request's lowest
    // level through levels the policy also names.
    std::string parent = Parents().count(name) ? Parents().at(name) : std::string();
    while (!parent.empty() && !named.contains(parent) && policy.contains(parent)) {
      parent = Parents().count(parent) ? Parents().at(parent) : std::string();
    }
    if (request.parts.empty() || parent != request.parts.back().first) return MatchScope::kNone;
    any_below = true;
    all_below = all_below && matcher.MatchesAll();
  }
  if (policy_stops_above) return MatchScope::kDescendant;
  if (!any_below) return MatchScope::kSelf;
  return all_below ? MatchScope::kSelfAndAllDescendants : MatchScope::kAncestor;
}

Subject Evaluator::SubjectFor(const std::string& user, const std::vector<std::string>& idp_groups,
                              const std::set<std::string>& extra_roles) const {
  Subject subject;
  subject.user = user;
  subject.groups.insert(idp_groups.begin(), idp_groups.end());
  if (set_ && !user.empty()) {
    const auto stored = set_->GroupsOf(user);
    subject.groups.insert(stored.begin(), stored.end());
  }
  if (set_) subject.roles = set_->RolesOf(user, subject.groups);
  subject.roles.insert(extra_roles.begin(), extra_roles.end());
  return subject;
}

Decision Evaluator::Access(const Resource& resource, const std::string& access_type, const Subject& subject,
                           const std::string& owner, int64_t now_ms) const {
  if (!set_) {
    return Decision{false, -1, 0,
                    "no Ranger policies are held (Ranger Admin has not answered and there is no policy cache)"};
  }
  const bool listing = access_type == kAnyAccess;
  std::vector<const Policy*> matched;
  // Access policies, and row filter and mask policies that cannot be enforced: a table they
  // were meant to filter or mask is not read unfiltered or unmasked.
  const auto consider = [&](const Policy& policy) {
    for (const auto& set : policy.resources) {
      const MatchScope scope = Match(set, resource, subject.user);
      const bool hit = listing ? scope != MatchScope::kNone
                               : scope == MatchScope::kSelf || scope == MatchScope::kSelfAndAllDescendants;
      if (hit) {
        matched.push_back(&policy);
        return;
      }
    }
  };
  for (const auto& policy : set_->access_policies()) consider(policy);
  // What the server refuses whole (security zones, restricting tag policies): the resource
  // and everything under it, for listings too. Not what is above it: a catalog holding a
  // zoned schema is still decided by the service's policies.
  for (const auto& policy : set_->refused()) {
    for (const auto& set : policy.resources) {
      const MatchScope scope = Match(set, resource, subject.user);
      if (scope == MatchScope::kSelf || scope == MatchScope::kSelfAndAllDescendants ||
          scope == MatchScope::kDescendant) {
        matched.push_back(&policy);
        break;
      }
    }
  }
  for (const auto* list : {&set_->row_filter_policies(), &set_->mask_policies()}) {
    for (const auto& policy : *list) {
      if (policy.unusable.empty()) continue;
      // What it names, and what is under it: a row filter's table and each of its columns,
      // a mask's column. Not what is above it (creating a table in its schema).
      for (const auto& set : policy.resources) {
        const MatchScope scope = Match(set, resource, subject.user);
        if (scope == MatchScope::kSelf || scope == MatchScope::kSelfAndAllDescendants ||
            scope == MatchScope::kDescendant) {
          matched.push_back(&policy);
          break;
        }
      }
    }
  }
  if (!listing) return Decide(matched, access_type, subject, owner, now_ms, resource);

  // A listing: allowed when any access its matching policies could give is allowed. An
  // unusable policy among them refuses the listing too.
  for (const Policy* policy : matched) {
    if (!policy->unusable.empty()) return Decide({policy}, access_type, subject, owner, now_ms, resource);
  }
  Decision last{false, -1, 0, "no Ranger policy allows any access on " + resource.ToString()};
  for (const auto& access : CandidateAccesses(matched)) {
    Decision decision = Decide(matched, access, subject, owner, now_ms, resource);
    if (decision.allowed) return decision;
    if (decision.policy_id >= 0) last = decision;
  }
  return last;
}

namespace {

// The first covering item of `policies` (row filter or mask policies) for a resource at
// `request`'s level, in Ranger's order.
std::optional<Evaluator::Shown> FirstShown(const std::vector<Policy>& policies, bool masks, const Resource& request,
                                           const Subject& subject, const std::string& owner, int64_t now_ms) {
  for (const bool override_pass : {true, false}) {
    for (const auto& policy : policies) {
      if (policy.override_priority != override_pass) continue;
      bool matched = false;
      for (const auto& set : policy.resources) {
        const MatchScope scope = Match(set, request, subject.user);
        matched = matched || scope == MatchScope::kSelf || scope == MatchScope::kSelfAndAllDescendants;
      }
      if (!matched) continue;
      if (!policy.unusable.empty()) return Evaluator::Shown{&policy, 0, true, {}, false};
      // A schedule it can read that is not running now: the policy does not apply.
      if (!policy.unsupported_schedule && !policy.InEffect(now_ms)) continue;
      const bool uncertain_policy = policy.unsupported_schedule || policy.unsupported_conditions;
      const auto& items = masks ? policy.masks : policy.row_filters;
      for (size_t i = 0; i < items.size(); ++i) {
        const PolicyItem& item = items[i];
        if (!item.accesses.empty() && !item.accesses.contains("select") && !item.accesses.contains("all")) continue;
        if (!item.Covers(subject.user, subject.groups, subject.roles, owner)) continue;
        Evaluator::Shown shown{&policy, i, false, {}, false};
        if (masks) {
          shown.none = item.mask_type == "MASK_NONE";
          shown.expression = item.mask_type == "MASK_NULL" ? "NULL" : item.mask_expression;
        } else {
          shown.none = item.row_filter.empty();
          shown.expression = item.row_filter;
        }
        // What this service cannot be sure of narrows, never widens.
        if ((uncertain_policy || item.unsupported_conditions) && shown.none) continue;
        return shown;
      }
    }
  }
  return std::nullopt;
}

}  // namespace

std::optional<Evaluator::Shown> Evaluator::RowFilter(const Resource& table, const Subject& subject,
                                                     const std::string& owner, int64_t now_ms) const {
  if (!set_) return std::nullopt;  // nothing is readable without policies anyway
  return FirstShown(set_->row_filter_policies(), false, table, subject, owner, now_ms);
}

std::optional<Evaluator::Shown> Evaluator::Mask(const Resource& column, const Subject& subject,
                                                const std::string& owner, int64_t now_ms) const {
  if (!set_) return std::nullopt;
  return FirstShown(set_->mask_policies(), true, column, subject, owner, now_ms);
}

std::vector<std::string> Evaluator::NamedMaskColumns(const Resource& table, const std::string& user) const {
  std::set<std::string> columns;
  if (!set_) return {};
  for (const auto& policy : set_->mask_policies()) {
    for (const auto& set : policy.resources) {
      auto column = set.find("column");
      if (column == set.end() || column->second.excludes()) continue;
      ResourceSet above = set;
      above.erase("column");
      if (Match(above, table, user) != MatchScope::kSelf) continue;
      for (const auto& value : column->second.values()) {
        if (value.find_first_of("*?") == std::string::npos && value.find("{USER}") == std::string::npos) {
          columns.insert(value);
        }
      }
    }
  }
  return {columns.begin(), columns.end()};
}

std::string Evaluator::Fingerprint(const Subject& subject) const {
  if (!set_) return "none";
  std::ostringstream out;
  out << "user=" << subject.user;
  for (const auto& group : subject.groups) out << "|g:" << group;
  for (const auto& role : subject.roles) out << "|r:" << role;
  const auto names = [&](const PolicyItem& item) {
    if (item.any_user || item.owner || item.users.contains(subject.user) || item.groups.contains("public")) return true;
    for (const auto& group : subject.groups) {
      if (item.groups.contains(group)) return true;
    }
    for (const auto& role : subject.roles) {
      if (item.roles.contains(role)) return true;
    }
    return false;
  };
  // A refusal by why and where: a tag moving to another table changes the fingerprint.
  for (const auto& policy : set_->refused()) {
    out << "|x:" << policy.name;
    for (const auto& resources : policy.resources) {
      for (const auto& [name, matcher] : resources) {
        out << ";" << name << (matcher.excludes() ? "!=" : "=");
        for (const auto& value : matcher.values()) out << value << ",";
      }
    }
  }
  for (const auto* list : {&set_->access_policies(), &set_->row_filter_policies(), &set_->mask_policies()}) {
    for (const auto& policy : *list) {
      bool relevant = !policy.unusable.empty();
      for (const auto* items : {&policy.allow, &policy.deny, &policy.allow_exceptions, &policy.deny_exceptions,
                                &policy.masks, &policy.row_filters}) {
        for (const auto& item : *items) relevant = relevant || names(item);
      }
      if (relevant) out << "|p:" << policy.id << "@" << policy.version;
    }
  }
  return out.str();
}

std::string PolicyLabel(const Policy& policy) {
  return "ranger:" + std::to_string(policy.id) + (policy.name.empty() ? "" : " " + policy.name);
}

std::optional<std::string> ResourceValues(const ResourceSet& resources, const std::string& name) {
  const auto found = resources.find(name);
  if (found == resources.end()) return std::nullopt;
  std::string text;
  for (const auto& value : found->second.values()) text += (text.empty() ? "" : ",") + value;
  return found->second.excludes() ? "NOT " + text : text;
}

std::string ResourceText(const ResourceSet& resources) {
  static const char* const kOrder[] = {"catalog", "schema", "table", "column", "sequence", "table_function"};
  std::string text;
  const auto add = [&](const std::string& name) {
    if (auto values = ResourceValues(resources, name)) text += (text.empty() ? "" : ", ") + name + "=" + *values;
  };
  for (const char* name : kOrder) add(name);
  for (const auto& [name, matcher] : resources) {  // any the service definition does not have
    if (std::find(std::begin(kOrder), std::end(kOrder), name) == std::end(kOrder)) add(name);
  }
  return text;
}

std::string ItemText(const PolicyItem& item, const std::string& what) {
  std::string who;
  const auto add = [&](const std::string& part) { who += (who.empty() ? "" : "; ") + part; };
  const auto names = [&](const char* kind, const std::set<std::string>& set) {
    if (set.empty()) return;
    std::string list;
    for (const auto& n : set) list += (list.empty() ? "" : ",") + n;
    add(std::string(kind) + " " + list);
  };
  names("users", item.users);
  names("groups", item.groups);
  names("roles", item.roles);
  if (item.owner) add("{OWNER}");
  if (item.any_user) add("{USER}");
  return (who.empty() ? std::string("nobody") : who) + ": " + what;
}

std::string ShownText(const PolicyItem& item, bool mask) {
  if (mask) return item.mask_type + (item.mask_expression.empty() ? "" : " " + item.mask_expression);
  return item.row_filter.empty() ? std::string("(no filter)") : item.row_filter;
}

}  // namespace hardcharger::authz::ranger
