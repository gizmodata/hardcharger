#include "authz/ranger/policy_set.hpp"

#include <boost/json.hpp>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <stdexcept>
#include <utility>

#include "authz/types.hpp"

namespace hardcharger::authz::ranger {

namespace json = boost::json;

namespace {

// The resources of the service definition (servicedef-hardcharger.json).
const std::set<std::string>& KnownResources() {
  static const std::set<std::string> kResources = {"catalog", "schema",   "table",
                                                   "column",  "sequence", "table_function"};
  return kResources;
}

// ---- tolerant JSON reading: Ranger sends null for what it has not set ----

const json::value* Field(const json::object& object, const char* name) {
  const json::value* value = object.if_contains(name);
  return value == nullptr || value->is_null() ? nullptr : value;
}

std::string String(const json::object& object, const char* name) {
  const json::value* value = Field(object, name);
  return value != nullptr && value->is_string() ? std::string(value->as_string()) : std::string();
}

int64_t Int(const json::object& object, const char* name, int64_t fallback) {
  const json::value* value = Field(object, name);
  if (value == nullptr) return fallback;
  if (value->is_int64()) return value->as_int64();
  if (value->is_uint64()) return static_cast<int64_t>(value->as_uint64());
  if (value->is_double()) return static_cast<int64_t>(value->as_double());
  return fallback;
}

bool Bool(const json::object& object, const char* name, bool fallback) {
  const json::value* value = Field(object, name);
  return value != nullptr && value->is_bool() ? value->as_bool() : fallback;
}

const json::array* Array(const json::object& object, const char* name) {
  const json::value* value = Field(object, name);
  return value != nullptr && value->is_array() ? &value->as_array() : nullptr;
}

const json::object* Object(const json::object& object, const char* name) {
  const json::value* value = Field(object, name);
  return value != nullptr && value->is_object() ? &value->as_object() : nullptr;
}

std::set<std::string> Strings(const json::object& object, const char* name) {
  std::set<std::string> out;
  if (const json::array* array = Array(object, name)) {
    for (const auto& item : *array) {
      if (item.is_string()) out.insert(std::string(item.as_string()));
    }
  }
  return out;
}

// RangerRole's members: [{"name": "alice", "isAdmin": false}, ...].
std::set<std::string> MemberNames(const json::object& object, const char* name) {
  std::set<std::string> out;
  if (const json::array* array = Array(object, name)) {
    for (const auto& item : *array) {
      if (item.is_object()) {
        if (auto member = String(item.as_object(), "name"); !member.empty()) out.insert(member);
      } else if (item.is_string()) {
        out.insert(std::string(item.as_string()));
      }
    }
  }
  return out;
}

json::object ParseObject(const std::string& text, const char* what) {
  boost::system::error_code error;
  json::value value = json::parse(text, error);
  if (error) throw std::invalid_argument(std::string(what) + " is not JSON: " + error.message());
  if (!value.is_object()) throw std::invalid_argument(std::string(what) + " is not a JSON object");
  return std::move(value.as_object());
}

// One resource set as Ranger names it outside a policy: {"catalog": ["*"], ...} in a security
// zone, {"catalog": {"values": ["*"], "isExcludes": false}, ...} in a tagged service resource.
// nullopt when this server cannot read it as one place in its hierarchies.
std::optional<ResourceSet> ReadResourceSet(const json::value& entry) {
  if (!entry.is_object() || entry.as_object().empty()) return std::nullopt;
  ResourceSet resource_set;
  for (const auto& [key, element] : entry.as_object()) {
    const std::string name(key);
    const json::array* values = nullptr;
    if (element.is_array()) {
      values = &element.as_array();
    } else if (element.is_object()) {
      // Everything but some values: refusing all of it would be broader than the refusal
      // means; refusing none of it, narrower. Neither is right, so it is unreadable.
      if (Bool(element.as_object(), "isExcludes", false)) return std::nullopt;
      values = Array(element.as_object(), "values");
    }
    if (!KnownResources().contains(name) || values == nullptr) return std::nullopt;
    std::vector<std::string> list;
    for (const auto& v : *values) {
      if (v.is_string()) list.emplace_back(v.as_string());
    }
    resource_set.emplace(name, ResourceMatcher(std::move(list), false));
  }
  // Top down without a gap (catalog, then schema, ...): otherwise it would match nothing.
  static const std::map<std::string, std::string> kParent = {
      {"schema", "catalog"}, {"table", "schema"}, {"column", "table"}, {"sequence", "schema"}};
  for (const auto& resource : resource_set) {
    const auto parent = kParent.find(resource.first);
    if (parent != kParent.end() && !resource_set.contains(parent->second)) return std::nullopt;
  }
  // One hierarchy: catalog-rooted, or a table function on its own.
  if (resource_set.contains("catalog") == resource_set.contains("table_function")) return std::nullopt;
  return resource_set;
}

// Does an enabled tag-based policy take access away (a deny, isDenyAllElse, a mask or a row
// filter)? One that only allows does not.
bool TakesAccessAway(const json::object& tag_policy) {
  if (!Bool(tag_policy, "isEnabled", true)) return false;
  const json::array* deny = Array(tag_policy, "denyPolicyItems");
  return Int(tag_policy, "policyType", 0) != 0 || (deny && !deny->empty()) || Bool(tag_policy, "isDenyAllElse", false);
}

std::string TagPolicyLabel(const json::object& tag_policy) {
  const std::string name = String(tag_policy, "name");
  return std::to_string(Int(tag_policy, "id", 0)) + (name.empty() ? "" : " (" + name + ")");
}

// A tag or resource id, which Ranger writes as a number in one place and a string in another.
std::string IdText(const json::value& id) {
  if (id.is_string()) return std::string(id.as_string());
  if (id.is_int64()) return std::to_string(id.as_int64());
  if (id.is_uint64()) return std::to_string(id.as_uint64());
  return {};
}

std::string Lower(std::string text) {
  for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}

std::string ReplaceAll(std::string text, const std::string& from, const std::string& to) {
  for (size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
    text.replace(at, from.size(), to);
  }
  return text;
}

// Days since 1970-01-01 of a proleptic Gregorian date (Howard Hinnant's days_from_civil).
int64_t DaysFromCivil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const auto yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

// "UTC", "GMT", "Etc/UTC", "Z" -> 0; "GMT+05:30", "UTC-8", "+0100" -> the offset in seconds.
std::optional<int64_t> FixedOffsetSeconds(const std::string& zone) {
  std::string rest = zone;
  for (const char* prefix : {"Etc/", "GMT", "UTC"}) {
    if (rest.rfind(prefix, 0) == 0) rest = rest.substr(std::char_traits<char>::length(prefix));
  }
  if (rest.empty() || rest == "Z") return 0;
  if (rest[0] != '+' && rest[0] != '-') return std::nullopt;
  const int sign = rest[0] == '-' ? -1 : 1;
  int hours = 0, minutes = 0;
  const std::string digits = rest.substr(1);
  char tail = 0;
  if (std::sscanf(digits.c_str(), "%d:%d%c", &hours, &minutes, &tail) == 2 ||
      (digits.size() == 4 && std::sscanf(digits.c_str(), "%2d%2d%c", &hours, &minutes, &tail) == 2) ||
      (digits.size() <= 2 && std::sscanf(digits.c_str(), "%d%c", &hours, &tail) == 1)) {
    if (hours > 14 || minutes > 59) return std::nullopt;
    return sign * (hours * 3600 + minutes * 60);
  }
  return std::nullopt;
}

class Compiler {
 public:
  Compiler(const PolicySqlValidator& validator, std::map<std::string, std::string> transformers,
           std::vector<std::string>& warnings)
      : validator_(validator), transformers_(std::move(transformers)), warnings_(warnings) {}

