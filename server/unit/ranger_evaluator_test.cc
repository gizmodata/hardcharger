// What Apache Ranger's policies decide (src/authz/ranger/evaluator.hpp): where each privilege
// is checked, Ranger's resource match scopes, deny over allow, priorities, exceptions,
// isDenyAllElse, listings, {OWNER}, and policies that cannot be enforced as written.
#include "authz/ranger/evaluator.hpp"

#include <gtest/gtest.h>

#include <optional>
#include <string>

namespace {

using namespace hardcharger::authz;
using namespace hardcharger::authz::ranger;

std::optional<std::string> AcceptAll(const std::string& sql, const std::string&) {
  if (sql.find("bad") != std::string::npos) return std::string("refused");
  return std::nullopt;
}

std::shared_ptr<const PolicySet> Set(const std::string& policies, const std::string& roles = "",
                                     const std::string& users = "") {
  return PolicySet::Build(
      {R"({"serviceName": "hc", "policyVersion": 1, "policies": [)" + policies + "]}", roles, users, ""}, "hc",
      AcceptAll);
}

Resource Table(const std::string& catalog, const std::string& schema, const std::string& table) {
  return Resource{{{"catalog", catalog}, {"schema", schema}, {"table", table}}};
}

Resource Column(const std::string& catalog, const std::string& schema, const std::string& table,
                const std::string& column) {
  return Resource{{{"catalog", catalog}, {"schema", schema}, {"table", table}, {"column", column}}};
}

Subject User(const std::string& name, std::set<std::string> groups = {}, std::set<std::string> roles = {}) {
  return Subject{name, std::move(groups), std::move(roles)};
}

constexpr int64_t kNow = 1767225600000;  // 2026-01-01T00:00:00Z

ObjectPath Path(std::string catalog, std::vector<std::string> schema, std::string name) {
  return ObjectPath{std::move(catalog), std::move(schema), std::move(name)};
}

ResourceSet Resources(std::initializer_list<std::pair<std::string, std::vector<std::string>>> parts) {
  ResourceSet set;
  for (const auto& [name, values] : parts) set.emplace(name, ResourceMatcher(values, false));
  return set;
}

// The usual layout: lake.sales.* readable by analysts, every column.
const char* kSalesRead = R"({"id": 1, "name": "sales read", "version": 3, "policyType": 0,
  "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]},
                "table": {"values": ["*"]}, "column": {"values": ["*"]}},
  "policyItems": [{"accesses": [{"type": "select"}], "groups": ["analysts"]}]})";

// A Set whose ServicePolicies document carries `extra` (tagPolicies, securityZones), with the
// tag download `tags`.
std::shared_ptr<const PolicySet> SetWith(const std::string& policies, const std::string& extra,
                                         const std::string& tags = "") {
  return PolicySet::Build(
      {R"({"serviceName": "hc", "policyVersion": 1, "policies": [)" + policies + "]" + extra + "}", "", "", tags}, "hc",
      AcceptAll);
}

}  // namespace

TEST(RangerRequestMapping, ChecksEachPrivilegeWhereTheServiceDefinitionPutsIt) {
  const auto table = MapRequest(Path("lake", {"sales"}, "orders"), ObjectType::kTable, Privilege::kSelect);
  EXPECT_EQ(table.access_type, "select");
  EXPECT_EQ(table.resource.ToString(), "catalog=lake, schema=sales, table=orders");

  EXPECT_EQ(
      MapRequest(Path("lake", {"sales"}, "orders"), ObjectType::kTable, Privilege::kDropTable).resource.ToString(),
      "catalog=lake, schema=sales, table=orders");
  const auto create = MapRequest(Path("lake", {"sales"}, "orders"), ObjectType::kTable, Privilege::kCreateTable);
  EXPECT_EQ(create.access_type, "create_table");
  EXPECT_EQ(create.resource.ToString(), "catalog=lake, schema=sales");

  // A nested schema is its dotted path; creating one is checked on its parent.
  EXPECT_EQ(MapRequest(Path("lake", {"sales", "emea"}, ""), ObjectType::kSchema, Privilege::kCreateSchema)
                .resource.ToString(),
            "catalog=lake, schema=sales");
  EXPECT_EQ(MapRequest(Path("lake", {"sales"}, ""), ObjectType::kSchema, Privilege::kCreateSchema).resource.ToString(),
            "catalog=lake");
  EXPECT_EQ(
      MapRequest(Path("lake", {"sales", "emea"}, ""), ObjectType::kSchema, Privilege::kDropSchema).resource.ToString(),
      "catalog=lake, schema=sales.emea");

  EXPECT_EQ(MapRequest(Path("lake", {"s"}, "ids"), ObjectType::kSequence, Privilege::kUsage).resource.ToString(),
            "catalog=lake, schema=s, sequence=ids");
  EXPECT_EQ(MapRequest(Path("lake", {"s"}, ""), ObjectType::kSchema, Privilege::kDropSequence).resource.ToString(),
            "catalog=lake, schema=s");
  const auto function = MapRequest(Path("", {}, "read_hl7"), ObjectType::kTableFunction, Privilege::kExecute);
  EXPECT_EQ(function.access_type, "execute");
  EXPECT_EQ(function.resource.ToString(), "table_function=read_hl7");
  EXPECT_EQ(AccessTypeOf(Privilege::kCreateSequence), "create_sequence");
}

