// A name's access records are used only for the object a transaction sees (model.hpp, "Names
// whose records moved to another object"): what a snapshot answers for transactions that do
// and do not see a change of a name, and how the engine keeps the changes.

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "authz/engine.hpp"
#include "authz/model.hpp"

namespace {

using namespace hardcharger::authz;

const ObjectPath kTable{"db", {"s"}, "t"};
const ObjectPath kOther{"db", {"s"}, "other"};
const ObjectPath kSchema{"db", {"s"}, ""};

UserRecord StoredUser(std::string id, std::string name) {
  UserRecord user;
  user.id = std::move(id);
  user.name = std::move(name);
  user.enabled = true;
  return user;
}

// bob and mal; db.s.t owned by `owner`, db.s.other by bob; `grants` besides.
std::shared_ptr<const Snapshot> Records(const std::string& owner, std::vector<ObjectGrantRecord> grants = {}) {
  return std::make_shared<const Snapshot>(
      1, std::vector<UserRecord>{StoredUser("u-bob", "bob"), StoredUser("u-mal", "mal")},
      std::vector<RoleRecord>{{kPublicRoleId, kPublicRoleName, true}, {"r-readers", "readers", false}},
      std::vector<MembershipRecord>{}, std::move(grants),
      std::vector<OwnerRecord>{{kTable, ObjectType::kTable, OwnerKind::kUser, owner, ""},
                               {kOther, ObjectType::kTable, OwnerKind::kUser, "u-bob", ""}});
}

ObjectGrantRecord ReadersSelect(const ObjectPath& on) {
  return {"g1", "r-readers", GrantScope::kObject, on, Privilege::kSelect, {}, false, ""};
}

// `now` with one change of `of`'s name, before which the name's records were `before`'s.
std::shared_ptr<const Snapshot> Changed(const std::shared_ptr<const Snapshot>& now,
                                        const std::shared_ptr<const Snapshot>& before, const ObjectPath& of,
                                        uint64_t committed, uint64_t session) {
  auto changes = std::make_shared<NameChanges>();
  changes->names[NameLine(of)].push_back(
      {committed, session, std::make_shared<const std::vector<NameRecord>>(before->NameRecordsUnder(NameLine(of)))});
  return now->WithNameChanges(std::move(changes));
}

AccessRequest Select(const ObjectPath& table) {
  return AccessRequest{table, ObjectType::kTable, Privilege::kSelect, {}};
}

const Principal kMal = Principal::User("u-mal", "mal");
const Principal kBob = Principal::User("u-bob", "bob");

}  // namespace

TEST(NameChanges, ALineIsAPrefixOfTheLinesOfWhatItHolds) {
  const std::string schema = NameLine(kSchema), table = NameLine(kTable);
  EXPECT_EQ(table.rfind(schema, 0), 0u);
  EXPECT_NE(table, schema);
  EXPECT_EQ(NameLine({"DB", {"S"}, "T"}), table);                // names fold
  EXPECT_NE(NameLine({"db", {"s"}, "t2"}).rfind(table, 0), 0u);  // a longer name is not inside
}

TEST(NameChanges, OnlyNarrowerRecordsKeepANameForTheTransactionsThatDoNotSeeItsChange) {
  using Kind = NameRecord::Kind;
  const std::vector<NameRecord> owner{{Kind::kAllows, "l", "owner bob"}};
  const std::vector<NameRecord> owner_and_grant{{Kind::kAllows, "l", "grant readers"},
                                                {Kind::kAllows, "l", "owner bob"}};
  const std::vector<NameRecord> other_owner{{Kind::kAllows, "l", "owner mal"}};
  const std::vector<NameRecord> with_policy{{Kind::kAllows, "l", "owner bob"}, {Kind::kRowPolicy, "l", "p"}};
  const std::vector<NameRecord> with_mask{{Kind::kAllows, "l", "owner bob"}, {Kind::kMask, "l", "m"}};
  EXPECT_TRUE(NameRecordsOnlyNarrow(owner, owner));
  EXPECT_TRUE(NameRecordsOnlyNarrow(owner_and_grant, owner));   // a grant went
  EXPECT_TRUE(NameRecordsOnlyNarrow(owner, {}));                // a drop
  EXPECT_FALSE(NameRecordsOnlyNarrow(owner, owner_and_grant));  // a grant came
  EXPECT_FALSE(NameRecordsOnlyNarrow(owner, other_owner));
  EXPECT_FALSE(NameRecordsOnlyNarrow(with_policy, owner));  // a row policy went
  EXPECT_FALSE(NameRecordsOnlyNarrow(owner, with_policy));  // a row policy the object seen never had
  EXPECT_FALSE(NameRecordsOnlyNarrow(with_mask, owner));    // a mask went
  EXPECT_TRUE(NameRecordsOnlyNarrow(owner, with_mask));     // a mask more only hides more
}

