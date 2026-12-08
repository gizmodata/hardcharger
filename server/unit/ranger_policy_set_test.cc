// Apache Ranger policy downloads compiled into a PolicySet (src/authz/ranger/policy_set.hpp):
// resource value matching, the three policy types, what makes a policy unusable, conditions
// and schedules, roles and the user store. Documents are shaped as Ranger Admin 2.x serves them.
#include "authz/ranger/policy_set.hpp"

#include <gtest/gtest.h>

#include <optional>
#include <stdexcept>
#include <string>

namespace {

using namespace hardcharger::authz::ranger;

// Accepts any expression but one holding "bad", so tests can make one fail.
std::optional<std::string> Validator(const std::string& sql, const std::string&) {
  if (sql.find("bad") != std::string::npos) return std::string("not an allowed expression");
  return std::nullopt;
}

const char* kServiceDef = R"J({"name": "hardcharger", "dataMaskDef": {"maskTypes": [
  {"itemId": 4, "name": "MASK_HASH", "transformer": "sha256({col})"},
  {"itemId": 5, "name": "MASK_NULL"},
  {"itemId": 6, "name": "MASK_NONE"},
  {"itemId": 13, "name": "CUSTOM"}]}})J";

std::string Policies(const std::string& policies, const std::string& extra = "") {
  return std::string(R"({"serviceName": "hc", "serviceId": 3, "policyVersion": 7, "serviceDef": )") + kServiceDef +
         R"(, "policies": [)" + policies + "]" + extra + "}";
}

std::shared_ptr<const PolicySet> Build(const std::string& policies, const std::string& roles = "",
                                       const std::string& users = "") {
  return PolicySet::Build({policies, roles, users}, "hc", Validator);
}

const char* kAccess = R"({"id": 1, "name": "sales read", "version": 2, "isEnabled": true, "policyType": 0,
  "resources": {"catalog": {"values": ["Lake"]}, "schema": {"values": ["sales*"]},
                "table": {"values": ["*"]}, "column": {"values": ["*"]}},
  "policyItems": [{"accesses": [{"type": "select", "isAllowed": true}, {"type": "insert", "isAllowed": false}],
                   "users": ["alice", "{OWNER}"], "groups": ["analysts"], "roles": [], "conditions": []}],
  "denyPolicyItems": [{"accesses": [{"type": "SELECT", "isAllowed": true}], "users": ["mallory"]}],
  "allowExceptions": [{"accesses": [{"type": "select", "isAllowed": true}], "users": ["{USER}"]}],
  "denyExceptions": []})";

}  // namespace

TEST(RangerWildcard, MatchesStarAndQuestionMark) {
  EXPECT_TRUE(WildcardMatch("*", ""));
  EXPECT_TRUE(WildcardMatch("sales*", "sales"));
  EXPECT_TRUE(WildcardMatch("sales*", "sales.emea"));
  EXPECT_TRUE(WildcardMatch("s?les", "sales"));
  EXPECT_TRUE(WildcardMatch("*a*b*", "xxaxxbxx"));
  EXPECT_FALSE(WildcardMatch("sales", "sales2"));
  EXPECT_FALSE(WildcardMatch("s?les", "sles"));
  EXPECT_FALSE(WildcardMatch("*a*b", "xxaxxbxxc"));
}

TEST(RangerResourceMatcher, FoldsCaseExcludesAndExpandsUser) {
  ResourceMatcher sales({"Sales*", "HR"}, false);
  EXPECT_TRUE(sales.Matches("SALES_eu", "u"));
  EXPECT_TRUE(sales.Matches("hr", "u"));
  EXPECT_FALSE(sales.Matches("finance", "u"));

  ResourceMatcher not_hr({"hr"}, true);
  EXPECT_FALSE(not_hr.Matches("HR", "u"));
  EXPECT_TRUE(not_hr.Matches("sales", "u"));

  ResourceMatcher all({"*"}, false);
  EXPECT_TRUE(all.MatchesAll());
  EXPECT_FALSE(ResourceMatcher({"*"}, true).Matches("anything", "u"));

  ResourceMatcher home({"home_{USER}"}, false);
  EXPECT_TRUE(home.Matches("home_alice", "Alice"));
  EXPECT_FALSE(home.Matches("home_bob", "alice"));
}