TEST(RangerMatch, FollowsRangersMatchScopes) {
  const auto lake_all = Resources({{"catalog", {"lake"}}, {"schema", {"*"}}, {"table", {"*"}}});
  EXPECT_EQ(Match(lake_all, Resource{{{"catalog", "lake"}}}, "u"), MatchScope::kSelfAndAllDescendants);
  EXPECT_EQ(Match(lake_all, Table("lake", "s", "t"), "u"), MatchScope::kSelf);
  EXPECT_EQ(Match(lake_all, Table("other", "s", "t"), "u"), MatchScope::kNone);

  const auto lake = Resources({{"catalog", {"lake"}}});
  EXPECT_EQ(Match(lake, Table("lake", "s", "t"), "u"), MatchScope::kDescendant);

  const auto orders = Resources({{"catalog", {"lake"}}, {"schema", {"s"}}, {"table", {"orders"}}});
  EXPECT_EQ(Match(orders, Resource{{{"catalog", "lake"}, {"schema", "s"}}}, "u"), MatchScope::kAncestor);
  EXPECT_EQ(Match(orders, Column("lake", "s", "orders", "id"), "u"), MatchScope::kDescendant);

  // Another hierarchy: a sequence policy says nothing of tables, nor a catalog one of functions.
  const auto sequences = Resources({{"catalog", {"lake"}}, {"schema", {"s"}}, {"sequence", {"*"}}});
  EXPECT_EQ(Match(sequences, Table("lake", "s", "t"), "u"), MatchScope::kNone);
  EXPECT_EQ(Match(lake_all, Resource{{{"table_function", "read_hl7"}}}, "u"), MatchScope::kNone);

  const auto column_a = Resources({{"catalog", {"lake"}}, {"schema", {"s"}}, {"table", {"t"}}, {"column", {"a"}}});
  EXPECT_EQ(Match(column_a, Column("lake", "s", "t", "b"), "u"), MatchScope::kNone);
  EXPECT_EQ(Match(column_a, Column("lake", "s", "t", "A"), "u"), MatchScope::kSelf);
}

TEST(RangerEvaluator, AllowsWhatAPolicyGivesAndDeniesTheRest) {
  Evaluator evaluator(Set(kSalesRead));
  const auto allowed =
      evaluator.Access(Column("LAKE", "Sales", "orders", "id"), "select", User("bob", {"analysts"}), "", kNow);
  EXPECT_TRUE(allowed.allowed) << allowed.reason;
  EXPECT_EQ(allowed.policy_id, 1);
  EXPECT_EQ(allowed.policy_version, 3);
  // A table-level select (count(*)) matches through column=*.
  EXPECT_TRUE(
      evaluator.Access(Table("lake", "sales", "orders"), "select", User("bob", {"analysts"}), "", kNow).allowed);

  const auto other_group =
      evaluator.Access(Column("lake", "sales", "orders", "id"), "select", User("eve", {"ops"}), "", kNow);
  EXPECT_FALSE(other_group.allowed);
  EXPECT_EQ(other_group.policy_id, -1);
  EXPECT_NE(other_group.reason.find("no Ranger policy allows select"), std::string::npos) << other_group.reason;
  EXPECT_FALSE(
      evaluator.Access(Column("lake", "sales", "orders", "id"), "insert", User("bob", {"analysts"}), "", kNow).allowed);
  EXPECT_FALSE(
      evaluator.Access(Column("lake", "hr", "people", "id"), "select", User("bob", {"analysts"}), "", kNow).allowed);
}

