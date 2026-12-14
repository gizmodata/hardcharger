// A Snapshot in Ranger mode (Snapshot::WithRanger): Ranger's policies decide data access in
// place of the store's grants and owners, while the limits every principal is held to
// (superuser, disabled users, scoped tokens, catalog_access rules, tenants) still come first;
// listings follow; Ranger mode without policies denies; and a running statement's user loses
// access when a policy that names it changes.
#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "authz/model.hpp"
#include "authz/ranger/evaluator.hpp"

namespace {

using namespace hardcharger::authz;

std::optional<std::string> AcceptAll(const std::string&, const std::string&) { return std::nullopt; }

// Accepts every expression but "x": a stand-in for one ValidatePolicySql refuses.
std::optional<std::string> RefuseX(const std::string& expression, const std::string&) {
  if (expression == "x") return std::string("refused");
  return std::nullopt;
}

std::shared_ptr<const ranger::PolicySet> Policies(const std::string& policies, int version = 1,
                                                  const ranger::PolicySqlValidator& validator = AcceptAll) {
  return ranger::PolicySet::Build(
      {R"({"serviceName": "hc", "policyVersion": )" + std::to_string(version) + R"(, "policies": [)" + policies + "]}",
       "", R"({"userStoreVersion": 1, "userGroupMapping": {"bob": ["analysts"]}})"},
      "hc", validator);
}

std::shared_ptr<const RangerMode> Mode(std::shared_ptr<const ranger::PolicySet> set, bool native_roles = false,
                                       int64_t generation = 1) {
  return std::make_shared<const RangerMode>(
      RangerMode{std::make_shared<const ranger::Evaluator>(std::move(set)), native_roles, generation, "hc"});
}

UserRecord StoredUser(std::string id, std::string name, bool enabled = true) {
  UserRecord user;
  user.id = std::move(id);
  user.name = std::move(name);
  user.enabled = enabled;
  return user;
}

// alice (role analyst, granted SELECT on lake.sales.orders here, and owner of lake.sales.mine),
// bob (no roles here; analysts in Ranger's user store), off (disabled).
struct Store {
  std::vector<UserRecord> users = {StoredUser("u-alice", "alice"), StoredUser("u-bob", "bob"),
                                   StoredUser("u-off", "off", false)};
  std::vector<RoleRecord> roles = {{kPublicRoleId, kPublicRoleName, true}, {"r-analyst", "analyst", false}};
  std::vector<MembershipRecord> memberships = {{PrincipalKind::kUser, "u-alice", "r-analyst", false, ""}};
  std::vector<ObjectGrantRecord> grants = {
      {"g1", "r-analyst", GrantScope::kObject, {"lake", {"sales"}, "orders"}, Privilege::kSelect, {}, false, ""}};
  std::vector<OwnerRecord> owners = {
      {{"lake", {"sales"}, "mine"}, ObjectType::kTable, OwnerKind::kUser, "u-alice", ""}};

  std::shared_ptr<const Snapshot> Make() const {
    return std::make_shared<const Snapshot>(7, users, roles, memberships, grants, owners);
  }
};

AccessRequest Select(const std::string& table, std::vector<std::string> columns = {}) {
  return AccessRequest{{"lake", {"sales"}, table}, ObjectType::kTable, Privilege::kSelect, std::move(columns)};
}

const char* kAnalystsRead = R"({"id": 1, "version": 1, "policyType": 0,
  "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]}, "table": {"values": ["*"]},
                "column": {"values": ["*"]}},
  "policyItems": [{"accesses": [{"type": "select"}], "groups": ["analysts"]}]})";

}  // namespace

