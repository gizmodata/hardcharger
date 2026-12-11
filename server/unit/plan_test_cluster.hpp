// A stand-in cluster for the plan-based planner's tests: one DuckDB instance that runs a stage
// plan's tasks in order, each on its own SQL, with a temp table per task's output, and
// results as comparable rows. The oracle everywhere is the statement itself on that instance.
// No test framework in here, so tools outside the unit tests can use it too.
#pragma once

#include <algorithm>
#include <cstdio>
#include <duckdb.hpp>
#include <duckdb/common/string_util.hpp>
#include <duckdb/catalog/catalog_entry/table_catalog_entry.hpp>
#include <duckdb/planner/operator/logical_get.hpp>
#include <duckdb/planner/logical_operator.hpp>
#include <map>
#include <string>
#include <vector>

#include "plan/placement.hpp"

namespace hardcharger::plan::testing {

inline std::string Cell(const duckdb::Value& value) {
  if (value.IsNull()) return "NULL";
  const auto id = value.type().id();
  if (id == duckdb::LogicalTypeId::DOUBLE || id == duckdb::LogicalTypeId::FLOAT) {
    char buffer[64];
    snprintf(buffer, sizeof(buffer), "%.9g", value.GetValue<double>());
    return buffer;
  }
  return value.ToString();
}

struct Rows {
  std::vector<std::string> types;
  std::vector<std::string> rows;
  std::string error;
};

inline Rows Query(duckdb::Connection& connection, const std::string& sql) {
  Rows out;
  auto result = connection.Query(sql);
  if (result->HasError()) {
    out.error = result->GetError();
    return out;
  }
  for (const auto& type : result->GetTypes()) out.types.push_back(type.ToString());
  for (;;) {
    auto chunk = result->Fetch();
    if (!chunk || chunk->size() == 0) break;
    for (duckdb::idx_t r = 0; r < chunk->size(); ++r) {
      std::string row;
      for (duckdb::idx_t c = 0; c < chunk->ColumnCount(); ++c) row += Cell(chunk->GetValue(c, r)) + "|";
      out.rows.push_back(std::move(row));
    }
  }
  return out;
}

// "" when `actual` equals `expected` (in order when `ordered`), else what differs.
inline std::string Difference(Rows expected, Rows actual, bool ordered) {
  if (!expected.error.empty() || !actual.error.empty()) return "error: [" + expected.error + "] vs [" + actual.error + "]";
  if (expected.types != actual.types) {
    std::string a, b;
    for (const auto& t : expected.types) a += t + ",";
    for (const auto& t : actual.types) b += t + ",";
    return "types differ: " + a + " vs " + b;
  }
  if (expected.rows.size() != actual.rows.size()) {
    return "row counts differ: " + std::to_string(expected.rows.size()) + " vs " + std::to_string(actual.rows.size());
  }
  if (!ordered) {
    std::sort(expected.rows.begin(), expected.rows.end());
    std::sort(actual.rows.begin(), actual.rows.end());
  }
  for (size_t i = 0; i < expected.rows.size(); ++i) {
    if (expected.rows[i] != actual.rows[i]) return "row " + std::to_string(i) + ": " + expected.rows[i] + " vs " + actual.rows[i];
  }
  return "";
}

// How the tests' stand-in cluster reads a table: `shared` tables are readable by every task,
// `hash` shares a table out by hash of a column (no rule a planner can use), `range` by
// ranges of a column over [0, top) with the cuts of its family.
struct TestTable {
  bool shared = true;
  std::string hash;
  std::string range;
  int64_t top = 0;
  int family = 0;
};

inline ScanInfo TestScan(const std::map<std::string, TestTable>& tables, duckdb::LogicalGet& get, int tasks) {
  ScanInfo info;
  auto table = get.GetTable();
  if (!table) return info;
  auto found = tables.find(table->name.GetIdentifierName());
  if (found == tables.end()) return info;
  info.shared = found->second.shared;
  if (found->second.hash.empty() && found->second.range.empty()) return info;
  ScanSplit split;
  for (int task = 0; task < tasks; ++task) {
    if (!found->second.hash.empty()) {
      split.predicates.push_back("hash(" + ScanColumn(get, found->second.hash) + ") % " + std::to_string(tasks) + " = " + std::to_string(task));
      continue;
    }
    const std::string column = ScanColumn(get, found->second.range);
    const int64_t low = found->second.top * task / tasks, high = found->second.top * (task + 1) / tasks;
    std::string predicate;
    if (task > 0) predicate = column + " >= " + std::to_string(low);
    if (task + 1 < tasks) predicate += (predicate.empty() ? "" : " AND ") + column + " < " + std::to_string(high);
    if (predicate.empty()) predicate = "true";
    if (task == 0) predicate = "(" + predicate + ") OR " + column + " IS NULL";
    split.predicates.push_back(predicate);
  }
  if (!found->second.range.empty()) {
    split.kind = Distribution::Kind::kRange;
    split.key = found->second.range;
    split.family = found->second.family;
  }
  info.split = std::move(split);
  return info;
}

// Stage rows in the stand-in cluster: temp tables of one DuckDB instance, <prefix>s<stage>t<task>
// (and p<partition> under a hash exchange).
inline std::string TestInputSql(const std::string& prefix, const InputRef& input) {
  std::string sql;
  for (int producer = 0; producer < input.producer_tasks; ++producer) {
    sql += (producer ? " UNION ALL " : "") + std::string("SELECT * FROM ") + prefix + "s" + std::to_string(input.stage) + "t" + std::to_string(producer);
    // A reader that does not know its task (-1) names no table: an error, never another task's rows.
    if (input.output == Output::kHash) sql += "p" + (input.task < 0 ? std::string("_unknown_task") : std::to_string(input.task));
  }
  return sql;
}

// The filters a hash stage's sink built of the keys it sent (Stage::sink_filter_bytes), one row per task, as the
// stand-in cluster keeps them: <prefix>s<stage>t<task>f.
inline std::string TestSinkFilterSql(const std::string& prefix, int stage, int tasks) {
  std::string sql;
  for (int task = 0; task < tasks; ++task) {
    sql += (task ? " UNION ALL " : "") + std::string("SELECT f FROM ") + prefix + "s" + std::to_string(stage) + "t" + std::to_string(task) + "f";
  }
  return sql;
}

// Runs the stages as a cluster would, in order, every task on its own SQL, and gives the result.
// A stage with one statement for all its tasks (PlacementOptions::task_names) runs it once per
// task, with the variable hc_task holding the task's name.
inline Rows RunStages(duckdb::Connection& connection, const StagePlan& plan, const std::string& prefix,
                      const std::vector<std::string>* task_names = nullptr) {
  Rows result;
  std::vector<std::string> made_tables;
  // Thousands of leftover tables would slow the catalog down.
  auto drop = [&] {
    for (const auto& table : made_tables) connection.Query("DROP TABLE " + table);
  };
  for (const auto& stage : plan.stages) {
    const bool one_statement = task_names && stage.on_workers && stage.task_sql.size() == 1;
    const size_t tasks = one_statement ? task_names->size() : stage.task_sql.size();
    for (size_t task = 0; task < tasks; ++task) {
      const std::string name = prefix + "s" + std::to_string(stage.id) + "t" + std::to_string(task);
      const std::string& task_sql = stage.task_sql[one_statement ? 0 : task];
      if (one_statement) {
        auto set = connection.Query("SET VARIABLE hc_task = '" + duckdb::StringUtil::Replace((*task_names)[task], "'", "''") + "'");
        if (set->HasError()) {
          result.error = set->GetError();
          drop();
          return result;
        }
      }
      if (stage.output == Output::kResult) {
        result = Query(connection, task_sql);
        if (!result.error.empty()) result.error += "\n  in: " + task_sql;
        drop();
        return result;
      }
      auto made = connection.Query("CREATE TEMP TABLE " + name + " AS " + task_sql);
      if (made->HasError()) {
        result.error = "stage " + std::to_string(stage.id) + " task " + std::to_string(task) + ": " + made->GetError() + "\n  in: " + task_sql;
        drop();
        return result;
      }
      made_tables.push_back(name);
      if (stage.output != Output::kHash) continue;
      std::string keys;
      for (int key = 0; key < stage.key_columns; ++key) {
        keys += (key ? ", k" : "k") + std::to_string(key);
      }
      if (stage.sink_filter_bytes > 0) {
        // The sink's filter: the hash it partitions by, of the rows whose keys are all there.
        std::string present;
        for (int key = 0; key < stage.key_columns; ++key) present += (key ? " AND k" : "k") + std::to_string(key) + " IS NOT NULL";
        auto built = connection.Query("CREATE TEMP TABLE " + name + "f AS SELECT hardcharger_runtime_filter_build(hash(" + keys + "), " +
                                      std::to_string(stage.sink_filter_bytes) + ") AS f FROM " + name + " WHERE " + present);
        if (built->HasError()) {
          result.error = "stage " + std::to_string(stage.id) + " filter: " + built->GetError();
          drop();
          return result;
        }
        made_tables.push_back(name + "f");
      }
      for (int partition = 0; partition < plan.tasks; ++partition) {
        auto split = connection.Query("CREATE TEMP TABLE " + name + "p" + std::to_string(partition) + " AS SELECT * EXCLUDE (" + keys + ") FROM " +
                                      name + " WHERE hash(" + keys + ") % " + std::to_string(plan.tasks) + " = " + std::to_string(partition));
        if (split->HasError()) {
          result.error = "stage " + std::to_string(stage.id) + " partition: " + split->GetError();
          drop();
          return result;
        }
        made_tables.push_back(name + "p" + std::to_string(partition));
      }
    }
  }
  drop();
  result.error = "the plan has no result stage";
  return result;
}

// "hash,hash,gather,result": what each stage does with its rows, in order.
inline std::string Outputs(const StagePlan& plan) {
  std::string out;
  for (const auto& stage : plan.stages) {
    out += out.empty() ? "" : ",";
    out += stage.on_workers ? "" : "1:";
    out += stage.output == Output::kResult ? "result" : stage.output == Output::kGather ? "gather" : stage.output == Output::kHash ? "hash" : "broadcast";
  }
  return out;
}

template <class T>
T* FindOperator(duckdb::LogicalOperator& op, duckdb::LogicalOperatorType type) {
  if (op.type == type) return &op.Cast<T>();
  for (auto& child : op.children) {
    if (auto* found = FindOperator<T>(*child, type)) return found;
  }
  return nullptr;
}

}  // namespace hardcharger::plan::testing