TEST(RangerEvaluator, APolicyThatStopsAboveATableDoesNotCoverIt) {
  Evaluator evaluator(Set(R"({"id": 2, "policyType": 0,
    "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]}},
    "policyItems": [{"accesses": [{"type": "select"}, {"type": "create_table"}], "users": ["bob"]}]})"));
  EXPECT_TRUE(
      evaluator.Access(Resource{{{"catalog", "lake"}, {"schema", "sales"}}}, "create_table", User("bob"), "", kNow)
          .allowed);
  EXPECT_FALSE(evaluator.Access(Table("lake", "sales", "orders"), "select", User("bob"), "", kNow).allowed);
}

TEST(RangerEvaluator, DenyWinsOverAllowWithinAPriorityAndExceptionsCarveOut) {
  Evaluator evaluator(Set(std::string(kSalesRead) + R"(,
    {"id": 2, "policyType": 0, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]},
       "table": {"values": ["payroll"]}, "column": {"values": ["*"]}},
     "denyPolicyItems": [{"accesses": [{"type": "select"}], "groups": ["analysts"]}],
     "denyExceptions": [{"accesses": [{"type": "select"}], "users": ["carol"]}]},
    {"id": 3, "policyType": 0, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]},
       "table": {"values": ["leads"]}, "column": {"values": ["*"]}},
     "policyItems": [{"accesses": [{"type": "select"}], "groups": ["public"]}],
     "allowExceptions": [{"accesses": [{"type": "select"}], "users": ["dave"]}]})"));
  const auto denied =
      evaluator.Access(Column("lake", "sales", "payroll", "pay"), "select", User("bob", {"analysts"}), "", kNow);
  EXPECT_FALSE(denied.allowed);
  EXPECT_EQ(denied.policy_id, 2);
  EXPECT_TRUE(
      evaluator.Access(Column("lake", "sales", "payroll", "pay"), "select", User("carol", {"analysts"}), "", kNow)
          .allowed);
  EXPECT_TRUE(evaluator.Access(Column("lake", "sales", "leads", "id"), "select", User("zoe"), "", kNow).allowed);
  EXPECT_FALSE(evaluator.Access(Column("lake", "sales", "leads", "id"), "select", User("dave"), "", kNow).allowed);
}

TEST(RangerEvaluator, OverridePriorityDecidesFirst) {
  Evaluator evaluator(Set(R"(
    {"id": 1, "policyType": 0, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["*"]},
       "table": {"values": ["*"]}},
     "denyPolicyItems": [{"accesses": [{"type": "all"}], "groups": ["contractors"]}]},
    {"id": 2, "policyType": 0, "policyPriority": 1,
     "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["public"]}, "table": {"values": ["*"]}},
     "policyItems": [{"accesses": [{"type": "select"}], "groups": ["contractors"]}]})"));
  const auto allowed =
      evaluator.Access(Table("lake", "public", "docs"), "select", User("c", {"contractors"}), "", kNow);
  EXPECT_TRUE(allowed.allowed);
  EXPECT_EQ(allowed.policy_id, 2);
  EXPECT_FALSE(
      evaluator.Access(Table("lake", "sales", "orders"), "select", User("c", {"contractors"}), "", kNow).allowed);
  EXPECT_FALSE(
      evaluator.Access(Table("lake", "public", "docs"), "insert", User("c", {"contractors"}), "", kNow).allowed);
}

TEST(RangerEvaluator, DenyAllElseAndAllAccess) {
  Evaluator evaluator(Set(std::string(kSalesRead) + R"(,
    {"id": 5, "policyType": 0, "isDenyAllElse": true,
     "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]}, "table": {"values": ["*"]},
                   "column": {"values": ["*"]}},
     "policyItems": [{"accesses": [{"type": "all"}], "users": ["owner_svc"]}]})"));
  // Without isDenyAllElse policy 1 would allow bob; policy 5 denies whoever it does not allow.
  const auto bob =
      evaluator.Access(Column("lake", "sales", "orders", "id"), "select", User("bob", {"analysts"}), "", kNow);
  EXPECT_FALSE(bob.allowed);
  EXPECT_EQ(bob.policy_id, 5);
  EXPECT_TRUE(evaluator.Access(Column("lake", "sales", "orders", "id"), "update", User("owner_svc"), "", kNow).allowed);

  Evaluator functions(Set(R"({"id": 6, "policyType": 0, "resources": {"table_function": {"values": ["*"]}},
     "policyItems": [{"accesses": [{"type": "all"}], "users": ["bob"]}]})"));
  // ALL never includes EXECUTE, as natively.
  EXPECT_FALSE(functions.Access(Resource{{{"table_function", "read_hl7"}}}, "execute", User("bob"), "", kNow).allowed);
}