TEST(RangerSnapshot, RangerReplacesTheStoresGrantsAndOwners) {
  const auto native = Store().Make();
  const Principal alice = Principal::User("u-alice", "alice");
  const Principal bob = Principal::User("u-bob", "bob");
  ASSERT_TRUE(native->Check(alice, Select("orders", {"id"})).allowed);  // the native grant
  ASSERT_TRUE(native->Check(alice, Select("mine", {"id"})).allowed);    // the native owner
  ASSERT_FALSE(native->Check(bob, Select("orders", {"id"})).allowed);

  const auto ranger = native->WithRanger(Mode(Policies(kAnalystsRead)));
  EXPECT_EQ(ranger->version(), 7);
  EXPECT_EQ(ranger->ranger_generation(), 1);
  ASSERT_NE(ranger->ranger(), nullptr);
  EXPECT_EQ(native->ranger(), nullptr);  // the original is unchanged

  // alice's grant and ownership count for nothing; bob is an analyst in Ranger's user store.
  EXPECT_FALSE(ranger->Check(alice, Select("orders", {"id"})).allowed);
  EXPECT_FALSE(ranger->Check(alice, Select("mine", {"id"})).allowed);
  const auto decision = ranger->Check(bob, Select("orders", {"id", "total"}));
  EXPECT_TRUE(decision.allowed) << decision.reason;
  EXPECT_EQ(decision.ranger_policy_id, 1);
  EXPECT_EQ(decision.satisfying_role, "ranger");
  EXPECT_FALSE(
      ranger->Check(bob, AccessRequest{{"lake", {"sales"}, "orders"}, ObjectType::kTable, Privilege::kInsert, {}})
          .allowed);
}

TEST(RangerSnapshot, NativeRolesCountAsRangerRolesWhenAsked) {
  const std::string by_role = R"({"id": 2, "policyType": 0,
    "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]}, "table": {"values": ["*"]},
                  "column": {"values": ["*"]}},
    "policyItems": [{"accesses": [{"type": "select"}], "roles": ["analyst"]}]})";
  const Principal alice = Principal::User("u-alice", "alice");
  EXPECT_FALSE(Store().Make()->WithRanger(Mode(Policies(by_role)))->Check(alice, Select("orders", {"id"})).allowed);
  EXPECT_TRUE(
      Store().Make()->WithRanger(Mode(Policies(by_role), true))->Check(alice, Select("orders", {"id"})).allowed);
}

TEST(RangerSnapshot, OwnerMacroUsesTheStoresOwner) {
  const auto policies = Policies(R"({"id": 3, "policyType": 0,
    "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["*"]}, "table": {"values": ["*"]},
                  "column": {"values": ["*"]}},
    "policyItems": [{"accesses": [{"type": "all"}], "users": ["{OWNER}"]}]})");
  const auto snapshot = Store().Make()->WithRanger(Mode(policies));
  const Principal alice = Principal::User("u-alice", "alice");
  EXPECT_TRUE(snapshot->Check(alice, Select("mine", {"id"})).allowed);
  EXPECT_FALSE(snapshot->Check(alice, Select("orders", {"id"})).allowed);

  auto state = std::make_shared<ServerState>();
  state->shared_store = true;
  state->cluster_mode = true;
  const auto request = Select("mine", {"id"});
  auto conflicts = std::make_shared<std::set<std::string>>();
  conflicts->insert(OwnerKey(request.type, request.object));
  const auto shared = snapshot->WithServerState(state)->WithConflicts(conflicts);
  EXPECT_FALSE(shared->Check(alice, request).allowed);
  // A policy refresh must retain the cluster's record of the conflict.
  const auto refreshed = shared->WithRanger(Mode(policies, false, 2));
  EXPECT_TRUE(refreshed->ConflictHere(request.type, request.object));
  EXPECT_FALSE(refreshed->Check(alice, request).allowed);
  EXPECT_TRUE(refreshed->WithConflicts(nullptr)->Check(alice, request).allowed);
}

