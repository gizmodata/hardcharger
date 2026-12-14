// The snapshot of an Iceberg table a transaction that started at a given time reads
// (src/cluster_placement.hpp IcebergSnapshotAtTime), by the rule the iceberg extension reads a
// table with no AT clause by: the pin every node of a distributed statement reads it at.
#include <gtest/gtest.h>

#include <stdexcept>
#include <string>

#include "cluster_placement.hpp"

using hardcharger::IcebergSnapshotAtTime;

namespace {

// Three snapshots written at 100, 200 and 300 with schemas 0, 0 and 1, the table rolled back to
// the second at 400 (the newest snapshot is then not the current one).
const std::string kRolledBack = R"({
  "format-version": 2, "current-snapshot-id": 2, "current-schema-id": 1,
  "snapshots": [
    {"snapshot-id": 1, "timestamp-ms": 100, "schema-id": 0},
    {"snapshot-id": 2, "timestamp-ms": 200, "schema-id": 0},
    {"snapshot-id": 3, "timestamp-ms": 300, "schema-id": 1}],
  "snapshot-log": [
    {"snapshot-id": 1, "timestamp-ms": 100},
    {"snapshot-id": 2, "timestamp-ms": 200},
    {"snapshot-id": 3, "timestamp-ms": 300},
    {"snapshot-id": 2, "timestamp-ms": 400}]})";

int64_t At(const std::string& metadata, int64_t at_ms) {
  auto found = IcebergSnapshotAtTime(metadata, at_ms);
  return found ? found->snapshot_id : -1;
}

}  // namespace

TEST(IcebergSnapshotAt, IsTheNewestSnapshotLogEntryWrittenByThen) {
  EXPECT_EQ(At(kRolledBack, 99), -1);  // nothing yet
  EXPECT_EQ(At(kRolledBack, 100), 1);  // written in that millisecond: seen
  EXPECT_EQ(At(kRolledBack, 299), 2);
  EXPECT_EQ(At(kRolledBack, 300), 3);  // the newest, before the rollback
  EXPECT_EQ(At(kRolledBack, 400), 2);  // rolled back: not the newest snapshot
  EXPECT_EQ(At(kRolledBack, 1'000'000), 2);
  const auto found = IcebergSnapshotAtTime(kRolledBack, 350);
  ASSERT_TRUE(found);
  EXPECT_EQ(found->schema_id, 1);
  EXPECT_EQ(found->current_schema_id, 1);
  EXPECT_EQ(IcebergSnapshotAtTime(kRolledBack, 450)->schema_id, 0);
}

TEST(IcebergSnapshotAt, SkipsLogEntriesOfExpiredSnapshotsAndTakesSnapshotsWithoutALog) {
  // Snapshot 2 expired: its log entries are left behind.
  const std::string expired = R"({"current-schema-id": 0,
    "snapshots": [{"snapshot-id": 1, "timestamp-ms": 100, "schema-id": 0}, {"snapshot-id": 3, "timestamp-ms": 300}],
    "snapshot-log": [{"snapshot-id": 1, "timestamp-ms": 100}, {"snapshot-id": 2, "timestamp-ms": 200},
                     {"snapshot-id": 3, "timestamp-ms": 300}]})";
  EXPECT_EQ(At(expired, 250), 1);
  EXPECT_EQ(At(expired, 300), 3);
  EXPECT_EQ(IcebergSnapshotAtTime(expired, 300)->schema_id, -1);  // a snapshot that names no schema
  // No snapshot-log (it is optional): the newest snapshot written by then. Ids as large as an
  // Iceberg id gets, and negative.
  const std::string unlogged = R"({"snapshots": [
    {"snapshot-id": 9223372036854775807, "timestamp-ms": 100}, {"snapshot-id": -5, "timestamp-ms": 200}]})";
  EXPECT_EQ(At(unlogged, 150), 9223372036854775807);
  EXPECT_EQ(At(unlogged, 200), -5);
  EXPECT_EQ(IcebergSnapshotAtTime(unlogged, 200)->current_schema_id, -1);
  // A table with no snapshot at all.
  EXPECT_EQ(At(R"({"current-snapshot-id": -1, "snapshots": [], "snapshot-log": []})", 1'000'000), -1);
  EXPECT_THROW(IcebergSnapshotAtTime("not json", 0), std::exception);
}