TEST(RangerEvaluator, OwnerMacroAndRoles) {
  Evaluator evaluator(Set(R"(
    {"id": 1, "policyType": 0, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["*"]},
       "table": {"values": ["*"]}},
     "policyItems": [{"accesses": [{"type": "all"}], "users": ["{OWNER}"]},
                     {"accesses": [{"type": "select"}], "roles": ["reader"]}]})",
                          R"({"roleVersion": 1, "rangerRoles": [{"name": "reader", "groups": [{"name": "bi"}]}]})"));
  EXPECT_TRUE(evaluator.Access(Table("lake", "s", "t"), "delete", User("olga"), "olga", kNow).allowed);
  EXPECT_FALSE(evaluator.Access(Table("lake", "s", "t"), "delete", User("olga"), "someone", kNow).allowed);
  const Subject bi = evaluator.SubjectFor("bob", {"bi"}, {});
  EXPECT_EQ(bi.roles, (std::set<std::string>{"reader"}));
  EXPECT_TRUE(evaluator.Access(Table("lake", "s", "t"), "select", bi, "", kNow).allowed);
  EXPECT_FALSE(evaluator.Access(Table("lake", "s", "t"), "insert", bi, "", kNow).allowed);
}

TEST(RangerEvaluator, SubjectsTakeGroupsFromTheUserStoreToo) {
  Evaluator evaluator(Set(kSalesRead, "", R"({"userStoreVersion": 1, "userGroupMapping": {"bob": ["analysts"]}})"));
  const Subject bob = evaluator.SubjectFor("bob", {"okta-users"}, {"native_role"});
  EXPECT_EQ(bob.groups, (std::set<std::string>{"analysts", "okta-users"}));
  EXPECT_EQ(bob.roles, (std::set<std::string>{"native_role"}));
  EXPECT_TRUE(evaluator.Access(Table("lake", "sales", "orders"), "select", bob, "", kNow).allowed);
}

TEST(RangerEvaluator, ListsWhatAnythingBelowAllows) {
  Evaluator evaluator(Set(R"({"id": 1, "policyType": 0,
    "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]}, "table": {"values": ["orders"]},
                  "column": {"values": ["id"]}},
    "policyItems": [{"accesses": [{"type": "select"}], "users": ["bob"]}]})"));
  EXPECT_TRUE(evaluator.Access(Resource{{{"catalog", "lake"}, {"schema", "sales"}}}, kAnyAccess, User("bob"), "", kNow)
                  .allowed);
  EXPECT_TRUE(evaluator.Access(Table("lake", "sales", "orders"), kAnyAccess, User("bob"), "", kNow).allowed);
  EXPECT_TRUE(evaluator.Access(Column("lake", "sales", "orders", "id"), kAnyAccess, User("bob"), "", kNow).allowed);
  EXPECT_FALSE(evaluator.Access(Column("lake", "sales", "orders", "total"), kAnyAccess, User("bob"), "", kNow).allowed);
  EXPECT_FALSE(evaluator.Access(Table("lake", "sales", "leads"), kAnyAccess, User("bob"), "", kNow).allowed);
  EXPECT_FALSE(evaluator.Access(Resource{{{"catalog", "lake"}, {"schema", "sales"}}}, kAnyAccess, User("eve"), "", kNow)
                   .allowed);
  // The table itself is not readable as a whole: only its id column.
  EXPECT_FALSE(evaluator.Access(Table("lake", "sales", "orders"), "select", User("bob"), "", kNow).allowed);
}

TEST(RangerEvaluator, PoliciesItCannotEnforceRefuseTheirResources) {
  Evaluator evaluator(Set(std::string(kSalesRead) + R"(,
    {"id": 7, "policyType": 2, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]},
       "table": {"values": ["orders"]}},
     "rowFilterPolicyItems": [{"groups": ["analysts"], "rowFilterInfo": {"filterExpr": "bad expression"}}]},
    {"id": 8, "policyType": 1, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]},
       "table": {"values": ["leads"]}, "column": {"values": ["email"]}},
     "dataMaskPolicyItems": [{"groups": ["analysts"], "dataMaskInfo": {"dataMaskType": "NO_SUCH_MASK"}}]},
    {"id": 9, "policyType": 0, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["hr"]},
       "database": {"values": ["x"]}}})"));
  const Subject bob = User("bob", {"analysts"});
  const auto filtered = evaluator.Access(Column("lake", "sales", "orders", "id"), "select", bob, "", kNow);
  EXPECT_FALSE(filtered.allowed);
  EXPECT_EQ(filtered.policy_id, 7);
  EXPECT_NE(filtered.reason.find("cannot be enforced"), std::string::npos) << filtered.reason;
  EXPECT_FALSE(evaluator.Access(Column("lake", "sales", "leads", "email"), "select", bob, "", kNow).allowed);
  EXPECT_TRUE(evaluator.Access(Column("lake", "sales", "leads", "name"), "select", bob, "", kNow).allowed);
  // Creating a table in the schema is not what the row filter guards.
  EXPECT_FALSE(
      evaluator.Access(Resource{{{"catalog", "lake"}, {"schema", "sales"}}}, "create_table", bob, "", kNow).policy_id ==
      7);
  // An unknown resource: the policy refuses what it names that this service knows.
  EXPECT_FALSE(
      evaluator.Access(Resource{{{"catalog", "lake"}, {"schema", "hr"}}}, "create_table", User("x"), "", kNow).allowed);
}