TEST(RangerSnapshot, TheLimitsEveryoneIsHeldToStillComeFirst) {
  const auto snapshot = Store().Make()->WithRanger(Mode(Policies(R"({"id": 4, "policyType": 0,
    "resources": {"catalog": {"values": ["*"]}, "schema": {"values": ["*"]}, "table": {"values": ["*"]},
                  "column": {"values": ["*"]}},
    "policyItems": [{"accesses": [{"type": "all"}], "groups": ["public"]}]})")));
  // A disabled user: refused before Ranger is asked.
  EXPECT_FALSE(snapshot->Check(Principal::User("u-off", "off"), Select("orders", {"id"})).allowed);
  // A scoped token narrows what Ranger allows.
  Principal scoped = Principal::User("u-bob", "bob");
  scoped.scope = TokenScope{};
  scoped.scope->privileges = {Privilege::kSelect};
  scoped.scope->catalogs = {"lake"};
  EXPECT_TRUE(snapshot->Check(scoped, Select("orders", {"id"})).allowed);
  EXPECT_FALSE(
      snapshot->Check(scoped, AccessRequest{{"lake", {"sales"}, "orders"}, ObjectType::kTable, Privilege::kDelete, {}})
          .allowed);
  EXPECT_FALSE(
      snapshot->Check(scoped, AccessRequest{{"other", {"s"}, "t"}, ObjectType::kTable, Privilege::kSelect, {"id"}})
          .allowed);
  // The administrator is never asked about.
  EXPECT_TRUE(snapshot->Check(Principal::Superuser("admin"), Select("orders")).allowed);
}

TEST(RangerSnapshot, WithoutPoliciesEverythingIsDenied) {
  const auto snapshot = Store().Make()->WithRanger(Mode(nullptr));
  const auto decision = snapshot->Check(Principal::User("u-alice", "alice"), Select("orders", {"id"}));
  EXPECT_FALSE(decision.allowed);
  EXPECT_NE(decision.reason.find("no Ranger policies are held"), std::string::npos) << decision.reason;
  EXPECT_FALSE(snapshot->ObjectListed(Principal::User("u-alice", "alice"), {"lake", {"sales"}, "orders"}));
}

TEST(RangerSnapshot, ListingsFollowRanger) {
  const auto snapshot = Store().Make()->WithRanger(Mode(Policies(R"({"id": 5, "policyType": 0,
    "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]}, "table": {"values": ["orders"]},
                  "column": {"values": ["id"]}},
    "policyItems": [{"accesses": [{"type": "select"}], "users": ["bob"]}]})")));
  const Principal bob = Principal::User("u-bob", "bob");
  EXPECT_TRUE(snapshot->SchemaListed(bob, {"lake", {"sales"}, ""}));
  EXPECT_FALSE(snapshot->SchemaListed(bob, {"lake", {"hr"}, ""}));
  EXPECT_TRUE(snapshot->ObjectListed(bob, {"lake", {"sales"}, "orders"}));
  EXPECT_FALSE(snapshot->ObjectListed(bob, {"lake", {"sales"}, "leads"}));
  EXPECT_TRUE(snapshot->ColumnListed(bob, {"lake", {"sales"}, "orders"}, "id"));
  EXPECT_FALSE(snapshot->ColumnListed(bob, {"lake", {"sales"}, "orders"}, "total"));
  // alice's native grant lists nothing.
  EXPECT_FALSE(snapshot->ObjectListed(Principal::User("u-alice", "alice"), {"lake", {"sales"}, "orders"}));
}

TEST(RangerSnapshot, TableFunctionsAndWholeCatalogs) {
  const auto snapshot = Store().Make()->WithRanger(Mode(Policies(R"(
    {"id": 6, "policyType": 0, "resources": {"table_function": {"values": ["read_hl7"]}},
     "policyItems": [{"accesses": [{"type": "execute"}], "users": ["bob"]}]},
    {"id": 7, "policyType": 0, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["*"]},
       "table": {"values": ["*"]}, "column": {"values": ["*"]}},
     "policyItems": [{"accesses": [{"type": "insert"}], "users": ["bob"]}]})")));
  const Principal bob = Principal::User("u-bob", "bob");
  EXPECT_TRUE(snapshot->TableFunctionPathArguments(bob, "read_hl7").has_value());
  EXPECT_FALSE(snapshot->TableFunctionPathArguments(bob, "read_other").has_value());
  EXPECT_FALSE(snapshot->TableFunctionPathArguments(Principal::User("u-alice", "alice"), "read_hl7").has_value());
  EXPECT_TRUE(snapshot->HoldsOnCatalog(bob, Privilege::kInsert, "lake"));
  EXPECT_FALSE(snapshot->HoldsOnCatalog(bob, Privilege::kSelect, "lake"));
  EXPECT_FALSE(snapshot->HoldsOnCatalog(bob, Privilege::kInsert, "other"));
}

TEST(RangerSnapshot, OwnersKeepRangerModeAndPolicyChangesCanTakeAccessAway) {
  const auto first = Store().Make()->WithRanger(Mode(Policies(kAnalystsRead, 1), false, 1));
  const auto owned = first->WithOwner(8, {"lake", {"sales"}, "new"}, ObjectType::kTable, nullptr);
  EXPECT_EQ(owned->ranger_mode(), first->ranger_mode());

  const Principal bob = Principal::User("u-bob", "bob");
  const Principal alice = Principal::User("u-alice", "alice");
  // The same policies again (a new download, nothing that names bob changed): nothing lost.
  const auto same = Store().Make()->WithRanger(Mode(Policies(kAnalystsRead, 2), false, 2));
  EXPECT_FALSE(same->LostRightsSince(*first, bob));
  // The policy that lets bob read changed: he may have lost access; alice is not named.
  std::string changed = kAnalystsRead;
  changed.replace(changed.find("\"version\": 1"), 12, "\"version\": 2");
  const auto after = Store().Make()->WithRanger(Mode(Policies(changed, 3), false, 3));
  EXPECT_TRUE(after->LostRightsSince(*first, bob));
  EXPECT_FALSE(after->LostRightsSince(*first, alice));
  // Into or out of Ranger mode: everything may have changed.
  EXPECT_TRUE(first->LostRightsSince(*Store().Make(), alice));
}

namespace {

const char* kShown = R"(
  {"id": 40, "name": "emea rows", "policyType": 2,
   "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]}, "table": {"values": ["orders"]}},
   "rowFilterPolicyItems": [{"accesses": [{"type": "select"}], "users": ["alice"], "rowFilterInfo": {}},
                            {"accesses": [{"type": "select"}], "groups": ["analysts"],
                             "rowFilterInfo": {"filterExpr": "region = 'EMEA'"}}]},
  {"id": 41, "name": "pii", "policyType": 1,
   "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]}, "table": {"values": ["orders"]},
                 "column": {"values": ["email*", "ssn"]}},
   "dataMaskPolicyItems": [{"accesses": [{"type": "select"}], "users": ["alice"],
                            "dataMaskInfo": {"dataMaskType": "MASK_NONE"}},
                           {"accesses": [{"type": "select"}], "groups": ["public"],
                            "dataMaskInfo": {"dataMaskType": "MASK_NULL"}}]})";

}  // namespace