TEST(RangerPolicySet, CompilesAnAccessPolicy) {
  const auto set = Build(Policies(kAccess));
  EXPECT_EQ(set->service(), "hc");
  EXPECT_EQ(set->policy_version(), 7);
  ASSERT_EQ(set->access_policies().size(), 1u);
  const Policy& policy = set->access_policies()[0];
  EXPECT_EQ(policy.id, 1);
  EXPECT_EQ(policy.name, "sales read");
  EXPECT_TRUE(policy.unusable.empty()) << policy.unusable;
  ASSERT_EQ(policy.resources.size(), 1u);
  EXPECT_TRUE(policy.resources[0].at("catalog").Matches("lake", "u"));
  EXPECT_TRUE(policy.resources[0].at("schema").Matches("sales_eu", "u"));

  ASSERT_EQ(policy.allow.size(), 1u);
  const PolicyItem& allow = policy.allow[0];
  EXPECT_EQ(allow.accesses, (std::set<std::string>{"select"}));  // isAllowed false is no access
  EXPECT_EQ(allow.users, (std::set<std::string>{"alice"}));
  EXPECT_TRUE(allow.owner);
  EXPECT_TRUE(allow.Covers("alice", {}, {}));
  EXPECT_TRUE(allow.Covers("bob", {"analysts"}, {}));
  EXPECT_TRUE(allow.Covers("carol", {}, {}, "carol"));  // the owner
  EXPECT_FALSE(allow.Covers("carol", {}, {}, "dave"));
  EXPECT_EQ(policy.deny[0].accesses, (std::set<std::string>{"select"}));  // access types folded
  EXPECT_TRUE(policy.allow_exceptions[0].any_user);
  EXPECT_TRUE(policy.allow_exceptions[0].Covers("anyone", {}, {}));
  EXPECT_TRUE(set->warnings().empty());
}

TEST(RangerPolicySet, PublicGroupCoversEveryone) {
  PolicyItem item;
  item.groups = {"public"};
  EXPECT_TRUE(item.Covers("whoever", {}, {}));
}