  std::optional<Policy> Compile(const json::object& in) {
    if (!Bool(in, "isEnabled", true)) return std::nullopt;
    Policy policy;
    policy.id = Int(in, "id", 0);
    policy.name = String(in, "name");
    policy.version = Int(in, "version", 0);
    const int64_t type = Int(in, "policyType", 0);
    if (type < 0 || type > 2) {
      Unusable(policy, "unknown policyType " + std::to_string(type));
      return policy;
    }
    policy.type = static_cast<PolicyType>(type);
    policy.override_priority = Int(in, "policyPriority", 0) > 0;
    policy.deny_all_else = Bool(in, "isDenyAllElse", false);
    policy.audit = Bool(in, "isAuditEnabled", true);

    if (const json::object* resources = Object(in, "resources")) AddResources(policy, *resources);
    if (const json::array* more = Array(in, "additionalResources")) {
      for (const auto& set : *more) {
        if (set.is_object()) AddResources(policy, set.as_object());
      }
    }
    if (policy.resources.empty() && policy.unusable.empty()) Unusable(policy, "the policy names no resources");

    if (const json::array* conditions = Array(in, "conditions"); conditions && !conditions->empty()) {
      policy.unsupported_conditions = true;
      Warn(policy,
           "has policy conditions, which this service does not evaluate: it denies as written but never "
           "allows");
    }
    ReadSchedules(policy, in);

    policy.allow = Items(policy, in, "policyItems");
    policy.deny = Items(policy, in, "denyPolicyItems");
    policy.allow_exceptions = Items(policy, in, "allowExceptions");
    policy.deny_exceptions = Items(policy, in, "denyExceptions");
    policy.masks = Items(policy, in, "dataMaskPolicyItems");
    policy.row_filters = Items(policy, in, "rowFilterPolicyItems");
    for (auto& item : policy.masks) CompileMask(policy, item);
    for (auto& item : policy.row_filters) CompileRowFilter(policy, item);
    return policy;
  }