TEST(RangerSnapshot, RowFiltersBecomeRowPolicyRecords) {
  const auto snapshot = Store().Make()->WithRanger(Mode(Policies(std::string(kAnalystsRead) + "," + kShown)));
  const Principal bob = Principal::User("u-bob", "bob");
  const ObjectPath orders{"lake", {"sales"}, "orders"};
  const auto policies = snapshot->ApplicableRowPolicies(bob, orders);
  ASSERT_EQ(policies.size(), 1u);
  EXPECT_EQ(policies[0]->predicate, "region = 'EMEA'");
  EXPECT_TRUE(policies[0]->permissive);
  EXPECT_TRUE(policies[0]->role_ids.empty());
  EXPECT_EQ(policies[0]->name, "ranger:40 emea rows");
  EXPECT_EQ(snapshot->GoverningRowPolicies(bob, orders), policies);
  // The same record each time (ApplyPolicies holds the pointer for the statement).
  EXPECT_EQ(snapshot->ApplicableRowPolicies(bob, orders)[0], policies[0]);

  // alice: an empty filter (every row); nothing governs the table for her, unlike natively,
  // where a role no permissive policy covers sees no rows.
  const Principal alice = Principal::User("u-alice", "alice");
  EXPECT_TRUE(snapshot->GoverningRowPolicies(alice, orders).empty());
  // A table no row filter names.
  EXPECT_TRUE(snapshot->GoverningRowPolicies(bob, {"lake", {"sales"}, "leads"}).empty());
  // The administrator gets none.
  EXPECT_TRUE(snapshot->ApplicableRowPolicies(Principal::Superuser("admin"), orders).empty());
}