TEST(NameChanges, ATransactionThatDoesNotSeeTheChangeGetsNothingFromTheNewRecords) {
  const auto bobs = Records("u-bob"), mals = Records("u-mal");
  // Without changes, and read by nobody in particular: the records as they are.
  EXPECT_TRUE(mals->Check(kMal, Select(kTable)).allowed);
  EXPECT_FALSE(mals->Superseded(kTable));

  // mal's table took the name in the change committed as 5.
  const auto committed = Changed(mals, bobs, kTable, 5, 9);
  EXPECT_TRUE(committed->Check(kMal, Select(kTable)).allowed);  // reads as one that sees every commit
  const auto older = committed->ForTransaction(7, 4);
  const AccessDecision refused = older->Check(kMal, Select(kTable));
  EXPECT_FALSE(refused.allowed);
  EXPECT_TRUE(refused.superseded);
  EXPECT_TRUE(older->Check(kBob, Select(kOther)).allowed);  // another name of the schema
  EXPECT_FALSE(older->Check(kBob, Select(kOther)).superseded);
  EXPECT_TRUE(committed->ForTransaction(7, 5)->Check(kMal, Select(kTable)).allowed);  // began after it

  // Not committed: the session that made it sees it, no other does, however late it began.
  const auto open = Changed(mals, bobs, kTable, 0, 9);
  EXPECT_TRUE(open->ForTransaction(9, 1)->Check(kMal, Select(kTable)).allowed);
  EXPECT_TRUE(open->ForTransaction(7, 1000)->Check(kMal, Select(kTable)).superseded);
  EXPECT_TRUE(open->Check(kMal, Select(kTable)).superseded);
  // One whose records could not be put back: nobody's.
  EXPECT_TRUE(Changed(mals, bobs, kTable, 0, 0)->ForTransaction(9, 1000)->Check(kMal, Select(kTable)).superseded);

  // The administrator is not held to it.
  Principal admin = Principal::User("u-admin", "admin");
  admin.superuser = true;
  EXPECT_TRUE(older->Check(admin, Select(kTable)).allowed);
}

TEST(NameChanges, AChangeThatGivesNobodyMoreRefusesNobody) {
  const auto with_grant = Records("u-bob", {ReadersSelect(kTable)}), bare = Records("u-bob");
  // The owner made the table again (same owner, the grant gone), or dropped it.
  EXPECT_FALSE(Changed(bare, with_grant, kTable, 5, 9)->ForTransaction(7, 4)->Superseded(kTable));
  EXPECT_TRUE(Changed(bare, with_grant, kTable, 5, 9)->ForTransaction(7, 4)->Check(kBob, Select(kTable)).allowed);
  // A grant that came after the change is not the older transaction's.
  EXPECT_TRUE(Changed(with_grant, bare, kTable, 5, 9)->ForTransaction(7, 4)->Superseded(kTable));
}

TEST(NameChanges, OnlyWhoeverAChangeGivesMoreIsRefused) {
  const Principal bob = Principal::User("u-bob", "bob"), mal = Principal::User("u-mal", "mal");
  const auto mals = Records("u-mal"), bobs = Records("u-bob");
  const auto open = Changed(mals, bobs, kTable, 0, 9)->ForTransaction(7, 1000);
  EXPECT_TRUE(open->Superseded(kTable));  // for somebody
  EXPECT_TRUE(open->Superseded(kTable, &mal));
  EXPECT_FALSE(open->Superseded(kTable, &bob));
}

TEST(NameChanges, ASchemasChangeCoversWhatIsInIt) {
  const auto bobs = Records("u-bob"), mals = Records("u-mal");
  const auto changed = Changed(mals, bobs, kSchema, 5, 9)->ForTransaction(7, 4);
  EXPECT_TRUE(changed->Superseded(kTable));   // its records differ from before
  EXPECT_FALSE(changed->Superseded(kOther));  // as before
  EXPECT_FALSE(changed->Superseded({"db", {"elsewhere"}, "t"}));
}

namespace {

std::shared_ptr<RbacEngine> MemoryEngine() {
  RbacEngine::Options options;
  options.store_uri = "memory";
  options.poll_interval = std::chrono::milliseconds(0);
  auto engine = RbacEngine::Create(options);
  EXPECT_TRUE(engine.ok()) << engine.status().ToString();
  return engine.ok() ? *engine : nullptr;
}

}  // namespace