TEST(RangerEvaluator, SchedulesAndConditions) {
  Evaluator evaluator(Set(R"(
    {"id": 1, "policyType": 0, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["*"]},
       "table": {"values": ["*"]}},
     "validitySchedules": [{"startTime": "2026/02/01 00:00:00", "timeZone": "UTC"}],
     "policyItems": [{"accesses": [{"type": "select"}], "users": ["early"]}]},
    {"id": 2, "policyType": 0, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["*"]},
       "table": {"values": ["*"]}},
     "policyItems": [{"accesses": [{"type": "select"}], "users": ["cond"],
                      "conditions": [{"type": "ip-range", "values": ["10.0.0.0/8"]}]}],
     "denyPolicyItems": [{"accesses": [{"type": "select"}], "users": ["blocked"],
                          "conditions": [{"type": "ip-range", "values": ["10.0.0.0/8"]}]}]},
    {"id": 3, "policyType": 0, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["*"]},
       "table": {"values": ["*"]}},
     "policyItems": [{"accesses": [{"type": "select"}], "users": ["blocked"]}]})"));
  EXPECT_FALSE(evaluator.Access(Table("lake", "s", "t"), "select", User("early"), "", kNow).allowed);
  EXPECT_TRUE(evaluator.Access(Table("lake", "s", "t"), "select", User("early"), "", kNow + 40LL * 86400000).allowed);
  EXPECT_FALSE(evaluator.Access(Table("lake", "s", "t"), "select", User("cond"), "", kNow).allowed);
  const auto blocked = evaluator.Access(Table("lake", "s", "t"), "select", User("blocked"), "", kNow);
  EXPECT_FALSE(blocked.allowed);
  EXPECT_EQ(blocked.policy_id, 2);
}

TEST(RangerEvaluator, DeniesEverythingWithoutPolicies) {
  Evaluator evaluator(nullptr);
  const auto decision = evaluator.Access(Table("lake", "s", "t"), "select", User("bob"), "", kNow);
  EXPECT_FALSE(decision.allowed);
  EXPECT_NE(decision.reason.find("no Ranger policies are held"), std::string::npos);
  EXPECT_FALSE(evaluator.Access(Table("lake", "s", "t"), kAnyAccess, User("bob"), "", kNow).allowed);
  EXPECT_EQ(evaluator.Fingerprint(User("bob")), "none");
}

TEST(RangerEvaluator, FingerprintFollowsThePoliciesThatNameTheSubject) {
  const std::string other = R"({"id": 2, "version": 1, "policyType": 0,
    "resources": {"catalog": {"values": ["x"]}}, "policyItems": [{"accesses": [{"type": "select"}], "users": ["zed"]}]})";
  const Subject bob = User("bob", {"analysts"});
  const auto before = Evaluator(Set(std::string(kSalesRead) + "," + other)).Fingerprint(bob);
  // A policy that does not name bob changes: bob's fingerprint does not.
  std::string changed_other = other;
  changed_other.replace(changed_other.find("\"version\": 1"), 12, "\"version\": 2");
  EXPECT_EQ(Evaluator(Set(std::string(kSalesRead) + "," + changed_other)).Fingerprint(bob), before);
  // One that does: it changes.
  std::string changed_sales = kSalesRead;
  changed_sales.replace(changed_sales.find("\"version\": 3"), 12, "\"version\": 4");
  EXPECT_NE(Evaluator(Set(changed_sales + "," + other)).Fingerprint(bob), before);
  // So do bob's groups.
  EXPECT_NE(Evaluator(Set(std::string(kSalesRead) + "," + other)).Fingerprint(User("bob", {"ops"})), before);
}