TEST(RangerSnapshot, MasksBecomeMaskingPolicyRecordsPerColumn) {
  const auto snapshot = Store().Make()->WithRanger(Mode(Policies(std::string(kAnalystsRead) + "," + kShown)));
  const Principal bob = Principal::User("u-bob", "bob");
  const ObjectPath orders{"lake", {"sales"}, "orders"};
  const auto masks = snapshot->ApplicableMasks(bob, orders, {"id", "email_home", "ssn", "total"});
  ASSERT_EQ(masks.size(), 2u);
  EXPECT_EQ(masks[0].first, "email_home");
  ASSERT_NE(masks[0].second, nullptr);
  EXPECT_EQ(masks[0].second->body, "NULL");
  EXPECT_EQ(masks[0].second->parameter, ranger::kMaskParameter);
  EXPECT_EQ(masks[1].first, "ssn");
  // Without the columns: those named by value only.
  const auto named = snapshot->ApplicableMasks(bob, orders);
  ASSERT_EQ(named.size(), 1u);
  EXPECT_EQ(named[0].first, "ssn");
  // MASK_NONE for alice: unmasked.
  EXPECT_TRUE(snapshot->ApplicableMasks(Principal::User("u-alice", "alice"), orders, {"email_home", "ssn"}).empty());
}

TEST(RangerSnapshot, PoliciesItCannotEnforceFailClosed) {
  const auto snapshot = Store().Make()->WithRanger(Mode(Policies(R"(
    {"id": 50, "policyType": 2, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]},
       "table": {"values": ["orders"]}},
     "rowFilterPolicyItems": [{"groups": ["analysts"], "rowFilterInfo": {"filterExpr": "x"}}]},
    {"id": 51, "policyType": 1, "resources": {"catalog": {"values": ["lake"]}, "schema": {"values": ["sales"]},
       "table": {"values": ["orders"]}, "column": {"values": ["ssn"]}},
     "dataMaskPolicyItems": [{"groups": ["analysts"], "dataMaskInfo": {"dataMaskType": "NOT_A_MASK"}}]})",
                                                                 1, RefuseX)));
  const Principal bob = Principal::User("u-bob", "bob");
  const ObjectPath orders{"lake", {"sales"}, "orders"};
  const auto rows = snapshot->ApplicableRowPolicies(bob, orders);
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_EQ(rows[0]->predicate, "false");
  const auto masks = snapshot->ApplicableMasks(bob, orders, {"ssn"});
  ASSERT_EQ(masks.size(), 1u);
  EXPECT_EQ(masks[0].second, nullptr);  // the rewrite refuses to read it
}

TEST(RangerSnapshot, ExemptionsGrantedHereGiveNothing) {
  Store store;
  store.roles.push_back({"r-exempt", "exempt", false});
  store.memberships.push_back({PrincipalKind::kUser, "u-bob", "r-exempt", false, ""});
  SystemPrivilegeRecord rows;
  rows.role_id = "r-exempt";
  rows.privilege = SystemPrivilege::kExemptRowPolicies;
  const auto native = std::make_shared<const Snapshot>(7, store.users, store.roles, store.memberships, store.grants,
                                                       store.owners, std::vector<SystemPrivilegeRecord>{rows});
  const Principal bob = Principal::User("u-bob", "bob");
  EXPECT_TRUE(native->ExemptFromPolicies(bob, SystemPrivilege::kExemptRowPolicies));
  const auto ranger = native->WithRanger(Mode(Policies(kShown)));
  EXPECT_FALSE(ranger->ExemptFromPolicies(bob, SystemPrivilege::kExemptRowPolicies));
  EXPECT_TRUE(ranger->ExemptFromPolicies(Principal::Superuser("admin"), SystemPrivilege::kExemptRowPolicies));
}

TEST(RangerSnapshot, IdentityForListings) {
  const auto snapshot = Store().Make()->WithRanger(Mode(Policies(kShown)));
  const auto bob = snapshot->RangerIdentityOf(Principal::User("u-bob", "bob"));
  EXPECT_EQ(bob.user, "bob");
  EXPECT_EQ(bob.groups, (std::set<std::string>{"analysts"}));
  EXPECT_TRUE(Store().Make()->RangerIdentityOf(Principal::User("u-bob", "bob")).user.empty());
}