 private:
  std::string Name(const Policy& policy) const {
    return "Ranger policy " + std::to_string(policy.id) + (policy.name.empty() ? "" : " (" + policy.name + ")");
  }
  void Warn(const Policy& policy, const std::string& message) { warnings_.push_back(Name(policy) + " " + message); }
  void Unusable(Policy& policy, const std::string& reason) {
    if (!policy.unusable.empty()) return;  // the first reason is the one reported
    policy.unusable = reason;
    warnings_.push_back(Name(policy) + " cannot be enforced (" + reason + "): access to its resources is refused");
  }

  void AddResources(Policy& policy, const json::object& resources) {
    ResourceSet set;
    for (const auto& [key, value] : resources) {
      const std::string name(key);
      // A resource it does not know makes the policy unusable; the ones it knows are kept,
      // so the policy still refuses access to them (a broader match, never a narrower one).
      if (!KnownResources().contains(name)) {
        Unusable(policy, "unknown resource '" + name + "'");
        continue;
      }
      if (!value.is_object()) {
        Unusable(policy, "resource '" + name + "' is not an object");
        continue;
      }
      const auto& resource = value.as_object();
      std::set<std::string> values = Strings(resource, "values");
      set.emplace(name, ResourceMatcher({values.begin(), values.end()}, Bool(resource, "isExcludes", false)));
    }
    if (!set.empty()) policy.resources.push_back(std::move(set));
  }