TEST(RangerPolicySet, SortsByTypeSkipsDisabledAndKeepsAdditionalResources) {
  const auto set = Build(Policies(std::string(kAccess) + R"J(,
    {"id": 2, "isEnabled": false, "policyType": 0, "resources": {"catalog": {"values": ["x"]}}},
    {"id": 3, "policyType": 2, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]},
       "table": {"values": ["orders"]}},
     "rowFilterPolicyItems": [{"accesses": [{"type": "select"}], "groups": ["emea"],
                               "rowFilterInfo": {"filterExpr": "region = 'EMEA'"}},
                              {"accesses": [{"type": "select"}], "groups": ["admins"], "rowFilterInfo": {}}]},
    {"id": 4, "policyType": 1, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["hr"]},
       "table": {"values": ["people"]}, "column": {"values": ["ssn"]}},
     "additionalResources": [{"catalog": {"values": ["lake"]}, "schema": {"values": ["hr"]},
       "table": {"values": ["contractors"]}, "column": {"values": ["ssn"]}}],
     "dataMaskPolicyItems": [{"accesses": [{"type": "select"}], "groups": ["analysts"],
                              "dataMaskInfo": {"dataMaskType": "MASK_HASH"}},
                             {"accesses": [{"type": "select"}], "groups": ["support"],
                              "dataMaskInfo": {"dataMaskType": "CUSTOM", "valueExpr": "left({col}, 2) || '***'"}},
                             {"accesses": [{"type": "select"}], "groups": ["hr"],
                              "dataMaskInfo": {"dataMaskType": "MASK_NONE"}},
                             {"accesses": [{"type": "select"}], "groups": ["public"],
                              "dataMaskInfo": {"dataMaskType": "MASK_NULL"}}]})J"));
  EXPECT_EQ(set->access_policies().size(), 1u);
  ASSERT_EQ(set->row_filter_policies().size(), 1u);
  ASSERT_EQ(set->mask_policies().size(), 1u);

  const Policy& filter = set->row_filter_policies()[0];
  EXPECT_TRUE(filter.unusable.empty()) << filter.unusable;
  ASSERT_EQ(filter.row_filters.size(), 2u);
  EXPECT_EQ(filter.row_filters[0].row_filter, "region = 'EMEA'");
  EXPECT_EQ(filter.row_filters[1].row_filter, "");  // no filter for admins

  const Policy& mask = set->mask_policies()[0];
  EXPECT_TRUE(mask.unusable.empty()) << mask.unusable;
  EXPECT_EQ(mask.resources.size(), 2u);
  ASSERT_EQ(mask.masks.size(), 4u);
  EXPECT_EQ(mask.masks[0].mask_expression, std::string("sha256(") + kMaskParameter + ")");
  EXPECT_EQ(mask.masks[1].mask_expression, std::string("left(") + kMaskParameter + ", 2) || '***'");
  EXPECT_EQ(mask.masks[2].mask_type, "MASK_NONE");
  EXPECT_TRUE(mask.masks[2].mask_expression.empty());
  EXPECT_EQ(mask.masks[3].mask_type, "MASK_NULL");
  EXPECT_TRUE(mask.masks[3].mask_expression.empty());
}

