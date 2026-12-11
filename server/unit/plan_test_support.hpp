// What the plan-based planner's unit tests share: the stand-in cluster (plan_test_cluster.hpp)
// and a small star schema in an in-memory DuckDB.
#pragma once

#include <gtest/gtest.h>

#include <string>

#include "plan_test_cluster.hpp"

namespace hardcharger::plan::testing {

inline void Must(duckdb::Connection& connection, const std::string& sql) {
  auto result = connection.Query(sql);
  ASSERT_FALSE(result->HasError()) << result->GetError() << "\n  in: " << sql;
}

// fact (40,000 rows; k unique, d -> dim, c -> customer, some NULLs), dim (50), customer (2,000).
inline void MakeStarSchema(duckdb::Connection& connection) {
  Must(connection,
       "CREATE TABLE fact AS SELECT i AS k, i % 50 AS d, (i * 7) % 2000 AS c, (i % 9)::INTEGER AS g, "
       "((i * 37) % 10007)::DECIMAL(12, 2) / 100 AS v, CASE WHEN i % 11 = 0 THEN NULL ELSE 's' || (i % 13) END AS s, "
       "DATE '2024-01-01' + (i % 700)::INTEGER AS t, (i % 1000) / 7.0 AS f FROM range(40000) r(i)");
  Must(connection, "CREATE TABLE dim AS SELECT i AS d, 'dim' || i AS name, (i % 5)::INTEGER AS region FROM range(50) r(i)");
  Must(connection,
       "CREATE TABLE customer AS SELECT i AS c, 'cust' || i AS cname, (i % 4)::INTEGER AS segment FROM range(2000) r(i)");
}

}  // namespace hardcharger::plan::testing