  void ReadSchedules(Policy& policy, const json::object& in) {
    const json::array* schedules = Array(in, "validitySchedules");
    if (schedules == nullptr) return;
    for (const auto& item : *schedules) {
      if (!item.is_object()) continue;
      const auto& schedule = item.as_object();
      if (const json::array* recurrences = Array(schedule, "recurrences"); recurrences && !recurrences->empty()) {
        policy.unsupported_schedule = true;
        Warn(policy,
             "has a recurring validity schedule, which this service does not evaluate: it denies as written "
             "but never allows");
        continue;
      }
      const std::string zone = String(schedule, "timeZone");
      int64_t start = 0, end = 0;
      bool readable = true;
      if (const std::string text = String(schedule, "startTime"); !text.empty()) {
        auto at = ParseScheduleTime(text, zone);
        readable = at.has_value();
        start = at.value_or(0);
      }
      if (const std::string text = String(schedule, "endTime"); readable && !text.empty()) {
        auto at = ParseScheduleTime(text, zone);
        readable = at.has_value();
        end = at.value_or(0);
      }
      if (!readable) {
        policy.unsupported_schedule = true;
        Warn(policy, "has a validity schedule this service cannot read (time zone '" + zone +
                         "'): it denies as written but never allows");
        continue;
      }
      policy.schedules.emplace_back(start, end);
    }
  }

  std::vector<PolicyItem> Items(Policy& policy, const json::object& in, const char* name) {
    std::vector<PolicyItem> items;
    const json::array* array = Array(in, name);
    if (array == nullptr) return items;
    for (const auto& value : *array) {
      if (!value.is_object()) continue;
      const auto& object = value.as_object();
      PolicyItem item;
      if (const json::array* accesses = Array(object, "accesses")) {
        for (const auto& access : *accesses) {
          if (!access.is_object() || !Bool(access.as_object(), "isAllowed", true)) continue;
          if (auto type = Lower(String(access.as_object(), "type")); !type.empty()) item.accesses.insert(type);
        }
      }
      for (const auto& user : Strings(object, "users")) {
        if (user == "{OWNER}") {
          item.owner = true;
        } else if (user == "{USER}") {
          item.any_user = true;
        } else {
          item.users.insert(user);
        }
      }
      item.groups = Strings(object, "groups");
      item.roles = Strings(object, "roles");
      if (const json::array* conditions = Array(object, "conditions"); conditions && !conditions->empty()) {
        item.unsupported_conditions = true;
        Warn(policy, std::string("has an item in ") + name +
                         " with conditions, which this service does not evaluate: it denies as written but never "
                         "allows");
      }
      if (const json::object* mask = Object(object, "dataMaskInfo")) {
        item.mask_type = String(*mask, "dataMaskType");
        item.mask_expression = String(*mask, "valueExpr");
        if (!String(*mask, "conditionExpr").empty()) Unusable(policy, "a mask's conditionExpr is not supported");
      }
      if (const json::object* filter = Object(object, "rowFilterInfo")) item.row_filter = String(*filter, "filterExpr");
      items.push_back(std::move(item));
    }
    return items;
  }

  void CompileMask(Policy& policy, PolicyItem& item) {
    if (item.mask_type.empty()) {
      Unusable(policy, "a mask item names no mask type");
      return;
    }
    if (item.mask_type == "MASK_NONE" || item.mask_type == "MASK_NULL") {
      item.mask_expression.clear();
      return;
    }
    std::string body;
    if (item.mask_type == "CUSTOM") {
      body = item.mask_expression;
      if (body.empty()) {
        Unusable(policy, "a CUSTOM mask has no expression");
        return;
      }
    } else if (auto transformer = transformers_.find(item.mask_type); transformer != transformers_.end()) {
      body = transformer->second;
    } else {
      Unusable(policy, "unknown mask type '" + item.mask_type + "'");
      return;
    }
    item.mask_expression = ReplaceAll(body, "{col}", kMaskParameter);
    if (auto error = validator_(item.mask_expression, kMaskParameter)) {
      Unusable(policy, "mask " + item.mask_type + " expression does not validate: " + *error);
    }
  }

  void CompileRowFilter(Policy& policy, PolicyItem& item) {
    if (item.row_filter.empty()) return;  // no filter for these principals
    if (auto error = validator_(item.row_filter, "")) {
      Unusable(policy, "row filter does not validate: " + *error);
    }
  }