TEST(RangerEvaluatorShown, TheFirstCoveringRowFilterItemDecides) {
  Evaluator evaluator(Set(R"(
    {"id": 10, "policyType": 2, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]},
       "table": {"values": ["orders"]}},
     "rowFilterPolicyItems": [{"accesses": [{"type": "select"}], "groups": ["admins"], "rowFilterInfo": {}},
                              {"accesses": [{"type": "select"}], "groups": ["emea"],
                               "rowFilterInfo": {"filterExpr": "region = 'EMEA'"}},
                              {"accesses": [{"type": "select"}], "groups": ["public"],
                               "rowFilterInfo": {"filterExpr": "false"}}]},
    {"id": 11, "policyType": 2, "policyPriority": 1,
     "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]}, "table": {"values": ["*"]}},
     "rowFilterPolicyItems": [{"accesses": [{"type": "select"}], "users": ["auditor"],
                               "rowFilterInfo": {"filterExpr": "audited"}}]})"));
  const Resource orders = Table("lake", "sales", "orders");
  const auto admin = evaluator.RowFilter(orders, User("a", {"admins", "emea"}), "", kNow);
  ASSERT_TRUE(admin.has_value());
  EXPECT_TRUE(admin->none);  // the first item that covers: no filter, and the search ends
  const auto emea = evaluator.RowFilter(orders, User("e", {"emea"}), "", kNow);
  ASSERT_TRUE(emea.has_value());
  EXPECT_EQ(emea->expression, "region = 'EMEA'");
  EXPECT_EQ(emea->policy->id, 10);
  EXPECT_EQ(emea->item, 1u);
  EXPECT_EQ(evaluator.RowFilter(orders, User("x"), "", kNow)->expression, "false");
  // Override priority first, even where a normal policy's item would cover.
  EXPECT_EQ(evaluator.RowFilter(orders, User("auditor", {"admins"}), "", kNow)->expression, "audited");
  // Another table: no row filter policy decides.
  EXPECT_FALSE(evaluator.RowFilter(Table("lake", "hr", "people"), User("e", {"emea"}), "", kNow).has_value());
}

TEST(RangerEvaluatorShown, MasksPerColumn) {
  Evaluator evaluator(Set(R"(
    {"id": 20, "policyType": 1, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["hr"]},
       "table": {"values": ["people"]}, "column": {"values": ["ssn", "phone"]}},
     "dataMaskPolicyItems": [{"accesses": [{"type": "select"}], "groups": ["hr"],
                              "dataMaskInfo": {"dataMaskType": "MASK_NONE"}},
                             {"accesses": [{"type": "select"}], "groups": ["public"],
                              "dataMaskInfo": {"dataMaskType": "MASK_NULL"}}]},
    {"id": 21, "policyType": 1, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["hr"]},
       "table": {"values": ["people"]}, "column": {"values": ["email*"]}},
     "dataMaskPolicyItems": [{"accesses": [{"type": "select"}], "groups": ["public"],
                              "dataMaskInfo": {"dataMaskType": "CUSTOM", "valueExpr": "'hidden@' || {col}"}}]})"));
  const auto ssn = evaluator.Mask(Column("lake", "hr", "people", "ssn"), User("x"), "", kNow);
  ASSERT_TRUE(ssn.has_value());
  EXPECT_FALSE(ssn->none);
  EXPECT_EQ(ssn->expression, "NULL");
  EXPECT_TRUE(evaluator.Mask(Column("lake", "hr", "people", "ssn"), User("h", {"hr"}), "", kNow)->none);
  EXPECT_EQ(evaluator.Mask(Column("lake", "hr", "people", "email_work"), User("x"), "", kNow)->expression,
            std::string("'hidden@' || ") + kMaskParameter);
  EXPECT_FALSE(evaluator.Mask(Column("lake", "hr", "people", "name"), User("x"), "", kNow).has_value());
  EXPECT_EQ(evaluator.NamedMaskColumns(Table("lake", "hr", "people"), "x"), (std::vector<std::string>{"phone", "ssn"}));
  EXPECT_TRUE(evaluator.NamedMaskColumns(Table("lake", "hr", "other"), "x").empty());
}