TEST(RangerPolicySet, KeepsPoliciesItCannotEnforceAsUnusable) {
  const auto set = Build(Policies(R"J(
    {"id": 10, "policyType": 0, "resources": {"database": {"values": ["x"]}}},
    {"id": 11, "policyType": 0, "resources": {}},
    {"id": 12, "policyType": 2, "resources": {"catalog": {"values": ["c"]}, "schema": {"values": ["s"]},
       "table": {"values": ["t"]}},
     "rowFilterPolicyItems": [{"groups": ["g"], "rowFilterInfo": {"filterExpr": "bad filter"}}]},
    {"id": 13, "policyType": 1, "resources": {"catalog": {"values": ["c"]}},
     "dataMaskPolicyItems": [{"groups": ["g"], "dataMaskInfo": {"dataMaskType": "MASK_SHOW_LAST_4"}}]},
    {"id": 14, "policyType": 1, "resources": {"catalog": {"values": ["c"]}},
     "dataMaskPolicyItems": [{"groups": ["g"], "dataMaskInfo": {"dataMaskType": "CUSTOM"}}]},
    {"id": 15, "policyType": 1, "resources": {"catalog": {"values": ["c"]}},
     "dataMaskPolicyItems": [{"groups": ["g"], "dataMaskInfo": {"dataMaskType": "CUSTOM", "valueExpr": "bad({col})"}}]},
    {"id": 16, "policyType": 1, "resources": {"catalog": {"values": ["c"]}},
     "dataMaskPolicyItems": [{"groups": ["g"],
        "dataMaskInfo": {"dataMaskType": "MASK_HASH", "conditionExpr": "x > 1"}}]},
    {"id": 17, "policyType": 5, "resources": {"catalog": {"values": ["c"]}}})J"));
  // The unknown policy type (17) is kept as an access policy that cannot be enforced.
  ASSERT_EQ(set->access_policies().size(), 3u);
  EXPECT_NE(set->access_policies()[0].unusable.find("unknown resource 'database'"), std::string::npos);
  EXPECT_NE(set->access_policies()[1].unusable.find("names no resources"), std::string::npos);
  EXPECT_NE(set->access_policies()[2].unusable.find("unknown policyType 5"), std::string::npos);
  ASSERT_EQ(set->row_filter_policies().size(), 1u);
  EXPECT_NE(set->row_filter_policies()[0].unusable.find("row filter does not validate"), std::string::npos);
  ASSERT_EQ(set->mask_policies().size(), 4u);
  EXPECT_NE(set->mask_policies()[0].unusable.find("unknown mask type 'MASK_SHOW_LAST_4'"), std::string::npos);
  EXPECT_NE(set->mask_policies()[1].unusable.find("CUSTOM mask has no expression"), std::string::npos);
  EXPECT_NE(set->mask_policies()[2].unusable.find("does not validate"), std::string::npos);
  EXPECT_NE(set->mask_policies()[3].unusable.find("conditionExpr"), std::string::npos);
  EXPECT_EQ(set->warnings().size(), 8u);
}

TEST(RangerPolicySet, FlagsConditionsItDoesNotEvaluate) {
  const auto set = Build(Policies(R"(
    {"id": 20, "policyType": 0, "resources": {"catalog": {"values": ["c"]}},
     "conditions": [{"type": "ip-range", "values": ["10.0.0.0/8"]}],
     "policyItems": [{"accesses": [{"type": "select"}], "users": ["a"],
                      "conditions": [{"type": "expression", "values": ["true"]}]},
                     {"accesses": [{"type": "select"}], "users": ["b"], "conditions": []}]})"));
  const Policy& policy = set->access_policies()[0];
  EXPECT_TRUE(policy.unusable.empty());
  EXPECT_TRUE(policy.unsupported_conditions);
  EXPECT_TRUE(policy.allow[0].unsupported_conditions);
  EXPECT_FALSE(policy.allow[1].unsupported_conditions);
}

TEST(RangerPolicySet, ReadsValiditySchedules) {
  const auto set = Build(Policies(R"(
    {"id": 30, "policyType": 0, "resources": {"catalog": {"values": ["c"]}},
     "validitySchedules": [{"startTime": "2026/01/01 00:00:00", "endTime": "2026/02/01 00:00:00", "timeZone": "UTC"}]},
    {"id": 31, "policyType": 0, "resources": {"catalog": {"values": ["c"]}},
     "validitySchedules": [{"startTime": "2026/01/01 05:30:00", "timeZone": "GMT+05:30"}]},
    {"id": 32, "policyType": 0, "resources": {"catalog": {"values": ["c"]}},
     "validitySchedules": [{"startTime": "2026/01/01 00:00:00", "timeZone": "UTC",
                            "recurrences": [{"schedule": {"minute": "0"}, "interval": {"hours": 1}}]}]},
    {"id": 33, "policyType": 0, "resources": {"catalog": {"values": ["c"]}},
     "validitySchedules": [{"startTime": "2026/01/01 00:00:00", "timeZone": "Mars/Olympus_Mons"}]})"));
  constexpr int64_t kJan1 = 1767225600000;  // 2026-01-01T00:00:00Z
  constexpr int64_t kFeb1 = kJan1 + 31LL * 86400000;
  const auto& policies = set->access_policies();
  EXPECT_FALSE(policies[0].InEffect(kJan1 - 1));
  EXPECT_TRUE(policies[0].InEffect(kJan1));
  EXPECT_FALSE(policies[0].InEffect(kFeb1));
  EXPECT_TRUE(policies[1].InEffect(kJan1));  // 05:30 at +05:30 is midnight UTC, open-ended
  EXPECT_FALSE(policies[1].InEffect(kJan1 - 1));
  EXPECT_TRUE(policies[2].unsupported_schedule);
  EXPECT_FALSE(policies[2].InEffect(kJan1));
  EXPECT_TRUE(policies[3].unsupported_schedule);
}

TEST(RangerPolicySet, ParsesScheduleTimes) {
  EXPECT_EQ(ParseScheduleTime("2026/01/01 00:00:00", "UTC"), 1767225600000);
  EXPECT_EQ(ParseScheduleTime("2026/01/01 00:00:00", "Etc/UTC"), 1767225600000);
  EXPECT_EQ(ParseScheduleTime("2026/01/01 00:00:00", "GMT-08:00"), 1767225600000 + 8 * 3600000);
  EXPECT_EQ(ParseScheduleTime("2026/01/01 00:00:00", "+0100"), 1767225600000 - 3600000);
  EXPECT_EQ(ParseScheduleTime("2026/01/01 00:00:00", "UTC+2"), 1767225600000 - 2 * 3600000);
  EXPECT_FALSE(ParseScheduleTime("2026-01-01T00:00:00", "UTC").has_value());
  EXPECT_FALSE(ParseScheduleTime("2026/13/01 00:00:00", "UTC").has_value());
  EXPECT_FALSE(ParseScheduleTime("2026/01/01 00:00:00", "America/New_York").has_value());
  EXPECT_TRUE(ParseScheduleTime("2026/01/01 00:00:00", "").has_value());  // this host's local time
}

TEST(RangerPolicySet, ResolvesRolesAndGroups) {
  const auto set = Build(Policies(""), R"({"serviceName": "hc", "roleVersion": 4, "rangerRoles": [
      {"id": 1, "name": "analyst", "users": [{"name": "alice", "isAdmin": false}], "groups": [{"name": "bi"}]},
      {"id": 2, "name": "reader", "roles": [{"name": "analyst"}]},
      {"id": 3, "name": "everyone_reader", "roles": [{"name": "reader"}]},
      {"id": 4, "name": "ops", "users": [{"name": "olga"}]}]})",
                         R"({"userStoreVersion": 9, "userGroupMapping": {"bob": ["bi", "staff"]}})");
  EXPECT_EQ(set->role_version(), 4);
  EXPECT_EQ(set->user_store_version(), 9);
  EXPECT_EQ(set->GroupsOf("bob"), (std::set<std::string>{"bi", "staff"}));
  EXPECT_TRUE(set->GroupsOf("nobody").empty());
  const std::set<std::string> nested = {"analyst", "reader", "everyone_reader"};
  EXPECT_EQ(set->RolesOf("alice", {}), nested);
  EXPECT_EQ(set->RolesOf("bob", set->GroupsOf("bob")), nested);
  EXPECT_EQ(set->RolesOf("olga", {}), (std::set<std::string>{"ops"}));
  EXPECT_TRUE(set->RolesOf("carol", {"staff"}).empty());
}