  const PolicySqlValidator& validator_;
  std::map<std::string, std::string> transformers_;
  std::vector<std::string>& warnings_;
};

}  // namespace

// ---- ResourceMatcher ----

ResourceMatcher::ResourceMatcher(std::vector<std::string> values, bool excludes) : excludes_(excludes) {
  for (auto& value : values) {
    if (value == "*") all_ = true;
    // {USER} keeps its spelling: it is replaced by the request's user, then folded.
    values_.push_back(value.find("{USER}") != std::string::npos ? ReplaceAll(FoldIdentifier(value), "{user}", "{USER}")
                                                                : FoldIdentifier(value));
  }
}

bool ResourceMatcher::Matches(const std::string& value, const std::string& user) const {
  const std::string folded = FoldIdentifier(value);
  bool matched = all_;
  for (size_t i = 0; !matched && i < values_.size(); i++) {
    const std::string& pattern = values_[i];
    matched = pattern.find("{USER}") != std::string::npos
                  ? WildcardMatch(FoldIdentifier(ReplaceAll(pattern, "{USER}", user)), folded)
                  : WildcardMatch(pattern, folded);
  }
  return matched != excludes_;
}

bool WildcardMatch(const std::string& pattern, const std::string& value) {
  // Iterative glob with one backtrack point: linear in practice, no recursion.
  size_t p = 0, v = 0, star = std::string::npos, resume = 0;
  while (v < value.size()) {
    if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == value[v])) {
      p++;
      v++;
    } else if (p < pattern.size() && pattern[p] == '*') {
      star = p++;
      resume = v;
    } else if (star != std::string::npos) {
      p = star + 1;
      v = ++resume;
    } else {
      return false;
    }
  }
  while (p < pattern.size() && pattern[p] == '*') p++;
  return p == pattern.size();
}

// ---- PolicyItem / Policy ----

bool PolicyItem::Covers(const std::string& user, const std::set<std::string>& groups,
                        const std::set<std::string>& roles, const std::string& owner_name) const {
  if (any_user || users.contains(user)) return true;
  if (owner && !owner_name.empty() && owner_name == user) return true;
  if (this->groups.contains("public")) return true;
  for (const auto& group : groups) {
    if (this->groups.contains(group)) return true;
  }
  for (const auto& role : roles) {
    if (this->roles.contains(role)) return true;
  }
  return false;
}

bool Policy::InEffect(int64_t now_ms) const {
  if (unsupported_schedule) return false;
  if (schedules.empty()) return true;
  for (const auto& [start, end] : schedules) {
    if ((start == 0 || now_ms >= start) && (end == 0 || now_ms < end)) return true;
  }
  return false;
}

// ---- PolicySet ----

