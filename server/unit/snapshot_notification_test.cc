#include <gtest/gtest.h>

#include <duckdb.hpp>
#include <duckdb/main/capi_v2/capi_v2_internal.hpp>

#include "authz/authz.hpp"
#include "authz/engine.hpp"
#include "duckdb_v2.hpp"

namespace hardcharger::authz {

class SnapshotNotificationTest : public ::testing::Test {
 protected:
  void SetUp() override {
    chargewire_duckdb::Call([&](auto* e) { return duckdb_v2_environment_create(environment_.out(), e); });
    chargewire_duckdb::Call([&](auto* e) {
      return duckdb_v2_instance_create_with_options(environment_.get(), nullptr, nullptr, 0, instance_.out(), e);
    });
    for (auto* connection : {&admin_connection_, &user_connection_}) {
      chargewire_duckdb::Call(
          [&](auto* e) { return duckdb_v2_connection_create(instance_.get(), connection->out(), e); });
    }
    admin_ = access_.Bind(admin_connection_.get(), {.user_name = "admin", .superuser = true});
    Command("CREATE USER alice");
    Command("CREATE ROLE readers");
    Command("GRANT MANAGE CONFIG TO readers");
    user_ = access_.Bind(user_connection_.get(), {.user_name = "alice"});
  }

  void Command(const char* sql) { admin_->Execute(sql, false, {}); }

  void DuringStatement(const std::function<void()>& change) {
    user_->Execute("SELECT 1", false, [&] {
      change();
      return chargewire::StatementOutcome{};
    });
  }

  void GrantThenDeliverOlderNotification() {
    auto older = access_.engine_->snapshot();
    Command("GRANT readers TO alice");
    ASSERT_GT(access_.engine_->snapshot()->version(), older->version());
    access_.OnSnapshot(*older);
  }

  bool Interrupted() const { return duckdb::capiv2::Convert(user_connection_.get())->context->IsInterrupted(); }

  chargewire_duckdb::Environment environment_;
  chargewire_duckdb::Instance instance_;
  chargewire_duckdb::Connection admin_connection_, user_connection_;
  AccessControl access_{
      {.store_uri = "memory", .administrator_name = "admin", .poll_interval = std::chrono::milliseconds(0)}};
  std::shared_ptr<SessionGuard> admin_, user_;
};

TEST_F(SnapshotNotificationTest, LateNotificationAfterGrantKeepsTheStatementRunning) {
  DuringStatement([&] {
    GrantThenDeliverOlderNotification();
    EXPECT_FALSE(Interrupted());
  });
}

TEST_F(SnapshotNotificationTest, RevocationInterruptsTheRunningStatement) {
  Command("GRANT readers TO alice");
  DuringStatement([&] {
    EXPECT_FALSE(Interrupted());
    Command("REVOKE readers FROM alice");
    EXPECT_TRUE(Interrupted());
  });
}

}  // namespace hardcharger::authz