TEST(RangerPolicySet, RefusesDocumentsThatAreNotForThisService) {
  EXPECT_THROW(Build("not json"), std::invalid_argument);
  EXPECT_THROW(Build("[1, 2]"), std::invalid_argument);
  EXPECT_THROW(PolicySet::Build({Policies(""), "", ""}, "other", Validator), std::invalid_argument);
  EXPECT_THROW(Build(Policies(""), "{broken"), std::invalid_argument);
  EXPECT_THROW(Build(Policies(""), "", "[]"), std::invalid_argument);
}

TEST(RangerPolicySet, TagPoliciesThatOnlyAllowAreIgnored) {
  // Leaving out what a tag policy allows gives less access, never more: a warning, no refusal.
  const auto set = Build(Policies("", R"(, "tagPolicies": {"serviceName": "tags", "policies": [
    {"id": 1, "name": "pii readers", "policyType": 0, "resources": {"tag": {"values": ["PII"]}},
     "policyItems": [{"accesses": [{"type": "hardcharger:select"}], "groups": ["privacy"]}]},
    {"id": 2, "isEnabled": false, "policyType": 0, "denyPolicyItems": [{"groups": ["public"]}]}]})"));
  EXPECT_TRUE(set->refused().empty());
  ASSERT_EQ(set->warnings().size(), 1u);
  EXPECT_NE(set->warnings()[0].find("1 that only allow are ignored"), std::string::npos) << set->warnings()[0];
}