TEST(RangerEvaluatorShown, WhatItCannotEvaluateNarrowsAndNeverWidens) {
  Evaluator evaluator(Set(R"(
    {"id": 30, "policyType": 2, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["s"]},
       "table": {"values": ["t"]}},
     "rowFilterPolicyItems": [{"accesses": [{"type": "select"}], "users": ["u"], "rowFilterInfo": {},
                               "conditions": [{"type": "ip-range", "values": ["10.0.0.0/8"]}]},
                              {"accesses": [{"type": "select"}], "users": ["u"], "rowFilterInfo": {"filterExpr": "x > 1"},
                               "conditions": [{"type": "ip-range", "values": ["10.0.0.0/8"]}]}]},
    {"id": 31, "policyType": 2, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["s"]},
       "table": {"values": ["bad"]}},
     "rowFilterPolicyItems": [{"accesses": [{"type": "select"}], "users": ["u"],
                               "rowFilterInfo": {"filterExpr": "bad filter"}}]})"));
  // The unconditional-looking "no filter" item has a condition: passed over; the filter applies.
  EXPECT_EQ(evaluator.RowFilter(Table("lake", "s", "t"), User("u"), "", kNow)->expression, "x > 1");
  const auto bad = evaluator.RowFilter(Table("lake", "s", "bad"), User("u"), "", kNow);
  ASSERT_TRUE(bad.has_value());
  EXPECT_TRUE(bad->unusable);
  EXPECT_FALSE(Evaluator(nullptr).RowFilter(Table("lake", "s", "t"), User("u"), "", kNow).has_value());
}

TEST(RangerListingText, DescribesPoliciesForListings) {
  const auto set = Set(R"J(
    {"id": 12, "name": "emea rows", "policyType": 2,
     "resources": {"table": {"values": ["orders", "leads"]}, "catalog": {"values": ["lake"]},
                   "schema": {"values": ["tmp*"], "isExcludes": true}},
     "rowFilterPolicyItems": [{"accesses": [{"type": "select"}], "users": ["bob", "amy"], "groups": ["emea"],
                               "rowFilterInfo": {"filterExpr": "region = 'EMEA'"}},
                              {"accesses": [{"type": "select"}], "users": ["{OWNER}"], "rowFilterInfo": {}}]},
    {"id": 13, "policyType": 1, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["hr"]},
       "table": {"values": ["people"]}, "column": {"values": ["ssn"]}},
     "dataMaskPolicyItems": [{"accesses": [{"type": "select"}], "groups": ["public"],
                              "dataMaskInfo": {"dataMaskType": "CUSTOM", "valueExpr": "upper({col})"}}]})J");
  const Policy& rows = set->row_filter_policies().at(0);
  EXPECT_EQ(PolicyLabel(rows), "ranger:12 emea rows");
  EXPECT_EQ(ResourceText(rows.resources.at(0)), "catalog=lake, schema=NOT tmp*, table=leads,orders");  // values sorted
  EXPECT_FALSE(ResourceValues(rows.resources.at(0), "column").has_value());
  EXPECT_EQ(ItemText(rows.row_filters.at(0), ShownText(rows.row_filters.at(0), false)),
            "users amy,bob; groups emea: region = 'EMEA'");
  EXPECT_EQ(ItemText(rows.row_filters.at(1), ShownText(rows.row_filters.at(1), false)), "{OWNER}: (no filter)");
  const Policy& mask = set->mask_policies().at(0);
  EXPECT_EQ(PolicyLabel(mask), "ranger:13");
  EXPECT_EQ(ShownText(mask.masks.at(0), true), std::string("CUSTOM upper(") + kMaskParameter + ")");
}

TEST(RangerEvaluator, ASecurityZoneRefusesItsResourcesAndWhatIsUnderThem) {
  // An override allow on everything: the zone still wins, because its policies are not evaluated.
  Evaluator evaluator(SetWith(std::string(kSalesRead) + R"(,
    {"id": 2, "policyType": 0, "policyPriority": 1,
     "resources": {"catalog": {"values": ["*"]}, "schema": {"values": ["*"]}, "table": {"values": ["*"]},
                   "column": {"values": ["*"]}},
     "policyItems": [{"accesses": [{"type": "select"}], "users": ["{USER}"]}]})",
                              R"(, "securityZones": {"finance": {"resources": [{"catalog": ["lake"],
                                   "schema": ["sales"], "table": ["payroll"]}]}})"));
  const auto zoned = evaluator.Access(Column("lake", "sales", "payroll", "amount"), "select", User("bob"), "", kNow);
  EXPECT_FALSE(zoned.allowed);
  EXPECT_EQ(zoned.policy_id, 0);
  EXPECT_EQ(zoned.reason, "refused: it is in Ranger security zone 'finance', which this server does not evaluate");
  EXPECT_FALSE(evaluator.Access(Table("lake", "sales", "payroll"), "select", User("bob"), "", kNow).allowed);
  EXPECT_FALSE(evaluator.Access(Table("lake", "sales", "payroll"), kAnyAccess, User("bob"), "", kNow).allowed);
  // Outside the zone, and above it, the service's policies decide.
  EXPECT_TRUE(evaluator.Access(Table("lake", "sales", "orders"), "select", User("bob"), "", kNow).allowed);
  EXPECT_TRUE(evaluator.Access(Resource{{{"catalog", "lake"}, {"schema", "sales"}}}, kAnyAccess, User("bob"), "", kNow)
                  .allowed);
}