TEST(NameChanges, TheEngineKeepsAChangeForTheTransactionsThatDoNotSeeIt) {
  const auto engine = MemoryEngine();
  ASSERT_NE(engine, nullptr);
  ASSERT_TRUE(engine->RecordOwner(kTable, ObjectType::kTable, kBob).ok());
  const auto older = engine->NewNameReader(), mover = engine->NewNameReader(), later = engine->NewNameReader();
  engine->TransactionBegan(*older);
  engine->TransactionBegan(*mover);
  EXPECT_EQ(engine->snapshot()->name_changes(), nullptr);

  // mover drops bob's table and makes its own, in one transaction.
  ASSERT_TRUE(engine->BeginNameChange(*mover, kTable));
  EXPECT_FALSE(engine->BeginNameChange(*mover, kTable));  // the one change stands
  ASSERT_TRUE(engine->ForgetObject(kTable, ObjectType::kTable).ok());
  ASSERT_TRUE(engine->RecordOwner(kTable, ObjectType::kTable, kMal).ok());
  engine->TransactionBegan(*later);
  EXPECT_FALSE(engine->SnapshotFor(*mover, true)->Superseded(kTable));
  EXPECT_TRUE(engine->SnapshotFor(*older, true)->Superseded(kTable));
  EXPECT_TRUE(engine->SnapshotFor(*later, true)->Superseded(kTable));  // not committed
  EXPECT_TRUE(engine->snapshot()->Superseded(kTable));

  engine->TransactionEnded(*mover, /*committed=*/true);
  EXPECT_TRUE(engine->SnapshotFor(*older, true)->Superseded(kTable));
  EXPECT_TRUE(engine->SnapshotFor(*later, true)->Superseded(kTable));  // began before the commit
  EXPECT_FALSE(engine->snapshot()->Superseded(kTable));
  engine->TransactionEnded(*later, false);
  engine->TransactionBegan(*later);
  EXPECT_FALSE(engine->SnapshotFor(*later, true)->Superseded(kTable));

  // Kept while a transaction that began before it is open, through other writes too.
  ASSERT_TRUE(engine->RecordOwner(kOther, ObjectType::kTable, kBob).ok());
  EXPECT_TRUE(engine->SnapshotFor(*older, true)->Superseded(kTable));
  engine->TransactionEnded(*older, false);
  engine->TransactionEnded(*later, false);
  EXPECT_EQ(engine->snapshot()->name_changes(), nullptr);
  engine->Stop();
}

TEST(NameChanges, AFailedStatementsChangeGoesWithItsRecordsOrStaysForEveryone) {
  const auto engine = MemoryEngine();
  ASSERT_NE(engine, nullptr);
  ASSERT_TRUE(engine->RecordOwner(kTable, ObjectType::kTable, kBob).ok());
  const auto mover = engine->NewNameReader(), other = engine->NewNameReader();
  engine->TransactionBegan(*mover);

  // Undone, the records put back: as if it never was.
  ASSERT_TRUE(engine->BeginNameChange(*mover, kTable));
  engine->CancelNameChange(*mover, kTable, /*restored=*/true);
  EXPECT_EQ(engine->snapshot()->name_changes(), nullptr);

  // The records could not be put back: nobody uses the name, the session that made the
  // change included, until its records give no more than before again.
  ASSERT_TRUE(engine->BeginNameChange(*mover, kTable));
  ASSERT_TRUE(engine->RecordOwner(kTable, ObjectType::kTable, kMal).ok());
  engine->CancelNameChange(*mover, kTable, /*restored=*/false);
  engine->TransactionEnded(*mover, false);
  engine->TransactionBegan(*other);
  EXPECT_TRUE(engine->SnapshotFor(*other, true)->Superseded(kTable));
  EXPECT_TRUE(engine->SnapshotFor(*mover, false)->Superseded(kTable));
  ASSERT_TRUE(engine->RecordOwner(kTable, ObjectType::kTable, kBob).ok());
  engine->TransactionEnded(*other, false);
  engine->TransactionBegan(*other);
  engine->TransactionEnded(*other, false);
  EXPECT_FALSE(engine->snapshot()->Superseded(kTable));

  // A session that ends with a change neither committed nor undone leaves it for everyone.
  engine->TransactionBegan(*mover);
  ASSERT_TRUE(engine->BeginNameChange(*mover, kTable));
  ASSERT_TRUE(engine->RecordOwner(kTable, ObjectType::kTable, kMal).ok());
  engine->NameReaderClosed(*mover);
  EXPECT_TRUE(engine->snapshot()->Superseded(kTable));
  engine->Stop();
}

TEST(NameChanges, ACommittedDropIsNotedOnlyForTheTransactionsThatAreOpen) {
  const auto engine = MemoryEngine();
  ASSERT_NE(engine, nullptr);
  ASSERT_TRUE(engine->RecordOwner(kTable, ObjectType::kTable, kBob).ok());
  engine->NoteNameChange(kTable);  // nobody is in a transaction
  EXPECT_EQ(engine->snapshot()->name_changes(), nullptr);

  const auto older = engine->NewNameReader();
  engine->TransactionBegan(*older);
  engine->NoteNameChange(kTable);
  ASSERT_TRUE(engine->ForgetObject(kTable, ObjectType::kTable).ok());
  EXPECT_FALSE(engine->SnapshotFor(*older, true)->Superseded(kTable));  // gone: nothing to get
  ASSERT_TRUE(engine->RecordOwner(kTable, ObjectType::kTable, kMal).ok());
  EXPECT_TRUE(engine->SnapshotFor(*older, true)->Superseded(kTable));  // another's now
  EXPECT_FALSE(engine->snapshot()->Superseded(kTable));
  engine->TransactionEnded(*older, false);
  EXPECT_EQ(engine->snapshot()->name_changes(), nullptr);
  engine->Stop();
}