TEST(RangerPolicySet, TagPoliciesThatTakeAccessAwayRefuseEveryResource) {
  // A deny, isDenyAllElse, a mask or a row filter on a tag could reach any resource (the tag
  // mappings are not downloaded): every resource is refused, both hierarchies.
  for (const char* tag_policy :
       {R"({"id": 9, "name": "EXPIRES_ON", "policyType": 0, "denyPolicyItems": [{"groups": ["public"]}]})",
        R"({"id": 9, "policyType": 0, "isDenyAllElse": true, "policyItems": [{"groups": ["a"]}]})",
        R"({"id": 9, "policyType": 1, "dataMaskPolicyItems": [{"groups": ["public"]}]})",
        R"({"id": 9, "policyType": 2, "rowFilterPolicyItems": [{"groups": ["public"]}]})"}) {
    const auto set = Build(
        Policies("", std::string(R"(, "tagPolicies": {"serviceName": "tags", "policies": [)") + tag_policy + "]}"));
    ASSERT_EQ(set->refused().size(), 1u) << tag_policy;
    const Policy& refused = set->refused()[0];
    EXPECT_EQ(refused.id, 0);
    EXPECT_TRUE(refused.override_priority);
    EXPECT_NE(refused.unusable.find("tag policy 9"), std::string::npos) << refused.unusable;
    ASSERT_EQ(refused.resources.size(), 2u);
    EXPECT_TRUE(refused.resources[0].at("catalog").MatchesAll());
    EXPECT_TRUE(refused.resources[1].at("table_function").MatchesAll());
  }
}

TEST(RangerPolicySet, SecurityZonesRefuseTheirResources) {
  const auto set = Build(Policies(kAccess, R"(, "securityZones": {
    "finance": {"resources": [{"catalog": ["lake"], "schema": ["finance*"]}, {"table_function": ["read_ledger"]}],
                "policies": [{"id": 40, "policyType": 0}]}})"));
  ASSERT_EQ(set->refused().size(), 2u);
  EXPECT_NE(set->refused()[0].unusable.find("security zone 'finance'"), std::string::npos);
  EXPECT_TRUE(set->refused()[0].resources[0].at("schema").Matches("finance_eu", "u"));
  EXPECT_TRUE(set->refused()[1].resources[0].at("table_function").Matches("read_ledger", "u"));
  // The service's own policies are still compiled.
  EXPECT_EQ(set->access_policies().size(), 1u);
}

TEST(RangerPolicySet, ZoneResourcesItCannotReadRefuseEveryResource) {
  // An unknown resource, a gap in the hierarchy (a table with no catalog or schema) or no
  // resources at all: what the zone covers is not known, so everything is refused.
  for (const char* zone :
       {R"({"resources": [{"database": ["lake"]}]})", R"({"resources": [{"catalog": ["lake"], "table": ["orders"]}]})",
        R"({"resources": [{"table": ["orders"]}]})", R"({"resources": []})", R"({})"}) {
    const auto set = Build(Policies("", std::string(R"(, "securityZones": {"z": )") + zone + "}"));
    ASSERT_EQ(set->refused().size(), 1u) << zone;
    ASSERT_EQ(set->refused()[0].resources.size(), 2u) << zone;
    EXPECT_TRUE(set->refused()[0].resources[0].at("catalog").MatchesAll()) << zone;
  }
}

TEST(RangerPolicySet, KeepsTheServiceDefinitionId) {
  EXPECT_EQ(Build(R"({"serviceName": "hc", "policyVersion": 1, "serviceDef": {"id": 205, "name": "hardcharger"},
                      "policies": []})")
                ->service_def_id(),
            205);
  EXPECT_EQ(Build(R"({"serviceName": "hc", "policyVersion": 1, "policies": []})")->service_def_id(), -1);
}