TEST(RangerEvaluator, WithoutTheTagDownloadATagPolicyThatDeniesRefusesEveryResource) {
  Evaluator evaluator(SetWith(kSalesRead, R"(, "tagPolicies": {"serviceName": "tags", "policies": [
    {"id": 5, "name": "EXPIRES_ON", "policyType": 0, "denyPolicyItems": [{"groups": ["public"]}]}]})"));
  const auto read =
      evaluator.Access(Column("lake", "sales", "orders", "id"), "select", User("bob", {"analysts"}), "", kNow);
  EXPECT_FALSE(read.allowed);
  EXPECT_NE(read.reason.find("tag policy 5 (EXPIRES_ON)"), std::string::npos) << read.reason;
  EXPECT_FALSE(
      evaluator.Access(Resource{{{"catalog", "lake"}}}, kAnyAccess, User("bob", {"analysts"}), "", kNow).allowed);
  EXPECT_FALSE(evaluator.Access(Resource{{{"table_function", "read_csv"}}}, "execute", User("bob"), "", kNow).allowed);
}

TEST(RangerEvaluator, ATagPolicyThatDeniesRefusesWhatCarriesItsTag) {
  Evaluator evaluator(SetWith(kSalesRead, R"(, "tagPolicies": {"serviceName": "tags", "policies": [
    {"id": 5, "name": "no pii", "policyType": 0, "resources": {"tag": {"values": ["PII"]}},
     "denyPolicyItems": [{"groups": ["public"]}]}]})",
                              R"({"tagVersion": 3, "tags": {"1": {"type": "PII"}},
    "serviceResources": [{"id": 9, "resourceElements": {"catalog": {"values": ["lake"]},
      "schema": {"values": ["sales"]}, "table": {"values": ["customers"]}}}], "resourceToTagIds": {"9": [1]}})"));
  const Subject analyst = User("bob", {"analysts"});
  const auto tagged = evaluator.Access(Column("lake", "sales", "customers", "name"), "select", analyst, "", kNow);
  EXPECT_FALSE(tagged.allowed);
  EXPECT_EQ(tagged.reason,
            "refused: it carries Ranger tag 'PII', which tag policy 5 (no pii) restricts, which this server does not "
            "evaluate");
  EXPECT_FALSE(evaluator.Access(Table("lake", "sales", "customers"), kAnyAccess, analyst, "", kNow).allowed);
  // Untagged neighbors, and the schema above, are the service's policies' to decide.
  EXPECT_TRUE(evaluator.Access(Column("lake", "sales", "orders", "id"), "select", analyst, "", kNow).allowed);
  EXPECT_TRUE(
      evaluator.Access(Resource{{{"catalog", "lake"}, {"schema", "sales"}}}, kAnyAccess, analyst, "", kNow).allowed);
}

TEST(RangerEvaluator, FingerprintFollowsWhereATagIs) {
  const auto with_tag_on = [](const std::string& table) {
    return SetWith(kSalesRead, R"(, "tagPolicies": {"policies": [{"id": 5, "policyType": 0,
      "resources": {"tag": {"values": ["PII"]}}, "denyPolicyItems": [{"groups": ["public"]}]}]})",
                   R"({"tagVersion": 3, "tags": {"1": {"type": "PII"}}, "serviceResources": [{"id": 9,
      "resourceElements": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]},
      "table": {"values": [")" +
                       table + R"("]}}}], "resourceToTagIds": {"9": [1]}})");
  };
  const Subject analyst = User("bob", {"analysts"});
  EXPECT_NE(Evaluator(with_tag_on("orders")).Fingerprint(analyst),
            Evaluator(with_tag_on("customers")).Fingerprint(analyst));
  EXPECT_EQ(Evaluator(with_tag_on("orders")).Fingerprint(analyst),
            Evaluator(with_tag_on("orders")).Fingerprint(analyst));
}
