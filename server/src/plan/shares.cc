#include "plan/shares.hpp"

#include <duckdb/common/multi_file/multi_file_list.hpp>
#include <duckdb/common/multi_file/multi_file_states.hpp>
#include <duckdb/common/string_util.hpp>
#include <duckdb/planner/expression/bound_cast_expression.hpp>
#include <duckdb/planner/expression/bound_columnref_expression.hpp>
#include <duckdb/planner/expression/bound_function_expression.hpp>
#include <duckdb/planner/operator/logical_aggregate.hpp>
#include <duckdb/planner/operator/logical_comparison_join.hpp>
#include <duckdb/planner/operator/logical_get.hpp>
#include <duckdb/planner/operator/logical_projection.hpp>

#include <algorithm>
#include <cmath>
#include <map>
#include <numeric>

namespace hardcharger::plan {

namespace dd = duckdb;

std::optional<std::vector<ScanFile>> BoundFiles(dd::LogicalGet& get) {
  bool has_filename = false;
  for (const auto& entry : get.virtual_columns) has_filename = has_filename || entry.second.name.GetIdentifierName() == "filename";
  auto* bound = has_filename ? dynamic_cast<dd::MultiFileBindData*>(get.bind_data.get()) : nullptr;
  if (!bound || !bound->file_list) return std::nullopt;
  std::vector<ScanFile> files;
  for (const auto& file : bound->file_list->GetAllFiles()) {
    ScanFile out;
    out.path = file.path;
    if (file.extended_info) {
      auto size = file.extended_info->options.find("file_size");
      if (size != file.extended_info->options.end() && !size->second.IsNull()) out.bytes = size->second.GetValue<int64_t>();
    }
    files.push_back(std::move(out));
  }
  return files;
}

std::optional<ScanSplit> FileShares(const std::vector<ScanFile>& files, int tasks, FileBalance* balance) {
  if (files.size() < 2 || tasks < 2) return std::nullopt;
  // A task has its files by name, so every copy of a file listed more than once is one task's:
  // each path once here, weighing as many times as it is listed.
  std::vector<ScanFile> distinct;
  {
    std::map<std::string, size_t> at;
    for (const auto& file : files) {
      auto [found, added] = at.try_emplace(file.path, distinct.size());
      if (added) {
        distinct.push_back(file);
      } else {
        distinct[found->second].bytes += file.bytes;
      }
    }
  }
  if (distinct.size() < 2) return std::nullopt;
  std::vector<const ScanFile*> order;
  // By bytes when any size is known: an entry without one (a DuckLake's inlined rows) is small.
  bool sized = false;
  for (const auto& file : distinct) {
    order.push_back(&file);
    sized = sized || file.bytes > 0;
  }
  // Biggest first; the path settles ties, so every planning of the same files agrees.
  std::sort(order.begin(), order.end(), [&](const ScanFile* a, const ScanFile* b) {
    if (sized && a->bytes != b->bytes) return a->bytes > b->bytes;
    return a->path < b->path;
  });
  std::vector<std::vector<const ScanFile*>> shares(tasks);
  std::vector<int64_t> weight(tasks, 0);
  for (const auto* file : order) {
    const auto least = std::min_element(weight.begin(), weight.end()) - weight.begin();
    shares[least].push_back(file);
    weight[least] += sized ? std::max<int64_t>(file->bytes, 1) : 1;
  }
  // Paths identify exact files, even when the caller's default collation
  // considers distinct names equal. Use the same byte ordering as std::string.
  const std::string path = "filename COLLATE \"binary\"";
  // DuckDB evaluates a filename filter against each candidate file before opening
  // it. A long IN list makes even an idle reader copy and evaluate that whole
  // expression per file. Try one contiguous path range per node for large lists,
  // retaining the greedy split if the ranges would unbalance the bytes.
  const size_t count = static_cast<size_t>(tasks);
  if (order.size() > 1024 && order.size() > 2 * count) {
    std::sort(order.begin(), order.end(), [](const ScanFile* a, const ScanFile* b) { return a->path < b->path; });
    const int64_t total = std::accumulate(weight.begin(), weight.end(), int64_t{0});
    std::vector<int64_t> prefix{0};
    prefix.reserve(order.size() + 1);
    for (const auto* file : order) prefix.push_back(prefix.back() + (sized ? std::max<int64_t>(file->bytes, 1) : 1));
    std::vector<size_t> cuts{0};
    for (size_t i = 1; i < count; ++i) {
      // Nearest cumulative weight, leaving at least one distinct path for every node.
      const double target = static_cast<double>(total) * i / count;
      const size_t first = cuts.back() + 1;
      const size_t last = order.size() - (count - i);
      size_t cut = std::lower_bound(prefix.begin() + first, prefix.begin() + last, target) - prefix.begin();
      if (cut > first && target - prefix[cut - 1] <= prefix[cut] - target) --cut;
      cuts.push_back(cut);
    }
    cuts.push_back(order.size());
    int64_t most = 0;
    for (size_t i = 0; i < count; ++i) most = std::max(most, prefix[cuts[i + 1]] - prefix[cuts[i]]);
    if (most <= 1.10 * *std::max_element(weight.begin(), weight.end())) {
      // Open ends cover unlisted paths; task zero takes NULLs too.
      auto bound = [&](size_t i) { return "'" + dd::StringUtil::Replace(order[cuts[i]]->path, "'", "''") + "'"; };
      ScanSplit split;
      for (size_t i = 0; i < count; ++i) {
        split.share.counts.push_back(cuts[i + 1] - cuts[i]);
        if (i == 0)
          split.predicates.push_back("(filename IS NULL OR " + path + " < " + bound(1) + ")");
        else {
          std::string predicate = path + " >= " + bound(i);
          if (i + 1 < count) predicate += " AND " + path + " < " + bound(i + 1);
          split.predicates.push_back(std::move(predicate));
        }
      }
      if (balance) {
        balance->heaviest = static_cast<double>(most) / static_cast<double>(total);
        balance->idle = 0;
      }
      return split;
    }
  }
  if (balance) {
    int64_t all = 0;
    for (int64_t one : weight) all += one;
    balance->heaviest = static_cast<double>(*std::max_element(weight.begin(), weight.end())) / static_cast<double>(std::max<int64_t>(all, 1));
    balance->idle = static_cast<int>(std::count_if(shares.begin(), shares.end(), [](const auto& share) { return share.empty(); }));
  }
  auto list = [](const std::vector<const ScanFile*>& of) {
    std::string out;
    for (const auto* file : of) out += (out.empty() ? "'" : ", '") + dd::StringUtil::Replace(file->path, "'", "''") + "'";
    return out;
  };
  ScanSplit split;
  for (const auto& share : shares) split.share.counts.push_back(share.size());
  std::vector<const ScanFile*> others;
  for (int task = 1; task < tasks; ++task) others.insert(others.end(), shares[task].begin(), shares[task].end());
  // Everything that is not another task's: this task's files, and rows of no listed file.
  split.predicates.push_back(others.empty() ? "TRUE" : "COALESCE(NOT (" + path + " IN (" + list(others) + ")), TRUE)");
  for (int task = 1; task < tasks; ++task) {
    // IS TRUE keeps the test a per-file constant inside the scan (an unguarded IN over many
    // constants becomes a join probing every row) and gives rows without a file to the first task.
    split.predicates.push_back(shares[task].empty() ? "FALSE"
                                                    : "(" + path + " IN (" + list(shares[task]) + ")) IS TRUE");
  }
  return split;
}

std::optional<std::vector<int64_t>> RowCuts(const std::vector<std::vector<int64_t>>& files, int tasks, double* heaviest,
                                            std::vector<size_t>* touched) {
  if (tasks < 2 || files.empty()) return std::nullopt;
  const size_t count = static_cast<size_t>(tasks);
  std::vector<int64_t> rows;    // each file's
  std::vector<int64_t> starts;  // of every file's row groups after its first
  int64_t total = 0, longest = 0;
  for (const auto& groups : files) {
    int64_t at = 0;
    for (int64_t group : groups) {
      if (group < 0) return std::nullopt;
      if (at > 0 && group > 0) starts.push_back(at);
      at += group;
    }
    rows.push_back(at);
    total += at;
    longest = std::max(longest, at);
  }
  if (total < static_cast<int64_t>(count)) return std::nullopt;
  std::sort(starts.begin(), starts.end());
  starts.erase(std::unique(starts.begin(), starts.end()), starts.end());
  // The rows numbered below `cut`, over all the files.
  const auto before = [&](int64_t cut) {
    double sum = 0;
    for (int64_t of : rows) sum += static_cast<double>(std::min(of, cut));
    return sum;
  };
  const double share = static_cast<double>(total) / static_cast<double>(count);
  std::vector<int64_t> cuts;
  for (size_t i = 1; i < count; ++i) {
    const double target = share * static_cast<double>(i);
    // The first row number with that many rows before it.
    int64_t low = 0, high = longest;
    while (low < high) {
      const int64_t middle = low + (high - low) / 2;
      if (before(middle) >= target) {
        high = middle;
      } else {
        low = middle + 1;
      }
    }
    int64_t cut = low;
    // A row group's start near it: no row group is then read for two tasks.
    const auto after = std::lower_bound(starts.begin(), starts.end(), cut);
    double off = share / 4;
    for (const auto candidate : {after, after == starts.begin() ? starts.end() : after - 1}) {
      if (candidate == starts.end()) continue;
      const double candidate_off = std::abs(before(*candidate) - target);
      if (candidate_off <= off) {
        off = candidate_off;
        cut = *candidate;
      }
    }
    if (cut <= (cuts.empty() ? 0 : cuts.back()) || cut >= longest) return std::nullopt;
    cuts.push_back(cut);
  }
  // What each task reads: every row group its range touches, whole. Within each file
  // both the groups and ranges are ordered. Advance past each range just once.
  std::vector<double> work(count, 0);
  std::vector<size_t> groups_per_task(count, 0);
  for (const auto& groups : files) {
    int64_t at = 0;
    size_t first = 0;
    for (int64_t group : groups) {
      if (!group) continue;
      const int64_t end = at + group;
      while (first < cuts.size() && cuts[first] <= at) ++first;
      for (size_t i = first; i < count; ++i) {
        work[i] += static_cast<double>(group);
        ++groups_per_task[i];
        if (i == cuts.size() || end <= cuts[i]) break;
      }
      at = end;
    }
  }
  double read = 0;
  for (double one : work) read += one;
  const double shares = count == 2 ? 1.5 : 2.0;
  const double most = *std::max_element(work.begin(), work.end());
  if (2 * read > 3 * static_cast<double>(total) || most > shares * share) return std::nullopt;
  if (heaviest) *heaviest = most / static_cast<double>(total);
  if (touched) *touched = std::move(groups_per_task);
  return cuts;
}

ScanSplit RowShares(const std::string& row_number, const std::vector<int64_t>& cuts) {
  ScanSplit split;
  // Half-open ranges that together are every row number: a row is in exactly one.
  for (size_t task = 0; task <= cuts.size(); ++task) {
    std::string predicate;
    if (task > 0) predicate = row_number + " >= " + std::to_string(cuts[task - 1]);
    if (task < cuts.size()) predicate += (predicate.empty() ? "" : " AND ") + row_number + " < " + std::to_string(cuts[task]);
    split.predicates.push_back(predicate.empty() ? "TRUE" : predicate);
  }
  return split;
}

std::optional<std::vector<int64_t>> RangeCuts(const std::vector<KeyBound>& files, int tasks, std::vector<int64_t> cuts) {
  if (tasks < 2) return std::nullopt;
  const size_t count = static_cast<size_t>(tasks);
  std::vector<KeyBound> bounds;
  double total = 0;
  for (const auto& file : files) {
    if (file.weight < 0 || (!file.only_nulls && file.low > file.high)) return std::nullopt;
    total += file.weight;
    if (!file.only_nulls) bounds.push_back(file);
  }
  if (bounds.size() < count || total <= 0) return std::nullopt;
  std::stable_sort(bounds.begin(), bounds.end(), [](const KeyBound& a, const KeyBound& b) { return a.low < b.low; });
  if (cuts.empty()) {
    double keyed = 0, before = 0;
    for (const auto& bound : bounds) keyed += bound.weight;
    size_t next = 0;
    for (size_t i = 1; i < count; ++i) {
      // The first file at or past this task's share starts the next range.
      while (next < bounds.size() && before < keyed * static_cast<double>(i) / static_cast<double>(count)) before += bounds[next++].weight;
      if (next >= bounds.size()) return std::nullopt;
      const int64_t start = bounds[next].low;
      if (start <= (cuts.empty() ? bounds.front().low : cuts.back())) return std::nullopt;
      cuts.push_back(start);
    }
  } else if (cuts.size() + 1 != count || !std::is_sorted(cuts.begin(), cuts.end()) ||
             std::adjacent_find(cuts.begin(), cuts.end()) != cuts.end()) {
    return std::nullopt;
  }
  size_t opened = 0;
  std::vector<double> work(count, 0);
  for (const auto& file : files) {
    for (size_t i = 0; i < count; ++i) {
      const bool in_range = !file.only_nulls && (i == 0 || file.high >= cuts[i - 1]) && (i == cuts.size() || file.low < cuts[i]);
      if ((i == 0 && file.nulls) || in_range) {
        work[i] += file.weight;
        ++opened;
      }
    }
  }
  const double shares = count == 2 ? 1.5 : 2.0;
  if (2 * opened > 3 * files.size() || *std::max_element(work.begin(), work.end()) > shares * total / static_cast<double>(count)) {
    return std::nullopt;
  }
  return cuts;
}

ScanSplit RangeShares(const std::string& key_column, const std::string& key, const std::vector<int64_t>& cuts, int family) {
  ScanSplit split;
  split.kind = Distribution::Kind::kRange;
  split.key = key;
  split.family = family;
  // Half-open ranges that together are every integer, and NULL with the first: a row is in
  // exactly one whatever file it is in.
  for (size_t task = 0; task <= cuts.size(); ++task) {
    std::string predicate;
    if (task > 0) predicate = key_column + " >= " + std::to_string(cuts[task - 1]);
    if (task < cuts.size()) predicate += (predicate.empty() ? "" : " AND ") + key_column + " < " + std::to_string(cuts[task]);
    if (predicate.empty()) predicate = "TRUE";
    if (task == 0 && !cuts.empty()) predicate = "(" + predicate + " OR " + key_column + " IS NULL)";
    split.predicates.push_back(std::move(predicate));
  }
  return split;
}

namespace {

using ColumnId = std::pair<uint64_t, uint64_t>;        // a binding: table index, column index
using KeyId = std::pair<uint64_t, std::string>;        // a scan's column: table index, name

// The column an expression passes on in its order: the column, or a cast of it between integer types.
const dd::BoundColumnRefExpression* PassedOn(const dd::Expression& expression) {
  if (expression.GetExpressionClass() == dd::ExpressionClass::BOUND_COLUMN_REF) return &expression.Cast<dd::BoundColumnRefExpression>();
  if (!dd::BoundCastExpression::IsCast(expression)) return nullptr;
  auto& cast = expression.Cast<dd::BoundFunctionExpression>();
  auto& child = dd::BoundCastExpression::Child(cast);
  if (dd::BoundCastExpression::IsTryCast(cast) || child.GetExpressionClass() != dd::ExpressionClass::BOUND_COLUMN_REF ||
      !dd::BoundCastExpression::SourceType(cast).IsIntegral() || !dd::BoundCastExpression::TargetType(cast).IsIntegral()) {
    return nullptr;
  }
  return &child.Cast<dd::BoundColumnRefExpression>();
}

bool WholeNumbers(const dd::LogicalType& type) {
  switch (type.id()) {
    case dd::LogicalTypeId::TINYINT:
    case dd::LogicalTypeId::SMALLINT:
    case dd::LogicalTypeId::INTEGER:
    case dd::LogicalTypeId::BIGINT:
    case dd::LogicalTypeId::UTINYINT:
    case dd::LogicalTypeId::USMALLINT:
    case dd::LogicalTypeId::UINTEGER:
      return true;
    default:
      return false;
  }
}

struct KeyClasses {
  std::map<uint64_t, dd::LogicalGet*> gets;
  std::map<ColumnId, KeyId> origin;  // the scan column a binding carries
  std::map<KeyId, KeyId> parent;