std::shared_ptr<const PolicySet> PolicySet::Build(const Downloads& downloads, const std::string& service,
                                                  const PolicySqlValidator& validator) {
  std::shared_ptr<PolicySet> set(new PolicySet());
  set->service_ = service;
  set->downloads_ = downloads;

  const json::object policies = ParseObject(downloads.policies, "the policy download");
  const std::string served = String(policies, "serviceName");
  if (served != service) {
    throw std::invalid_argument("the policy download is for service '" + served + "', not '" + service + "'");
  }
  set->policy_version_ = Int(policies, "policyVersion", -1);

  // The mask types' expressions come from the service definition Ranger Admin serves with the
  // policies, so a definition updated there is what is applied.
  std::map<std::string, std::string> transformers;
  if (const json::object* def = Object(policies, "serviceDef")) {
    set->service_def_id_ = Int(*def, "id", -1);
    if (const json::object* masking = Object(*def, "dataMaskDef")) {
      if (const json::array* types = Array(*masking, "maskTypes")) {
        for (const auto& type : *types) {
          if (!type.is_object()) continue;
          if (auto transformer = String(type.as_object(), "transformer"); !transformer.empty()) {
            transformers[String(type.as_object(), "name")] = transformer;
          }
        }
      }
    }
  }

  // A refusal: no access to `resources` or anything under them, whoever asks.
  const auto refuse = [&](std::vector<ResourceSet> resources, const std::string& why) {
    Policy policy;
    policy.id = 0;
    policy.name = why;
    policy.override_priority = true;
    policy.unusable = why;
    policy.resources = std::move(resources);
    set->refused_.push_back(std::move(policy));
  };
  // Both tops of the hierarchy: catalogs (and all under them) and table functions.
  const auto everything = [] {
    return std::vector<ResourceSet>{{{"catalog", ResourceMatcher({"*"}, false)}},
                                    {{"table_function", ResourceMatcher({"*"}, false)}}};
  };

  // Tag-based policies (from a tag service linked to this one). One that only allows is left
  // out: less access, never more. One that takes access away (a deny, isDenyAllElse, a mask or
  // a row filter) is not evaluated, so what it could reach is refused: each resource carrying a
  // tag it names, from the tag download, and everything under it. Ranger links a tag service
  // with an EXPIRES_ON deny policy to every new service, so with no tagged resources nothing is
  // refused. Without the tag download (none, or an older Ranger Admin), every resource is.
  if (const json::object* tags = Object(policies, "tagPolicies")) {
    if (const json::array* list = Array(*tags, "policies"); list && !list->empty()) {
      size_t allowing = 0;
      std::vector<std::pair<std::string, ResourceMatcher>> restricting;  // label, the tag types it names
      for (const auto& value : *list) {
        if (!value.is_object()) continue;
        const auto& tag_policy = value.as_object();
        if (!Bool(tag_policy, "isEnabled", true)) continue;
        if (!TakesAccessAway(tag_policy)) {
          allowing++;
          continue;
        }
        std::vector<std::string> types;
        bool excludes = false;
        const json::object* resources = Object(tag_policy, "resources");
        if (const json::object* tag = resources ? Object(*resources, "tag") : nullptr) {
          excludes = Bool(*tag, "isExcludes", false);
          if (const json::array* values = Array(*tag, "values")) {
            for (const auto& v : *values) {
              if (v.is_string()) types.emplace_back(v.as_string());
            }
          }
        }
        if (types.empty() && !excludes) types.emplace_back("*");  // names no tag: read as any
        restricting.emplace_back(TagPolicyLabel(tag_policy), ResourceMatcher(std::move(types), excludes));
      }
      if (allowing > 0) {
        set->warnings_.push_back(
            "Ranger tag-based policies are not enforced by this server: " + std::to_string(allowing) +
            " that only allow are ignored (what they allow is not allowed here)");
      }
      if (!restricting.empty()) {
        std::string labels;
        for (const auto& entry : restricting) labels += (labels.empty() ? "" : ", ") + entry.first;
        const std::string unevaluated = "which this server does not evaluate";
        if (downloads.tags.empty()) {
          const std::string why = "the service has tag-based policies that deny, mask or filter (tag policy " + labels +
                                  "), " + unevaluated + ", and which resources carry tags was not downloaded";
          refuse(everything(), why);
          set->warnings_.push_back("every resource is refused: " + why);
        } else {
          const json::object service_tags = ParseObject(downloads.tags, "the tag download");
          set->tag_version_ = Int(service_tags, "tagVersion", -1);
          std::map<std::string, std::string> tag_types;  // tag id -> type
          if (const json::object* by_id = Object(service_tags, "tags")) {
            for (const auto& [id, tag] : *by_id) {
              if (tag.is_object()) tag_types[std::string(id)] = String(tag.as_object(), "type");
            }
          }
          std::map<std::string, std::vector<std::string>> resource_tags;  // resource id -> tag ids
          if (const json::object* mapping = Object(service_tags, "resourceToTagIds")) {
            for (const auto& [resource, ids] : *mapping) {
              if (!ids.is_array()) continue;
              for (const auto& id : ids.as_array()) resource_tags[std::string(resource)].push_back(IdText(id));
            }
          }
          size_t tagged = 0;
          if (const json::array* resources = Array(service_tags, "serviceResources")) {
            for (const auto& value : *resources) {
              if (!value.is_object()) continue;
              const auto& resource = value.as_object();
              const json::value* id = Field(resource, "id");
              const auto carried = resource_tags.find(id ? IdText(*id) : std::string());
              if (carried == resource_tags.end()) continue;
              // The first restricting policy naming one of the resource's tags says why.
              std::string why;
              for (const auto& tag_id : carried->second) {
                const auto type = tag_types.find(tag_id);
                if (type == tag_types.end()) continue;
                for (const auto& [label, matcher] : restricting) {
                  if (!matcher.Matches(type->second, {})) continue;
                  why = "it carries Ranger tag '" + type->second + "', which tag policy " + label + " restricts, " +
                        unevaluated;
                  break;
                }
                if (!why.empty()) break;
              }
              if (why.empty()) continue;
              const json::value* elements = Field(resource, "resourceElements");
              auto resource_set = elements ? ReadResourceSet(*elements) : std::nullopt;
              if (!resource_set) {
                refuse(everything(), why + " (a tagged resource this server cannot read)");
                set->warnings_.push_back("every resource is refused: a tagged resource cannot be read (" + why + ")");
                continue;
              }
              refuse({std::move(*resource_set)}, why);
              tagged++;
            }
          }
          if (tagged > 0) {
            set->warnings_.push_back(std::to_string(tagged) +
                                     " tagged resources are refused: tag-based policies that deny, mask or filter "
                                     "(tag policy " +
                                     labels + ") name their tags, " + unevaluated);
          }
        }
      }
    }
  }

  // Security zones. Ranger decides a zone's resources by the zone's own policies only, which
  // this server does not evaluate: each zone resource, and everything under it, is refused.
  if (const json::object* zones = Object(policies, "securityZones")) {
    for (const auto& [zone_name, zone_value] : *zones) {
      const std::string zone(zone_name);
      const json::array* resources = zone_value.is_object() ? Array(zone_value.as_object(), "resources") : nullptr;
      const std::string why = "it is in Ranger security zone '" + zone + "', which this server does not evaluate";
      if (resources == nullptr || resources->empty()) {
        refuse(everything(), why + " (the zone names no resources this server can read)");
        set->warnings_.push_back("every resource is refused: security zone '" + zone + "' names no resources");
        continue;
      }
      for (const auto& entry : *resources) {
        auto resource_set = ReadResourceSet(entry);
        if (!resource_set) {
          refuse(everything(), why + " (a zone resource this server cannot read)");
          set->warnings_.push_back("every resource is refused: security zone '" + zone +
                                   "' has a resource this server cannot read");
          continue;
        }
        refuse({std::move(*resource_set)}, why);
      }
      set->warnings_.push_back("Ranger security zone '" + zone +
                               "' is not supported by this server: its resources are refused");
    }
  }

  Compiler compiler(validator, std::move(transformers), set->warnings_);
  if (const json::array* list = Array(policies, "policies")) {
    for (const auto& value : *list) {
      if (!value.is_object()) continue;
      auto policy = compiler.Compile(value.as_object());
      if (!policy) continue;
      switch (policy->type) {
        case PolicyType::kAccess:
          set->access_.push_back(std::move(*policy));
          break;
        case PolicyType::kDataMask:
          set->masks_.push_back(std::move(*policy));
          break;
        case PolicyType::kRowFilter:
          set->row_filters_.push_back(std::move(*policy));
          break;
      }
    }
  }

  if (!downloads.roles.empty()) {
    const json::object roles = ParseObject(downloads.roles, "the role download");
    set->role_version_ = Int(roles, "roleVersion", -1);
    if (const json::array* list = Array(roles, "rangerRoles")) {
      for (const auto& value : *list) {
        if (!value.is_object()) continue;
        const auto& object = value.as_object();
        Role role{String(object, "name"), MemberNames(object, "users"), MemberNames(object, "groups"),
                  MemberNames(object, "roles")};
        if (!role.name.empty()) set->roles_.emplace(role.name, std::move(role));
      }
    }
  }

  if (!downloads.user_store.empty()) {
    const json::object store = ParseObject(downloads.user_store, "the user store download");
    set->user_store_version_ = Int(store, "userStoreVersion", -1);
    if (const json::object* mapping = Object(store, "userGroupMapping")) {
      for (const auto& [user, groups] : *mapping) {
        if (!groups.is_array()) continue;
        auto& out = set->user_groups_[std::string(user)];
        for (const auto& group : groups.as_array()) {
          if (group.is_string()) out.insert(std::string(group.as_string()));
        }
      }
    }
  }
  return set;
}

