// The plan-based planner's row estimates from distinct counts (design §4): DuckDB estimates an
// equi-join from its sides' row counts and, where it has them, distinct counts of native tables;
// over a lake or files it has none, so a key join against an unfiltered small table is taken to
// match every probe row, and a GROUP BY's groups are a guess. Given the distinct counts of the
// scanned columns and the overlap of two join keys' value sets (sketches, cluster_ndv.hpp),
// RefineEstimates rewrites the optimizer's estimates of equi-joins and grouped aggregates, bottom
// up, and scales what sits above them; the placement's costs, its runtime-filter choice and the
// partial/final aggregate choice then follow from the new numbers.
#pragma once

#include <duckdb/planner/logical_operator.hpp>

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace duckdb {
class ClientContext;
class LogicalGet;
}

namespace hardcharger::plan {

// A scan's column, by its name in the scanned table.
struct ColumnOrigin {
  duckdb::LogicalGet* get = nullptr;
  std::string column;
  bool whole_number = false;  // an integer type: hashed as BIGINT, comparable with any other integer key
  std::string type;           // DuckDB's name of its type: other keys compare only with the same type
};

struct ColumnStats {
  double distinct = 0;    // distinct non-NULL values in the whole source (not after the plan's filters)
  double table_rows = 0;  // rows of the whole source
  double error = 0;       // two standard errors of `distinct`
  std::string method;
};

// A join side that is one table's scan under filters (a FILTER, or a scan's own pushed-down
// filters, below projections only): small ones can be read at plan time for their real row count
// and key distinct count (DuckDB guesses a filter's selectivity, and a conjunction of correlated
// filters is guessed far too high: TPC-H's Brand#23 AND MED BOX keeps 0.1% of part).
struct FilteredSide {
  duckdb::LogicalOperator* scan = nullptr;  // the FILTER or the filtered scan: its rows are the side's
  duckdb::LogicalGet* get = nullptr;
  ColumnOrigin key;
  size_t column = 0;  // the key among scan's column bindings
  // Column sets of the scan an aggregate above groups by (by name, sorted), with their places among
  // scan's column bindings: read with the side, their distinct combinations cap those groups.
  std::vector<std::vector<std::string>> group_names;
  std::vector<std::vector<size_t>> group_columns;
};

struct FilteredStats {
  double rows = 0;      // rows the filtered scan gives
  double distinct = 0;  // distinct keys among them
  std::string method;
};

struct NdvSource {
  // Nothing: not known (yet). Either may be null.
  std::function<std::optional<ColumnStats>(const ColumnOrigin&)> ndv;
  // Distinct values in both columns' whole sources; asked only for comparable columns.
  std::function<std::optional<double>(const ColumnOrigin&, const ColumnOrigin&)> overlap;
  // A filtered scan's rows and its key's distinct values, as read (FilteredSides). With `key`
  // null: its rows only.
  std::function<std::optional<FilteredStats>(const duckdb::LogicalOperator& scan, const ColumnOrigin* key)> filtered;
  // Distinct combinations of a filtered scan's columns (names sorted; FilteredSide::group_names),
  // as read with the side at plan time: what a GROUP BY on them can give at most.
  std::function<std::optional<double>(const duckdb::LogicalGet& get, const std::vector<std::string>& columns)> combined;
  // The share of `other`'s distinct values (its whole source's) that are among a filtered scan's
  // keys as read at plan time (FilteredSides): what of the other side a join with it keeps, measured
  // rather than taken to be the filter's share of its own table's keys. Nothing: not known, or
  // too uncertain to use.
  std::function<std::optional<double>(const duckdb::LogicalOperator& scan, const ColumnOrigin& key, const ColumnOrigin& other)> matched;
  // A date or timestamp column's smallest and largest value, as days since 1970-01-01, from its
  // scan's statistics (DateRange): how many values a date part of it can take (the years between).
  std::function<std::optional<std::pair<int32_t, int32_t>>(const ColumnOrigin&)> date_range;
};

// A date or timestamp column's smallest and largest value, as days since 1970-01-01, from its
// scan's statistics; nothing where the scan keeps none.
std::optional<std::pair<int32_t, int32_t>> DateRange(duckdb::ClientContext& context, const ColumnOrigin& origin);
// How many values a date part (DatePart's names) takes between two days (days since 1970-01-01),
// at most: of the part alone (month: 12 at most) or truncated to it (date_trunc: every month).
double DatePartValues(const std::string& part, bool truncated, int32_t first, int32_t last);

struct PlanEstimates {
  // Whole-source distinct counts already looked up for estimation, by output
  // binding. These are optimizer hints only, never bounds for pruning.
  std::map<std::pair<uint64_t, uint64_t>, double> distinct;
  // Per refined join: the share of each child's rows (left, right) whose key is on the other
  // side (what a runtime filter built from the other side lets through, false positives aside).
  std::map<const duckdb::LogicalOperator*, std::pair<double, double>> kept;
  // Per refined join on one key: the distinct keys among each child's rows (left, right), what a
  // runtime filter built from that side holds (a side's rows can repeat a key many times).
  std::map<const duckdb::LogicalOperator*, std::pair<double, double>> keys;
  // The aggregates whose number of groups was worked out from distinct counts of their group
  // columns: any other aggregate's is the optimizer's own guess.
  std::set<const duckdb::LogicalOperator*> counted_groups;
  // The filtered scans whose rows were counted (read at plan time): their estimate is no guess.
  std::set<const duckdb::LogicalOperator*> counted_rows;
  // Aggregates whose groups are not all counted, but at least this many (a counted column alone).
  std::map<const duckdb::LogicalOperator*, double> group_floor;
  // Aggregates whose groups are the optimizer's placeholder (half its input or more, by its own
  // estimate of the input): no information, though their input was refined since and the
  // groups were not (groups do not grow with their input).
  std::set<const duckdb::LogicalOperator*> placeholder_groups;
  // The optimizer's own estimate of each operator whose estimate was changed (or scaled by a
  // change below): what DuckDB on a node, planning the same operators again, takes them for.
  std::map<const duckdb::LogicalOperator*, double> optimizer_rows;
  std::vector<std::string> notes;  // what was changed and why, for EXPLAIN
};

// The formulas, over one key's sides: rows as the plan has them (after filters), the rows and
// distinct values of the column's whole source, and the overlap of the two sources' key sets.
struct JoinSide {
  double rows = 0;
  double table_rows = 0;  // 0: = rows
  double distinct = 0;
  double after = 0;  // distinct keys among `rows`, when counted (a filtered side read at plan time)
  // The share of the other side's whole-source keys found among this side's keys after its
  // filters, when counted (NdvSource::matched); negative: not counted.
  double matched = -1;
};
// Distinct keys of a side whose rows are a share of its source's: the expected distinct values
// among `rows` rows drawn from `table_rows` holding `distinct` values evenly (Cardenas):
// d * (1 - (1 - rows / table_rows) ^ (table_rows / d)).
double DistinctAfterFilter(const JoinSide& side);
// |R join S| on one equality: rows_R * rows_S * overlap' / (d_R' * d_S'), d' each side's distinct
// keys after its filter, overlap' the shared keys scaled by both sides' surviving shares
// (independence). With containment (overlap = min d) it is the textbook rows_R * rows_S / max(d).
// Where a side's share of the other's keys was counted (JoinSide::matched), overlap' is that share
// of the other side's keys after its own filter instead: a filter correlated with the other side's
// keys (a year of dates, inside the years a fact table's sales span) keeps far more of them than
// its share of its own table's keys says (TPC-DS: 366 of 73,049 dates, but a fifth of the sales).
double JoinRows(const JoinSide& r, const JoinSide& s, double overlap);
// The share of R's rows whose key is among S's: a semi join's selectivity, and what a runtime
// filter built from S lets through of R (false positives aside).
double MatchFraction(const JoinSide& r, const JoinSide& s, double overlap);
// Groups of a GROUP BY over `rows` rows on columns with these (whole-source) statistics: the
// product of each column's distinct values after the filter, at most `rows`.
double GroupRows(double rows, const std::vector<JoinSide>& columns);

// The equality key columns of `root`'s joins and the group columns of its aggregates that come
// straight from a scan's column (through projections and casts): what RefineEstimates asks for.
std::vector<ColumnOrigin> EstimateColumns(duckdb::LogicalOperator& root);

// The join sides of `root` that are filtered scans of one table, with the key each joins on.
std::vector<FilteredSide> FilteredSides(duckdb::LogicalOperator& root);
// SQL giving the filtered side's key, as column k, one row per row of the side (the scan read
// AT (VERSION => at_version) when given and the table names none), and a hash of each of its
// group column sets, as g0, g1, ... (FilteredSide::group_names, in order).
std::string FilteredKeySql(duckdb::ClientContext& context, const FilteredSide& side, const std::string& at_version);

// Rewrites estimated_cardinality where the source knows enough; leaves the rest as DuckDB had it
// (scaled by what changed below).
PlanEstimates RefineEstimates(duckdb::LogicalOperator& root, const NdvSource& source);

}  // namespace hardcharger::plan
