// The plan-based distributed planner, part 4: sharing a file-backed scan out over the tasks
// (design §3). By files: a share is a predicate over the scan's virtual column `filename`,
// which DuckDB evaluates per file before it opens one, so each task reads only its own
// files. By key ranges, for a source clustered on the key: a share is a range of the key,
// which the reader prunes files and row groups by, and two sources cut alike can be joined
// on the key task by task. By rows, for files too few or too uneven to share out whole: a
// share is a range of the rows' numbers in their files, which the reader prunes row groups by.
#pragma once

#include "plan/placement.hpp"

#include <cstdint>
#include <list>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace hardcharger::plan {

struct ScanFile {
  std::string path;
  int64_t bytes = 0;  // 0: not known
};

// The files `get` was bound to, as its own plan will read them (a DuckLake table's are those
// of the snapshot the caller's transaction sees). Nothing when it is not a multi-file scan
// with a `filename` column.
std::optional<std::vector<ScanFile>> BoundFiles(duckdb::LogicalGet& get);

// Whole files over `tasks`: the biggest first, each to the task with the least so far (by
// bytes when sizes are known, else by count). The first task also takes every row of a
// file that is not listed (a DuckLake's inlined rows have no data file), so no row is lost.
// A file listed more than once is one task's, with all its copies. Nothing with fewer than
// two different files. `balance`: how even the shares are (untouched when there are none).
struct FileBalance {
  double heaviest = 0;  // the heaviest task's part of everything: 1 / tasks when even
  int idle = 0;         // tasks with no file
};
std::optional<ScanSplit> FileShares(const std::vector<ScanFile>& files, int tasks, FileBalance* balance = nullptr);

// The cuts that give each task one range of row numbers, the same in every file: task 0
// the rows of each file numbered below cuts[0], task i those from cuts[i-1] up to cuts[i],
// the last the rest. `files`: each file's row groups' row counts, in the file's order. A cut
// is where the rows before it, over all the files, reach a task's share (so files of
// different lengths still give equal shares), moved to a row group's start when one is
// near (within a quarter of a share). The check, which is what makes the ranges pay: a
// task reads whole row groups, so the tasks together read at most one and a half times the
// rows, and no task much more than its share (twice; one and a half with two tasks).
// Nothing when it fails (a file of one big row group), or when there are fewer rows than tasks.
// `heaviest`: the part of all the rows the task that reads most reads (as FileBalance's).
// `touched`: how many row groups each task's range intersects, when cuts are returned.
std::optional<std::vector<int64_t>> RowCuts(const std::vector<std::vector<int64_t>>& files, int tasks,
                                            double* heaviest = nullptr, std::vector<size_t>* touched = nullptr);

// Files' row groups' row counts as their footers gave them, kept by each file's identity (the
// caller's text for it: the path with what tells a rewritten file from the one read), so that
// a source shared out by row numbers has each footer read once, not for every plan of it. A
// lake's data files never change, and there are few row groups to a file: an entry is small.
// At most `capacity` bytes are kept, the least recently used out first; an entry bigger than
// that is not kept.
class RowGroupCache {
 public:
  explicit RowGroupCache(int64_t capacity = int64_t{8} << 20) : capacity_(capacity) {}
  // The one a server's plans share. A file's identity names the file, so it serves every
  // database of the process.
  static RowGroupCache& Shared();
  std::optional<std::vector<int64_t>> Get(const std::string& identity);
  void Put(const std::string& identity, std::vector<int64_t> groups);
  int64_t Bytes() const;
  std::size_t Entries() const;
  void Clear();

 private:
  struct Entry {
    std::string identity;
    std::vector<int64_t> groups;
    int64_t bytes = 0;
  };
  const int64_t capacity_;
  mutable std::mutex mutex_;
  std::list<Entry> used_;  // front: most recent
  std::unordered_map<std::string, std::list<Entry>::iterator> index_;
  int64_t bytes_ = 0;
};

// The split of a scan by those cuts: `row_number` is the scan's name (ScanColumn) for its
// reader's file_row_number column, which no row of a file is without. The predicates are
// plain ranges, which is what the reader prunes row groups by.
ScanSplit RowShares(const std::string& row_number, const std::vector<int64_t>& cuts);

// One file's bounds of an integer key column, and what reading the file costs.
struct KeyBound {
  int64_t low = 0, high = 0;
  double weight = 0;        // bytes, or rows
  bool nulls = false;       // holds NULL keys: the first task reads it
  bool only_nulls = false;  // holds no other key
};

// The cuts that give each task one range of a key the files are clustered on: task 0 the
// keys below cuts[0] (and NULL), task i those from cuts[i-1] up to cuts[i], the last the
// rest. Without `cuts` they are chosen where the files' weight, ordered by lowest key,
// reaches each task's share; with them (another source's, for a join on the key) only the
// check runs. The check, which is what makes ranges pay: the tasks together open at most
// one and a half times the files, and no task reads much more than its share (twice; one
// and a half with two tasks, where twice is everything). Nothing when it fails.
// The bounds only choose the cuts and estimate the work: rows are placed by RangeShares'
// predicates, so files not listed, inlined rows, deletes and inexact bounds stay correct.
std::optional<std::vector<int64_t>> RangeCuts(const std::vector<KeyBound>& files, int tasks, std::vector<int64_t> cuts = {});

// The split of a scan by those cuts: `key_column` is the scan's name for the key
// (ScanColumn), `key` the table column, `family` what scans cut alike share.
ScanSplit RangeShares(const std::string& key_column, const std::string& key, const std::vector<int64_t>& cuts, int family);

// A scan's column that the plan's join conditions equate with another scan's.
struct JoinKey {
  duckdb::LogicalGet* get = nullptr;
  std::string column;
};

// The classes of scans' whole-number columns the plan's joins equate with one another
// (`a.k = b.k`, also through projections that pass the column on and casts between integer
// types), each of two scans or more, ordered by its first scan's table index and column name: the keys
// the scans of a class could be cut into the same ranges of, to be joined task by task.
std::vector<std::vector<JoinKey>> JoinKeyClasses(duckdb::LogicalOperator& root);

}  // namespace hardcharger::plan