  KeyId Root(const KeyId& key) {
    auto found = parent.find(key);
    if (found == parent.end()) {
      parent[key] = key;
      return key;
    }
    if (found->second == key) return key;
    const KeyId root = Root(found->second);
    parent[key] = root;
    return root;
  }

  const KeyId* Origin(const dd::Expression& expression) const {
    const auto* column = PassedOn(expression);
    if (!column) return nullptr;
    auto found = origin.find({column->Binding().table_index.index, column->Binding().column_index.GetIndex()});
    return found == origin.end() ? nullptr : &found->second;
  }

  void Walk(dd::LogicalOperator& op) {
    for (auto& child : op.children) Walk(*child);
    if (op.type == dd::LogicalOperatorType::LOGICAL_GET) {
      auto& get = op.Cast<dd::LogicalGet>();
      gets[get.table_index.index] = &get;
      const auto& ids = get.GetColumnIds();
      for (size_t i = 0; i < ids.size(); ++i) {
        if (ids[i].IsVirtualColumn() || ids[i].GetPrimaryIndex() >= get.names.size()) continue;
        const auto primary = ids[i].GetPrimaryIndex();
        if (primary >= get.returned_types.size() || !WholeNumbers(get.returned_types[primary])) continue;
        origin[{get.table_index.index, i}] = {get.table_index.index, get.names[primary].GetIdentifierName()};
      }
    } else if (op.type == dd::LogicalOperatorType::LOGICAL_PROJECTION) {
      auto& projection = op.Cast<dd::LogicalProjection>();
      for (size_t i = 0; i < projection.expressions.size(); ++i) {
        if (const auto* from = Origin(*projection.expressions[i])) origin[{projection.table_index.index, i}] = *from;
      }
    } else if (op.type == dd::LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
      // A group key passes its column on: an aggregate grouped by a scan's key, joined on the
      // key (`o.k IN (SELECT k FROM l GROUP BY k HAVING ...)`), is complete in each range.
      auto& aggregate = op.Cast<dd::LogicalAggregate>();
      for (size_t i = 0; i < aggregate.groups.size(); ++i) {
        if (const auto* from = Origin(*aggregate.groups[i])) origin[{aggregate.group_index.index, i}] = *from;
      }
    } else if (op.type == dd::LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
               op.type == dd::LogicalOperatorType::LOGICAL_DELIM_JOIN) {
      for (const auto& condition : op.Cast<dd::LogicalComparisonJoin>().conditions) {
        if (!condition.IsComparison()) continue;
        const auto type = condition.GetComparisonType();
        if (type != dd::ExpressionType::COMPARE_EQUAL && type != dd::ExpressionType::COMPARE_NOT_DISTINCT_FROM) continue;
        const auto* left = Origin(condition.GetLHS());
        const auto* right = Origin(condition.GetRHS());
        if (!left || !right || left->first == right->first) continue;
        const KeyId a = Root(*left), b = Root(*right);
        if (a != b) parent[std::max(a, b)] = std::min(a, b);
      }
    }
  }
};

}  // namespace

std::vector<std::vector<JoinKey>> JoinKeyClasses(dd::LogicalOperator& root) {
  KeyClasses classes;
  classes.Walk(root);
  std::map<KeyId, std::vector<JoinKey>> members;
  std::vector<KeyId> keys;
  for (const auto& entry : classes.parent) keys.push_back(entry.first);
  for (const auto& key : keys) members[classes.Root(key)].push_back(JoinKey{classes.gets.at(key.first), key.second});
  std::vector<std::vector<JoinKey>> out;
  for (auto& entry : members) {
    if (entry.second.size() >= 2) out.push_back(std::move(entry.second));
  }
  return out;
}

RowGroupCache& RowGroupCache::Shared() {
  static RowGroupCache cache;
  return cache;
}

std::optional<std::vector<int64_t>> RowGroupCache::Get(const std::string& identity) {
  std::lock_guard lock(mutex_);
  auto found = index_.find(identity);
  if (found == index_.end()) return std::nullopt;
  used_.splice(used_.begin(), used_, found->second);
  return found->second->groups;
}

void RowGroupCache::Put(const std::string& identity, std::vector<int64_t> groups) {
  // What an entry takes: its text twice (the list's and the index's), its counts, and the
  // nodes of both containers.
  const int64_t bytes = static_cast<int64_t>(2 * identity.size() + groups.size() * sizeof(int64_t) + 128);
  std::lock_guard lock(mutex_);
  if (auto found = index_.find(identity); found != index_.end()) {
    bytes_ -= found->second->bytes;
    used_.erase(found->second);
    index_.erase(found);
  }
  if (bytes > capacity_) return;
  used_.push_front(Entry{identity, std::move(groups), bytes});
  index_[identity] = used_.begin();
  bytes_ += bytes;
  while (bytes_ > capacity_) {
    bytes_ -= used_.back().bytes;
    index_.erase(used_.back().identity);
    used_.pop_back();
  }
}

int64_t RowGroupCache::Bytes() const {
  std::lock_guard lock(mutex_);
  return bytes_;
}

std::size_t RowGroupCache::Entries() const {
  std::lock_guard lock(mutex_);
  return used_.size();
}

void RowGroupCache::Clear() {
  std::lock_guard lock(mutex_);
  used_.clear();
  index_.clear();
  bytes_ = 0;
}

}  // namespace hardcharger::plan