bool PolicySet::NeedsTags(const std::string& policies) {
  boost::system::error_code error;
  const json::value value = json::parse(policies, error);
  if (error || !value.is_object()) return false;  // Build says what is wrong with it
  const json::object* tags = Object(value.as_object(), "tagPolicies");
  const json::array* list = tags ? Array(*tags, "policies") : nullptr;
  if (list == nullptr) return false;
  for (const auto& policy : *list) {
    if (policy.is_object() && TakesAccessAway(policy.as_object())) return true;
  }
  return false;
}

std::set<std::string> PolicySet::GroupsOf(const std::string& user) const {
  auto found = user_groups_.find(user);
  return found == user_groups_.end() ? std::set<std::string>{} : found->second;
}

std::set<std::string> PolicySet::RolesOf(const std::string& user, const std::set<std::string>& groups) const {
  std::set<std::string> held;
  for (const auto& [name, role] : roles_) {
    bool member = role.users.contains(user);
    for (auto group = groups.begin(); !member && group != groups.end(); ++group) member = role.groups.contains(*group);
    if (member) held.insert(name);
  }
  // A role listed among another's roles makes its members members of that one: to a fixed point.
  for (bool grew = true; grew;) {
    grew = false;
    for (const auto& [name, role] : roles_) {
      if (held.contains(name)) continue;
      for (const auto& member : role.roles) {
        if (held.contains(member)) {
          held.insert(name);
          grew = true;
          break;
        }
      }
    }
  }
  return held;
}

std::optional<int64_t> ParseScheduleTime(const std::string& text, const std::string& time_zone) {
  int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
  char tail = 0;
  if (std::sscanf(text.c_str(), "%d/%d/%d %d:%d:%d%c", &year, &month, &day, &hour, &minute, &second, &tail) != 6 ||
      month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 || second > 60) {
    return std::nullopt;
  }
  if (time_zone.empty()) {
    // As a Ranger plugin does: the host's own time zone.
    std::tm local{};
    local.tm_year = year - 1900;
    local.tm_mon = month - 1;
    local.tm_mday = day;
    local.tm_hour = hour;
    local.tm_min = minute;
    local.tm_sec = second;
    local.tm_isdst = -1;
    const std::time_t at = std::mktime(&local);
    if (at == static_cast<std::time_t>(-1)) return std::nullopt;
    return static_cast<int64_t>(at) * 1000;
  }
  const auto offset = FixedOffsetSeconds(time_zone);
  if (!offset) return std::nullopt;
  const int64_t seconds = DaysFromCivil(year, static_cast<unsigned>(month), static_cast<unsigned>(day)) * 86400 +
                          hour * 3600 + minute * 60 + second - *offset;
  return seconds * 1000;
}

}  // namespace hardcharger::authz::ranger
