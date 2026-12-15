#include "cluster_placement.hpp"

#include "authz/enforcement.hpp"
#include "cluster_ndv.hpp"
#include "cluster_runtime_filter.hpp"
#include "exchange_operators.hpp"
#include "exchange_stage.hpp"
#include "plan/estimates.hpp"
#include "plan/export.hpp"
#include "plan/extract.hpp"
#include "plan/placement.hpp"
#include "plan/shares.hpp"

#include <arrow/c/bridge.h>
#include <boost/json.hpp>
#include <duckdb/catalog/catalog.hpp>
#include <duckdb/catalog/catalog_entry/table_catalog_entry.hpp>
#include <duckdb/common/arrow/arrow_converter.hpp>
#include <duckdb/common/error_data.hpp>
#include <duckdb/common/string_util.hpp>
#include <duckdb/function/scalar/generic_common.hpp>
#include <duckdb/main/capi_v2/capi_v2_internal.hpp>
#include <duckdb/main/connection.hpp>
#include <duckdb/optimizer/optimizer.hpp>
#include <duckdb/parser/expression/cast_expression.hpp>
#include <duckdb/parser/expression/columnref_expression.hpp>
#include <duckdb/parser/parser.hpp>
#include <duckdb/planner/planner.hpp>
#include <duckdb/transaction/meta_transaction.hpp>
#include <duckdb_sql.hpp>

#include "chargewire/errors.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <set>
#include <thread>
#include <tuple>
#include <vector>

namespace hardcharger {

namespace dd = duckdb;

namespace {

// Seconds a byte of a write's rows (as the placement counts a row's bytes) takes to be encoded
// into a Parquet file and stored, per thread (plan::PlacementOptions::written_byte_seconds).
// Measured 2026-12-08 on an Apple M-series laptop, DuckDB 2.0.1: 60M rows of six lineitem
// columns (56 bytes a row as counted) copied from memory into one Parquet file, best of three:
// 9.7 s on one thread (2.7 ns a byte), 3.1 s on four (3.4 ns a byte and thread).
constexpr double kWrittenByteSeconds = 3e-9;

std::string Literal(const std::string& text) { return "'" + dd::StringUtil::Replace(text, "'", "''") + "'"; }

// The lake catalog a scan reads, when it reads a table of one: every node attaches a lake
// under the same name, so its tables are on every node.
std::string LakeOf(dd::LogicalGet& get, std::string* kind = nullptr) {
  auto table = get.GetTable();
  if (!table) return "";
  auto& catalog = table->ParentCatalog();
  const std::string type = dd::StringUtil::Lower(catalog.GetCatalogType());
  if (kind) *kind = type;
  return type == "ducklake" || type == "iceberg" ? catalog.GetName().GetIdentifierName() : std::string();
}

// The rows a plan's scans read by the optimizer's estimates; nullopt when a scan has none.
std::optional<double> ScanRows(dd::LogicalOperator& op) {
  double rows = 0;
  if (op.type == dd::LogicalOperatorType::LOGICAL_GET) {
    if (!op.has_estimated_cardinality) return std::nullopt;
    rows += static_cast<double>(op.estimated_cardinality);
  }
  for (auto& child : op.children) {
    auto below = ScanRows(*child);
    if (!below) return std::nullopt;
    rows += *below;
  }
  return rows;
}

// The rows the plan's scans read before their filters: each table's own row count where its
// reader gives one (a filtered scan's estimate counts only the rows it keeps).
double ReadRows(dd::ClientContext& client, dd::LogicalOperator& op) {
  double rows = 0;
  if (op.type == dd::LogicalOperatorType::LOGICAL_GET) {
    auto& get = op.Cast<dd::LogicalGet>();
    if (op.has_estimated_cardinality) rows = static_cast<double>(op.estimated_cardinality);
    if (get.function.cardinality) {
      if (auto stats = get.function.cardinality(client, get.bind_data.get()); stats && stats->has_estimated_cardinality) {
        rows = std::max(rows, static_cast<double>(stats->estimated_cardinality));
      }
    }
  }
  for (auto& child : op.children) rows += ReadRows(client, *child);
  return rows;
}

bool ReadsFiles(dd::LogicalGet& get) {
  static const std::set<std::string> kReaders = {"read_parquet", "parquet_scan", "read_csv", "read_csv_auto", "read_json", "read_json_auto"};
  return !get.GetTable() && kReaders.count(dd::StringUtil::Lower(get.function.GetName().GetIdentifierName())) > 0;
}

thread_local bool planning_for_the_nodes = false;
// While the planner binds SQL of its own for a stage's columns: the gathered stages' declared columns.
thread_local const std::map<std::string, std::shared_ptr<arrow::Schema>>* planned_shapes = nullptr;
thread_local int planning_binds = 0;
thread_local std::string planning_bind_refused;
bool ReadsParquet(dd::LogicalGet& get) {
  if (get.GetTable()) return false;
  const std::string name = dd::StringUtil::Lower(get.function.GetName().GetIdentifierName());
  return name == "read_parquet" || name == "parquet_scan";
}

// The scan's name for its reader's numbering of each file's rows: the reader's virtual column,
// or the column the statement asked the reader for (file_row_number = true; the reader refuses
// that option for files with a column of the name). Nothing when the files have a column of
// that name themselves, which could hold anything, and NULLs: those are shared out whole.
std::optional<std::string> RowNumbers(dd::LogicalGet& get) {
  const std::string column = "file_row_number";
  bool asked = false;
  for (const auto& entry : get.named_parameters) {
    if (!dd::StringUtil::CIEquals(entry.first.GetIdentifierName(), column)) continue;
    asked = !entry.second.IsNull() && entry.second.type().id() == dd::LogicalTypeId::BOOLEAN && dd::BooleanValue::Get(entry.second);
  }
  size_t named = 0;
  for (const auto& name : get.names) named += dd::StringUtil::CIEquals(name.GetIdentifierName(), column) ? 1 : 0;
  if (named > 0) {
    if (!asked || named != 1) return std::nullopt;
    for (const auto& name : get.names) {
      if (dd::StringUtil::CIEquals(name.GetIdentifierName(), column)) return plan::ScanColumn(get, name.GetIdentifierName());
    }
  }
  for (const auto& entry : get.virtual_columns) {
    if (entry.second.name.GetIdentifierName() == column) return plan::ScanColumn(get, column);
  }
  return std::nullopt;
}

// What to ask for the bounds of a key in a scan's files. `id` names the question, so one
// answer serves every planning pass of the statement.
struct BoundsRequest {
  std::string id;
  std::string lake, schema, table;  // a DuckLake table; else Parquet files
  std::string key;
  std::vector<plan::ScanFile> files;  // all of a lake table's; a sample of a reader's
};

std::optional<BoundsRequest> BoundsOf(dd::LogicalGet& get, const std::string& key, int tasks) {
  auto listed = plan::BoundFiles(get);
  if (!listed || listed->size() < static_cast<size_t>(tasks)) return std::nullopt;
  BoundsRequest request;
  request.key = key;
  std::string kind;
  const std::string lake = LakeOf(get, &kind);
  if (kind == "ducklake") {
    request.lake = lake;
    request.schema = get.GetTable()->ParentSchema().name.GetIdentifierName();
    request.table = get.GetTable()->name.GetIdentifierName();
    // The listing's entry for the table's inlined rows is no file: they are few, they have
    // no bounds, and like every row they go to the node whose range holds their key.
    for (auto& file : *listed) {
      if (file.path.rfind("ducklake_inlined_data_", 0) != 0) request.files.push_back(std::move(file));
    }
    if (request.files.size() < static_cast<size_t>(tasks)) return std::nullopt;
    request.id = "lake\n" + lake + "\n" + request.schema + "\n" + request.table;
  } else if (ReadsParquet(get)) {
    // A sample of at most 32 footers, spread over the listing.
    const size_t sample = std::min<size_t>(32, listed->size());
    if (sample < 2 * static_cast<size_t>(tasks)) return std::nullopt;
    for (size_t i = 0; i < sample; ++i) request.files.push_back((*listed)[i * (listed->size() - 1) / (sample - 1)]);
    request.id = "files";
  } else {
    return std::nullopt;
  }
  request.id += "\n" + key;
  for (const auto& file : request.files) request.id += "\n" + file.path;
  return request;
}

// Files' row groups' row counts, each file's in its order (the files in any order), and how many
// of the files' footers were read for them now; the others were kept from earlier plans.
struct RowGroupsRead {
  std::vector<std::vector<int64_t>> groups;
  size_t read = 0;
  size_t kept = 0;
};

// The fields of `text` between `separator`s.
std::vector<std::string> Fields(const std::string& text, char separator) {
  std::vector<std::string> fields;
  size_t from = 0;
  while (true) {
    const size_t next = text.find(separator, from);
    fields.push_back(text.substr(from, next == std::string::npos ? next : next - from));
    if (next == std::string::npos) return fields;
    from = next + 1;
  }
}

// What a kept footer is kept under, for each of `files` ("" where there is nothing to tell the
// file by, and its footer is read every time). A lake's data file is written once and never
// changed: its path and size. A file the statement names can be rewritten in place: its path,
// size and modification time, listed as the caller (read_blob, without the content), under the
// caller's own file access.
std::vector<std::string> FooterIdentities(const PlannerContext& context, const std::vector<plan::ScanFile>& files, bool lake) {
  std::vector<std::string> identities(files.size());
  if (lake) {
    for (size_t i = 0; i < files.size(); ++i) {
      if (files[i].bytes > 0) identities[i] = "lake\n" + files[i].path + "\n" + std::to_string(files[i].bytes);
    }
    return identities;
  }
  try {
    std::string paths;
    for (const auto& file : files) paths += (paths.empty() ? "" : ", ") + Literal(file.path);
    const std::string listing = chargewire_duckdb::QueryText(
        context.connection,
        "SELECT coalesce(string_agg(concat_ws(chr(1), filename, size::VARCHAR, epoch_us(last_modified)::VARCHAR), chr(2)), '') "
        "FROM read_blob([" + paths + "])");
    std::map<std::string, std::string> listed;
    for (const auto& entry : Fields(listing, '\2')) {
      const auto fields = Fields(entry, '\1');
      // A file listed twice, or without its size and time, is told from nothing.
      if (fields.size() != 3 || fields[1].empty() || fields[2].empty()) continue;
      listed[fields[0]] = listed.count(fields[0]) ? "" : "file\n" + fields[0] + "\n" + fields[1] + "\n" + fields[2];
    }
    for (size_t i = 0; i < files.size(); ++i) {
      if (auto found = listed.find(files[i].path); found != listed.end()) identities[i] = found->second;
    }
  } catch (const std::exception&) {
    // Not listed: every footer is read.
  }
  return identities;
}

// Each file's row groups' row counts, in the file's order, from the Parquet footers: read as
// the caller, who reads those files anyway (a lake's files are the server's to read: see where
// this is called). They only choose where a scan's rows are cut
// (plan::RowCuts); rows are placed by the cuts' predicates. A file the footers give no row group
// of has no rows. Nothing when the footers cannot be read.
// A footer read is kept (plan::RowGroupCache) under its file's identity, and one kept is not
// read again. A caller is given a kept one only for a file of a scan its own checked statement
// reads, told by an identity it listed itself or its lake's catalog gave: the same files whose
// footers would be read for it now.
std::optional<RowGroupsRead> FetchRowGroups(const PlannerContext& context, const std::vector<plan::ScanFile>& files, bool lake) {
  try {
    RowGroupsRead out;
    auto& cache = plan::RowGroupCache::Shared();
    const auto identities = FooterIdentities(context, files, lake);
    std::string paths;
    std::map<std::string, std::string> wanted;  // path -> identity
    for (size_t i = 0; i < files.size(); ++i) {
      if (auto kept = identities[i].empty() ? std::nullopt : cache.Get(identities[i])) {
        out.groups.push_back(std::move(*kept));
        ++out.kept;
        continue;
      }
      if (wanted.count(files[i].path)) continue;
      wanted[files[i].path] = identities[i];
      paths += (paths.empty() ? "" : ", ") + Literal(files[i].path);
    }
    if (wanted.empty()) return out;
    out.read = wanted.size();
    const std::string text = chargewire_duckdb::QueryText(context.connection,
        "SELECT coalesce(string_agg(file_name || chr(1) || groups, chr(2)), '') || chr(3) || count(*) FROM ("
        "SELECT file_name, string_agg(row_group_num_rows::VARCHAR, ',' ORDER BY row_group_id) AS groups "
        "FROM parquet_metadata([" + paths + "]) WHERE column_id = 0 GROUP BY file_name)");
    const auto end = text.rfind('\3');
    if (end == std::string::npos) return std::nullopt;
    size_t found = 0;
    if (end > 0) {
      for (const auto& entry : Fields(text.substr(0, end), '\2')) {
        const auto fields = Fields(entry, '\1');
        if (fields.size() != 2) return std::nullopt;
        std::vector<int64_t> groups;
        for (const auto& digits : Fields(fields[1], ',')) {
          if (digits.empty() || digits.size() > 18 || digits.find_first_not_of("0123456789") != std::string::npos) return std::nullopt;
          groups.push_back(std::stoll(digits));
        }
        ++found;
        // Kept under the identity of the file the footer was asked of, when it answers by that
        // name (a file asked for by a file: URL answers by its path).
        auto asked = wanted.find(fields[0]);
        for (const char* scheme : {"file://", "file:"}) {
          if (asked == wanted.end()) asked = wanted.find(scheme + fields[0]);
        }
        if (asked != wanted.end() && !asked->second.empty()) cache.Put(asked->second, groups);
        out.groups.push_back(std::move(groups));
      }
    }
    if (found > wanted.size() || text.substr(end + 1) != std::to_string(found)) return std::nullopt;
    return out;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

// "low,high,weight,nulls,only_nulls;..." as the two queries below give it; `x` for a file
// whose bounds cannot be used, which refuses the whole source.
std::optional<std::vector<plan::KeyBound>> ParseBounds(const std::string& text) {
  std::vector<plan::KeyBound> bounds;
  size_t at = 0;
  while (at < text.size()) {
    size_t end = text.find(';', at);
    if (end == std::string::npos) end = text.size();
    const std::string entry = text.substr(at, end - at);
    at = end + 1;
    if (entry.empty()) continue;
    std::vector<std::string> fields;
    size_t from = 0;
    while (true) {
      const size_t comma = entry.find(',', from);
      fields.push_back(entry.substr(from, comma == std::string::npos ? std::string::npos : comma - from));
      if (comma == std::string::npos) break;
      from = comma + 1;
    }
    if (fields.size() != 5) return std::nullopt;
    for (const auto& field : fields) {
      if (field.empty() || field.size() > 20 || field.find_first_not_of("0123456789", field[0] == '-' ? 1 : 0) != std::string::npos || field == "-") {
        return std::nullopt;
      }
    }
    try {
      plan::KeyBound bound;
      bound.low = std::stoll(fields[0]);
      bound.high = std::stoll(fields[1]);
      bound.weight = static_cast<double>(std::stoll(fields[2]));
      bound.nulls = fields[3] != "0";
      bound.only_nulls = fields[4] != "0";
      bounds.push_back(bound);
    } catch (const std::exception&) {
      return std::nullopt;
    }
  }
  return bounds;
}

// Each file's lowest and highest key. The bounds only choose where the ranges are cut and
// estimate what each node would open; rows are placed by the ranges' predicates, so a file
// that is not listed, inlined rows, deletes and inexact bounds stay correct. Nothing when
// any file's bounds are missing, ambiguous or not whole numbers.
using BoundsAnswers = std::map<std::string, std::optional<std::vector<plan::KeyBound>>>;

// A scan may join on several columns. Open its sampled footers once, as the caller,
// keeping a separate answer for each column. Only numbers and delimiters are returned.
// A file of NULLs has no bounds. Missing statistics refuse just the affected column.
void FetchParquetBounds(const PlannerContext& context, const std::vector<std::string>& paths,
                        const std::vector<const BoundsRequest*>& requests, BoundsAnswers& answers) {
  try {
    std::string files, columns, aggregates;
    for (const auto& path : paths) files += (files.empty() ? "" : ", ") + Literal(path);
    for (const auto* request : requests) {
      const std::string name = Literal(request->key);
      columns += (columns.empty() ? "" : ", ") + name;
      if (!aggregates.empty()) aggregates += ", ";
      aggregates += "coalesce(string_agg(packed_bounds, ';')";
      if (requests.size() > 1) aggregates += " FILTER (WHERE path_in_schema = " + name + ")";
      aggregates += ", '')";
    }
    const std::string by_column = requests.size() > 1 ? ", path_in_schema" : "";
    const auto text = chargewire_duckdb::QueryText(
        context.connection, "SELECT concat_ws('#', " + aggregates +
                                ") FROM (SELECT CASE WHEN n = nlo AND n = nhi AND n = nnull THEN concat_ws(',', lo, "
                                "hi, greatest(rows, 1), (nulls > 0)::INTEGER, 0) "
                                "WHEN nlo = 0 AND nhi = 0 AND n = nnull AND nulls = rows AND rows > 0 THEN "
                                "concat_ws(',', 0, 0, rows, 1, 1) ELSE 'x' END AS packed_bounds" +
                                by_column +
                                " FROM (SELECT min(lo) AS lo, max(hi) AS hi, sum(row_group_num_rows)::BIGINT AS rows, "
                                "coalesce(sum(stats_null_count), 0)::BIGINT AS nulls, "
                                "count(*) AS n, count(lo) AS nlo, count(hi) AS nhi, count(stats_null_count) AS nnull" +
                                by_column +
                                " FROM ("
                                "SELECT try_cast(stats_min_value AS BIGINT) AS lo, try_cast(stats_max_value AS BIGINT) "
                                "AS hi, file_name, row_group_num_rows, stats_null_count" +
                                by_column + " FROM parquet_metadata([" + files + "]) WHERE path_in_schema IN (" +
                                columns + ")) GROUP BY file_name" + by_column + "))");
    const auto packed = Fields(text, '#');
    if (packed.size() != requests.size()) return;
    for (size_t i = 0; i < requests.size(); ++i) {
      auto parsed = ParseBounds(packed[i]);
      if (parsed && parsed->size() == paths.size()) answers[requests[i]->id] = std::move(parsed);
    }
  } catch (const std::exception&) {
    // Optional placement hints. Read failures leave these columns unranged.
  }
}

std::optional<std::vector<plan::KeyBound>> FetchLakeBounds(const PlannerContext& context,
                                                           const BoundsRequest& request) {
  try {
    // A DuckLake's catalog holds every data file's bounds: no file is opened. The table's
    // and the column's ids first: literal ids let the catalog database filter its own tables.
    const std::string metadata = "\"" + dd::StringUtil::Replace("__ducklake_metadata_" + request.lake, "\"", "\"\"") + "\"";
    const std::string ids = chargewire_duckdb::QueryText(context.connection,
        "SELECT coalesce(string_agg(DISTINCT t.table_id::VARCHAR, ','), '') || '|' || coalesce(string_agg(DISTINCT c.column_id::VARCHAR, ','), '') "
        "FROM " + metadata + ".ducklake_table t JOIN " + metadata + ".ducklake_schema s ON s.schema_id = t.schema_id JOIN " +
        metadata + ".ducklake_column c ON c.table_id = t.table_id WHERE lower(t.table_name) = lower(" + Literal(request.table) +
        ") AND lower(s.schema_name) = lower(" + Literal(request.schema) + ") AND lower(c.column_name) = lower(" + Literal(request.key) +
        ") AND c.parent_column IS NULL AND t.end_snapshot IS NULL AND c.end_snapshot IS NULL");
    const auto bar = ids.find('|');
    if (bar == std::string::npos || bar == 0 || bar + 1 >= ids.size()) return std::nullopt;
    const std::string tables = ids.substr(0, bar), columns = ids.substr(bar + 1);
    if (tables.find_first_not_of("0123456789,") != std::string::npos || columns.find_first_not_of("0123456789,") != std::string::npos) return std::nullopt;
    std::string paths, sizes;
    for (const auto& file : request.files) {
      paths += (paths.empty() ? "" : ", ") + Literal(file.path);
      sizes += (sizes.empty() ? "" : ", ") + std::to_string(std::max<int64_t>(file.bytes, 1));
    }
    const std::string text = chargewire_duckdb::QueryText(context.connection,
        "SELECT coalesce(string_agg(CASE WHEN matches <> 1 THEN 'x' WHEN records = 0 THEN '' "
        "WHEN lo IS NOT NULL AND hi IS NOT NULL THEN concat_ws(',', lo, hi, weight, (nulls > 0)::INTEGER, 0) "
        "WHEN unbounded AND nulls > 0 THEN concat_ws(',', 0, 0, weight, 1, 1) ELSE 'x' END, ';'), '') || '|' || count(*) FROM ("
        "SELECT try_cast(s.min_value AS BIGINT) AS lo, try_cast(s.max_value AS BIGINT) AS hi, l.bytes AS weight, "
        "coalesce(s.null_count, 0) AS nulls, coalesce(f.record_count, -1) AS records, "
        "(s.data_file_id IS NOT NULL AND s.min_value IS NULL AND s.max_value IS NULL) AS unbounded, "
        "count(*) OVER (PARTITION BY l.file) AS matches "
        "FROM (SELECT unnest([" + paths + "]) AS file, unnest([" + sizes + "]) AS bytes) l LEFT JOIN " + metadata +
        ".ducklake_data_file f ON f.table_id IN (" + tables + ") AND parse_filename(f.path) = parse_filename(l.file) AND ends_with(l.file, f.path) "
        "LEFT JOIN " + metadata + ".ducklake_file_column_stats s ON s.table_id IN (" + tables + ") AND s.column_id IN (" + columns +
        ") AND s.data_file_id = f.data_file_id)");
    const auto count = text.rfind('|');
    if (count == std::string::npos || text.substr(count + 1) != std::to_string(request.files.size())) return std::nullopt;
    return ParseBounds(text.substr(0, count));
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

// Distinct-count sketches (cluster_ndv.hpp) of the lake columns a plan joins or groups on, for
// the placement's estimates (PlacementOptions::ndv; hardcharger.ndv_estimates).
//
// Access control: asked only for a statement that passed the planner's access boundary (no row
// or masking policy, no owner-rights view: planning stops before this otherwise), only for
// columns the checked statement itself reads from that scan (a join or group key: SELECT on it
// was required), and computed AS THE CALLER through hardcharger_cluster_fragments (every node
// checks the caller's grants again). A sketch only says how many distinct values a column the
// caller may read has, which they could count themselves; cached sketches are shared only
// between callers who pass the same checks. The lake catalog's own tables (file identities,
// row counts) are read as the server, like the key bounds above.
constexpr std::size_t kNdvMaxFiles = 64;     // files sketched per column; more: an even sample of them
constexpr int64_t kNdvCacheBytes = 64ll << 20;  // the store's capacity (bytes reserved in the buffer pool)

std::string Ident(const std::string& name) { return "\"" + dd::StringUtil::Replace(name, "\"", "\"\"") + "\""; }

// What a statement's pinned snapshots are kept under. A DuckLake has one snapshot for all its
// tables: by the lake. An Iceberg table has its own: by the table.
std::string LakeKey(const std::string& lake) { return "ducklake\n" + lake; }
std::string IcebergName(dd::LogicalGet& get) {
  auto table = get.GetTable();
  return Ident(table->ParentCatalog().GetName().GetIdentifierName()) + "." +
         Ident(table->ParentSchema().name.GetIdentifierName()) + "." + Ident(table->name.GetIdentifierName());
}
std::string IcebergKey(const std::string& name) { return "iceberg\n" + name; }
// Beside a pinned Iceberg snapshot: the columns a read at it gives (IcebergColumns).
std::string IcebergColumnsKey(const std::string& name) { return "iceberg columns\n" + name; }

// The columns of the table `get` reads as its plan has them, in their order, written as the
// type of a row of them: what typeof() says of a row of the table.
std::string IcebergColumns(dd::LogicalGet& get) {
  dd::child_list_t<dd::LogicalType> columns;
  for (size_t i = 0; i < get.names.size() && i < get.returned_types.size(); ++i) {
    columns.emplace_back(get.names[i].GetIdentifierName(), get.returned_types[i]);
  }
  return dd::LogicalType::STRUCT(std::move(columns)).ToString();
}

struct NdvRequest {
  std::string id;
  std::string lake, schema, table, column;
  bool whole = false;
  std::vector<plan::ScanFile> files;  // data files of the bound plan (no inlined rows)
};

struct NdvAnswer {
  std::vector<std::shared_ptr<const ColumnSketch>> sketches;
  std::size_t total_files = 0;
  double total_rows = 0;
  SketchSet Set() const {
    SketchSet set;
    for (const auto& sketch : sketches) set.files.push_back(sketch.get());
    set.total_files = total_files;
    set.total_rows = total_rows;
    return set;
  }
};

std::optional<NdvRequest> NdvRequestOf(const plan::ColumnOrigin& origin) {
  std::string kind;
  const std::string lake = LakeOf(*origin.get, &kind);
  if (kind != "ducklake") {
    // Parquet files (read_parquet, a glob or a list): each file by its path, size and
    // modification time, as the caller sees them.
    if (!ReadsParquet(*origin.get)) return std::nullopt;
    auto listed = plan::BoundFiles(*origin.get);
    if (!listed || listed->empty()) return std::nullopt;
    NdvRequest request;
    request.table = origin.get->function.GetName().GetIdentifierName() + "()";
    request.column = origin.column;
    request.whole = origin.whole_number;
    request.files = std::move(*listed);
    request.id = "ndv-files\n" + request.column + "\n" + (request.whole ? "1" : "0");
    for (const auto& file : request.files) request.id += "\n" + file.path;
    return request;
  }
  auto listed = plan::BoundFiles(*origin.get);
  if (!listed) return std::nullopt;
  NdvRequest request;
  request.lake = lake;
  request.schema = origin.get->GetTable()->ParentSchema().name.GetIdentifierName();
  request.table = origin.get->GetTable()->name.GetIdentifierName();
  request.column = origin.column;
  request.whole = origin.whole_number;
  for (auto& file : *listed) {
    if (file.path.rfind("ducklake_inlined_data_", 0) != 0) request.files.push_back(std::move(file));
  }
  if (request.files.empty()) return std::nullopt;
  request.id = "ndv\n" + lake + "\n" + request.schema + "\n" + request.table + "\n" + request.column + "\n" + (request.whole ? "1" : "0");
  for (const auto& file : request.files) request.id += "\n" + file.path;
  return request;
}

// The sketches of the request's files (a sample of 64 when there are more) from the store, the
// missing ones computed on the nodes where the files are shared out, as the caller. Nothing (and
// `why`) when the lake's catalog does not describe every file.
struct Identity {
  std::string key;
  double rows = 0;
};

struct LakeColumn {
  std::string table_id, column_id;
};

struct FileListings {
  std::map<std::string, std::string> parquet;
  std::string sketch_notes;  // shared synchronous reads for EXPLAIN
  // Table names and column ids can change across snapshots. A single table
  // can also have multiple scans with different sets of files.
  using LakeTable = std::tuple<std::string, std::string, std::string, std::string>;  // lake, snapshot, schema, table
  std::map<LakeTable, std::map<std::string, LakeColumn>> columns;
  std::map<std::string, std::string> lake_files;  // exact listing SQL, including snapshot, table id and file paths
};

// A Parquet source's files as the caller sees them (read_blob and parquet_file_metadata, under
// the caller's own file access: READ FILESYSTEM or their file grants): each file's identity is
// its path, size and modification time, so a rewritten file is a new one.
std::optional<std::map<std::string, Identity>> FileIdentities(const PlannerContext& context, const NdvRequest& request,
                                                              FileListings& listings, double* total_rows,
                                                              std::string* why) {
  std::string paths;
  for (const auto& file : request.files) paths += (paths.empty() ? "" : ", ") + Literal(file.path);
  // All columns of the same file list need the same metadata. Keep the column
  // and hashing mode in each sketch's own identity below.
  auto found = listings.parquet.find(paths);
  if (found == listings.parquet.end()) {
    auto result = chargewire_duckdb::QueryText(
        context.connection,
        "SELECT coalesce(string_agg(concat_ws(chr(1), b.filename, b.size::VARCHAR, epoch_us(b.last_modified)::VARCHAR, "
        "m.num_rows::VARCHAR), chr(2)), '') "
        "|| chr(3) || count(*) FROM read_blob([" +
            paths + "]) b JOIN parquet_file_metadata([" + paths + "]) m ON m.file_name = b.filename");
    found = listings.parquet.emplace(std::move(paths), std::move(result)).first;
  }
  const auto& listing = found->second;
  const auto end = listing.rfind('\3');
  if (end == std::string::npos || listing.substr(end + 1) != std::to_string(request.files.size())) {
    *why = "its files could not be listed with their sizes and times";
    return std::nullopt;
  }
  std::map<std::string, Identity> identity;
  *total_rows = 0;
  const std::string body = listing.substr(0, end);
  size_t from = 0;
  while (from < body.size()) {
    size_t next = body.find('\2', from);
    if (next == std::string::npos) next = body.size();
    std::vector<std::string> fields;
    size_t f = from;
    while (true) {
      const size_t sep = body.find('\1', f);
      if (sep == std::string::npos || sep > next) {
        fields.push_back(body.substr(f, next - f));
        break;
      }
      fields.push_back(body.substr(f, sep - f));
      f = sep + 1;
    }
    from = next + 1;
    if (fields.size() != 4 || fields[3].empty() || fields[3].find_first_not_of("0123456789") != std::string::npos || identity.count(fields[0])) {
      *why = "a file of it is not listed once with its size and time";
      return std::nullopt;
    }
    const double rows = std::stod(fields[3]);
    *total_rows += rows;
    identity[fields[0]] = Identity{"ndv-file\n" + fields[0] + "\n" + fields[1] + "\n" + fields[2], rows};
  }
  for (const auto& file : request.files) {
    if (!identity.count(file.path)) {
      *why = "a file of it is not listed under its own path";
      return std::nullopt;
    }
  }
  return identity;
}

// Resolve just the columns this plan asked for. Send the catalog one join
// per table and pass, even if many columns need sketches. Use ordinals on
// the way back so no column name has to survive a delimiter encoding.
void ReadLakeColumns(const PlannerContext& context, const std::string& metadata, const NdvRequest& request,
                     const std::vector<NdvRequest>& wanted, const std::string& visible,
                     std::map<std::string, LakeColumn>& columns) {
  std::vector<std::string> names;
  std::string values;
  for (const auto& other : wanted) {
    if (other.lake != request.lake || other.schema != request.schema || other.table != request.table ||
        !columns.try_emplace(other.column).second)
      continue;
    values += (values.empty() ? "(" : ", (") + std::to_string(names.size()) + ", " + Literal(other.column) + ")";
    names.push_back(other.column);
  }
  // Keep a single column a simple predicate on the catalog scan.
  const std::string ordinal = names.size() == 1 ? "'0'" : "x.i::VARCHAR";
  const std::string match = names.size() == 1
                                ? " AND lower(c.column_name) = lower(" + Literal(names.front()) + ")"
                                : " JOIN (VALUES " + values + ") x(i, col) ON lower(c.column_name) = lower(x.col)";
  const auto rows = chargewire_duckdb::QueryText(
      context.connection,
      "SELECT coalesce(string_agg(DISTINCT " + ordinal +
          " || '|' || t.table_id::VARCHAR || '|' || c.column_id::VARCHAR, ','), '') FROM " + metadata +
          ".ducklake_table t JOIN " + metadata + ".ducklake_schema s ON s.schema_id = t.schema_id JOIN " + metadata +
          ".ducklake_column c ON c.table_id = t.table_id" + match + " WHERE lower(t.table_name) = lower(" +
          Literal(request.table) + ") AND lower(s.schema_name) = lower(" + Literal(request.schema) +
          ") AND c.parent_column IS NULL AND " + visible);
  if (rows.empty() || rows.find_first_not_of("0123456789|,") != std::string::npos) return;
  std::set<size_t> seen;
  for (const auto& row : Fields(rows, ',')) {
    const auto fields = Fields(row, '|');
    if (fields.size() != 3 || fields[0].empty()) continue;
    const auto index = std::stoull(fields[0]);
    if (index >= names.size()) continue;
    // As before, an absent or ambiguous id means no estimate for that column.
    columns.at(names[index]) = seen.insert(index).second ? LakeColumn{fields[1], fields[2]} : LakeColumn{};
  }
}

std::optional<std::map<std::string, Identity>> LakeIdentities(const PlannerContext& context, const NdvRequest& request,
                                                              const std::vector<NdvRequest>& wanted,
                                                              const std::string& snapshot, FileListings& listings,
                                                              double* total_rows, std::string* why) {
  const std::string metadata = Ident("__ducklake_metadata_" + request.lake);
  auto at = [&snapshot](const std::string& alias) {
    return alias + ".begin_snapshot <= " + snapshot + " AND (" + alias + ".end_snapshot IS NULL OR " + alias + ".end_snapshot > " + snapshot + ")";
  };
  std::string paths;
  for (const auto& file : request.files) paths += (paths.empty() ? "" : ", ") + Literal(file.path);
  auto& columns = listings.columns[{request.lake, snapshot, request.schema, request.table}];
  if (!columns.contains(request.column))
    ReadLakeColumns(context, metadata, request, wanted, at("t") + " AND " + at("c"), columns);
  const auto& column = columns.at(request.column);
  if (column.table_id.empty() || column.column_id.empty()) {
    *why = "the lake's catalog has no single column for it";
    return std::nullopt;
  }
  // Per listed file: the delete file it is read with at the snapshot (part of its identity),
  // and its rows less the deleted ones. One catalog row per file, or nothing.
  std::string sql =
      "SELECT coalesce(string_agg(concat_ws(chr(1), file, del, n::VARCHAR, matches::VARCHAR), chr(2)), '') || chr(3) "
      "|| count(*) FROM ("
      "SELECT l.file, coalesce(d.path, '-') AS del, coalesce(f.record_count, -1) - coalesce(d.delete_count, 0) AS n, "
      "count(*) OVER (PARTITION BY l.file) AS matches FROM (SELECT unnest([" +
      paths + "]) AS file) l LEFT JOIN " + metadata + ".ducklake_data_file f ON f.table_id IN (" + column.table_id +
      ") AND parse_filename(f.path) = parse_filename(l.file) AND ends_with(l.file, f.path) LEFT JOIN " + metadata +
      ".ducklake_delete_file d ON d.data_file_id = f.data_file_id AND " + at("d") + ")";
  auto found = listings.lake_files.find(sql);
  if (found == listings.lake_files.end()) {
    auto result = chargewire_duckdb::QueryText(context.connection, sql);
    found = listings.lake_files.emplace(std::move(sql), std::move(result)).first;
  }
  const auto& listing = found->second;
  std::map<std::string, Identity> identity;
  *total_rows = 0;
  const auto end = listing.rfind('\3');
  if (end == std::string::npos || listing.substr(end + 1) != std::to_string(request.files.size())) {
    *why = "the lake's catalog does not list its files";
    return std::nullopt;
  }
  for (const auto& entry : Fields(listing.substr(0, end), '\2')) {
    const auto fields = Fields(entry, '\1');
    if (fields.size() != 4 || fields[3] != "1" || fields[2].empty() || fields[2][0] == '-' ||
        identity.count(fields[0])) {
      *why = "a file of it is not in the lake's catalog once";
      return std::nullopt;
    }
    const double rows = std::stod(fields[2]);
    *total_rows += rows;
    identity[fields[0]] = Identity{"ndv\n" + request.lake + "\n" + fields[0] + "\n" + fields[1] + "\n" +
                                       column.column_id + "\n" + (request.whole ? "1" : "0"),
                                   rows};
  }
  return identity;
}

std::optional<NdvAnswer> FetchNdv(const PlannerContext& context, dd::ClientContext& client, const NdvRequest& request,
                                  const std::vector<NdvRequest>& wanted, const std::string& snapshot,
                                  const std::string& tag_suffix, FileListings& listings, std::string* why) {
  std::map<std::string, Identity> identity;
  double total_rows = 0;
  if (request.lake.empty()) {
    auto listed = FileIdentities(context, request, listings, &total_rows, why);
    if (!listed) return std::nullopt;
    identity = std::move(*listed);
  } else {
    authz::RbacSessionState::BypassScope own(client);
    auto listed = LakeIdentities(context, request, wanted, snapshot, listings, &total_rows, why);
    if (!listed) return std::nullopt;
    identity = std::move(*listed);
  }
  // A lake identity already includes the catalog column id and hashing mode.
  // Several Parquet columns may share a read but never a sketch.
  auto sketch_id = [&](const plan::ScanFile* file, const NdvRequest& column) {
    const auto& prefix = identity.at(file->path).key;
    return column.lake.empty() ? prefix + "\n" + column.column + "\n" + (column.whole ? "1" : "0") : prefix;
  };
  // The files sketched: all, or an even sample.
  std::vector<const plan::ScanFile*> chosen;
  const std::size_t n = request.files.size();
  if (n <= kNdvMaxFiles) {
    for (const auto& file : request.files) chosen.push_back(&file);
  } else {
    for (std::size_t i = 0; i < kNdvMaxFiles; ++i) chosen.push_back(&request.files[i * (n - 1) / (kNdvMaxFiles - 1)]);
  }
  auto& store = NdvStore::For(*client.db);
  if (store.Capacity() != kNdvCacheBytes) store.SetCapacity(kNdvCacheBytes);
  NdvAnswer answer;
  answer.total_files = n;
  answer.total_rows = total_rows;
  std::vector<const plan::ScanFile*> missing;
  std::map<std::string, std::shared_ptr<const ColumnSketch>> found;
  for (const auto* file : chosen) {
    const auto id = sketch_id(file, request);
    if (auto sketch = store.Get(id)) {
      found[file->path] = std::move(sketch);
    } else {
      missing.push_back(file);
    }
  }
  if (!missing.empty() && context.ndv_background) {
    // Taken behind the statement: queued (once) for the instance's worker, which reads each file
    // on this node as the server (the store is read only for callers who passed the checks above,
    // and only for columns their statement reads: see the access note above), one at a time,
    // resting as long as each read took. This plan keeps DuckDB's estimate.
    std::vector<std::pair<std::string, std::string>> todo;  // path, store key
    for (const auto* file : missing) todo.emplace_back(file->path, sketch_id(file, request));
    // A lake's file through its table at the snapshot (deletes applied); a Parquet file alone
    // (the caller's listing above has just read it: their file access was checked).
    const std::string table = request.lake.empty() ? "" : Ident(request.lake) + "." + Ident(request.schema) + "." + Ident(request.table) +
                                                          " AT (VERSION => " + snapshot + ")";
    const std::string column = Ident(request.column);
    const std::string hashed = NdvHashSql(column, request.whole);
    NdvFiller::For(*client.db).Enqueue(request.id + "\n@" + snapshot, [todo, table, column, hashed](dd::DatabaseInstance& database,
                                                                                                 const std::atomic<bool>& stopping) {
      auto& store = NdvStore::For(database);
      dd::Connection connection(database);
      for (const auto& [path, key] : todo) {
        if (stopping) return;
        if (store.Get(key)) continue;
        const auto start = std::chrono::steady_clock::now();
        const std::string from = table.empty() ? "read_parquet(" + Literal(path) + ") WHERE " : table + " WHERE filename = " + Literal(path) + " AND ";
        auto result = connection.Query("SELECT hardcharger_ndv_sketch(" + hashed + ") FROM " + from + column + " IS NOT NULL");
        if (result->HasError()) return;
        auto chunk = result->Fetch();
        ColumnSketch sketch;
        if (chunk && chunk->size() == 1 && !chunk->GetValue(0, 0).IsNull()) {
          auto parsed = ColumnSketch::Parse(dd::StringValue::Get(chunk->GetValue(0, 0)));
          if (!parsed) return;
          sketch = std::move(*parsed);
        }
        store.Put(key, std::move(sketch));
        // Rest as long as the read took: at most half of this worker's time.
        const auto until = std::chrono::steady_clock::now() + (std::chrono::steady_clock::now() - start);
        while (!stopping && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    });
    *why = "being sketched in the background (" + std::to_string(missing.size()) + " of " + std::to_string(chosen.size()) +
           " files to go); DuckDB's estimate until then";
    return std::nullopt;
  }
  if (!missing.empty()) {
    // The missing files over the nodes, the biggest first to the least loaded, each node's in
    // a predicate the reader prunes files by (as a file share does).
    std::vector<const plan::ScanFile*> order = missing;
    std::sort(order.begin(), order.end(), [](const auto* a, const auto* b) { return a->bytes != b->bytes ? a->bytes > b->bytes : a->path < b->path; });
    std::vector<std::string> lists(context.nodes.size());
    std::vector<int64_t> load(context.nodes.size(), 0);
    for (const auto* file : order) {
      const auto least = std::min_element(load.begin(), load.end()) - load.begin();
      lists[least] += (lists[least].empty() ? "" : ", ") + Literal(file->path);
      load[least] += std::max<int64_t>(file->bytes, 1);
    }
    std::string share = "CASE HARDCHARGER_CLUSTER_NODE()";
    std::string nodes;
    for (std::size_t i = 0; i < context.nodes.size(); ++i) {
      nodes += (nodes.empty() ? "" : ",") + context.nodes[i];
      if (!lists[i].empty()) share += " WHEN " + Literal(context.nodes[i]) + " THEN filename IN (" + lists[i] + ")";
    }
    share += " ELSE FALSE END";
    // Synchronous sketches of multiple columns can read the same cold files
    // together. Only batch direct Parquet scans with identical bound paths,
    // unchanged sampling, and no cache hits. Keep batches small.
    std::vector<const NdvRequest*> batch{&request};
    if (request.lake.empty() && missing.size() == chosen.size()) {
      // At most four sketches per file and 64 files, bounding the
      // coordinator's temporary result even for a very wide query.
      for (const auto& other : wanted) {
        if (batch.size() == 4) break;
        if (!other.lake.empty() || other.files.size() != request.files.size() ||
            std::any_of(batch.begin(), batch.end(), [&](const auto* included) { return included->id == other.id; }) ||
            !std::equal(other.files.begin(), other.files.end(), request.files.begin(),
                        [](const auto& a, const auto& b) { return a.path == b.path; }))
          continue;
        if (std::any_of(chosen.begin(), chosen.end(),
                        [&](const auto* file) { return store.Get(sketch_id(file, other)) != nullptr; }))
          continue;
        batch.push_back(&other);
      }
    }
    std::string source;
    if (request.lake.empty()) {
      std::string paths;
      for (const auto* file : missing) paths += (paths.empty() ? "" : ", ") + Literal(file->path);
      source = "read_parquet([" + paths + "], filename = true)";
    } else {
      source = Ident(request.lake) + "." + Ident(request.schema) + "." + Ident(request.table) + " AT (VERSION => " + snapshot + ")";
    }
    std::string expressions, encoded;
    for (size_t i = 0; i < batch.size(); ++i) {
      const auto column = Ident(batch[i]->column);
      const auto alias = "s" + std::to_string(i);
      expressions += ", hardcharger_ndv_sketch(" + NdvHashSql(column, batch[i]->whole) + ")";
      if (batch.size() > 1) expressions += " FILTER (WHERE " + column + " IS NOT NULL)";
      expressions += " AS " + alias;
      encoded += " || chr(1) || coalesce(hex(" + alias + "), '')";
    }
    const std::string test = batch.size() == 1 ? " AND " + Ident(request.column) + " IS NOT NULL" : "";
    const std::string inner = "SELECT filename AS f" + expressions + " FROM " + source + " WHERE (" + share + ")" +
                              test + " GROUP BY filename";
    const std::string tag = "$hcn" + tag_suffix + "$";
    // As the caller: the nodes run it under the caller's own principal and grants.
    const std::string text = chargewire_duckdb::QueryText(
        context.connection, "SELECT coalesce(string_agg(f" + encoded +
                                ", chr(2)), '') FROM hardcharger_cluster_fragments(" + tag + inner + tag + ", " +
                                Literal(nodes) + ", NULL, NULL, '" + std::to_string(missing.size()) + "')");
    std::vector<std::map<std::string, ColumnSketch>> computed(batch.size());
    size_t from = 0;
    while (from < text.size()) {
      size_t next = text.find('\2', from);
      if (next == std::string::npos) next = text.size();
      const std::string entry = text.substr(from, next - from);
      from = next + 1;
      const auto fields = Fields(entry, '\1');
      if (fields.size() != batch.size() + 1) {
        *why = "a node sent an unexpected number of sketches";
        return std::nullopt;
      }
      for (size_t j = 0; j < batch.size(); ++j) {
        const auto& hex = fields[j + 1];
        if (hex.empty()) continue;
        std::string blob;
        blob.reserve(hex.size() / 2);
        auto digit = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
        for (size_t i = 0; i + 1 < hex.size(); i += 2)
          blob.push_back(static_cast<char>(digit(hex[i]) * 16 + digit(hex[i + 1])));
        auto sketch = ColumnSketch::Parse(blob);
        if (!sketch) {
          *why = "a node sent a sketch this server cannot read";
          return std::nullopt;
        }
        computed[j][fields[0]] = std::move(*sketch);
      }
    }
    if (batch.size() > 1) {
      listings.sketch_notes += "one read of " + std::to_string(missing.size()) + " Parquet files for " +
                               std::to_string(batch.size()) + " column sketches\n";
    }
    for (const auto* file : missing) {
      // No non-null values for a column in this file means an empty sketch.
      for (size_t j = 1; j < batch.size(); ++j)
        store.Put(sketch_id(file, *batch[j]), std::move(computed[j][file->path]));
      ColumnSketch sketch = std::move(computed[0][file->path]);
      const auto id = sketch_id(file, request);
      store.Put(id, sketch);
      found[file->path] = std::make_shared<const ColumnSketch>(std::move(sketch));
    }
  }
  for (const auto* file : chosen) answer.sketches.push_back(found.at(file->path));
  // A sample's rows: the sampled files' share of the whole, from the catalog's counts.
  if (chosen.size() == n) answer.total_files = chosen.size();
  return answer;
}

// A filtered join side small enough to read at plan time (plan::FilteredSides): its rows and
// its key's sketch, which the estimates use instead of DuckDB's guess of what the filters keep.
// The same access rules as the sketches above: asked only after the boundary check, only for a
// statement's own join key and filters over a table it reads, and read AS THE CALLER (on the
// caller's own connection, where their grants apply again). The bound keeps the plan-time cost
// small: at most kFilteredMaxBytes of the columns it reads (ColumnBytesSql; the files' sizes where
// the lake does not give them) and kNdvMaxFiles files, read once per snapshot
// and filter (the store keeps the result under the scan's SQL, which names the snapshot, and
// its files).
constexpr int64_t kFilteredMaxBytes = 64ll << 20;

#ifdef HARDCHARGER_TEST_HOOKS
// Test builds only (HARDCHARGER_TEST_HOOKS): a positive number in the environment variable
// `name`, for the three settings below that let a test on small data plan as large data would.
// The build that ships reads none of them, and their names are not in it.
std::optional<double> TestSetting(const char* name, bool zero = false) {
  const char* value = std::getenv(name);
  if (!value || !*value) return std::nullopt;
  char* end = nullptr;
  const double parsed = std::strtod(value, &end);
  if (end == value || *end || !(zero ? parsed >= 0 : parsed > 0)) return std::nullopt;
  return parsed;
}
#endif

// The bound (in a test build, HARDCHARGER_PLACEMENT_FILTERED_MAX_BYTES: a small table over it).
int64_t FilteredMaxBytes() {
#ifdef HARDCHARGER_TEST_HOOKS
  static const int64_t bound = static_cast<int64_t>(
      TestSetting("HARDCHARGER_PLACEMENT_FILTERED_MAX_BYTES").value_or(static_cast<double>(kFilteredMaxBytes)));
  return bound;
#else
  return kFilteredMaxBytes;
#endif
}

// The bytes of the columns `get` reads in `files` (a DuckLake table's, at `snapshot`), from the
// lake's per-file column sizes: what a filtered read at plan time reads, where a file's size
// counts every column (TPC-H's part at SF10: 67 MB of files, its brand, type and size a small
// part of them). The question, asked between planning passes (ColumnBytes); nothing when a
// column read is nested (its sizes are its leaves').
struct ColumnBytesRequest {
  std::string sql;  // one row: the bytes, a space, the files that have sizes
  size_t files = 0;
};

std::optional<ColumnBytesRequest> ColumnBytesSql(const std::string& lake, const std::string& snapshot, dd::LogicalGet& get,
                                                 const std::vector<plan::ScanFile>& files) {
  std::string names;
  for (const auto& id : get.GetColumnIds()) {
    if (id.IsVirtualColumn() || id.GetPrimaryIndex() >= get.names.size() || id.GetPrimaryIndex() >= get.returned_types.size()) continue;
    if (get.returned_types[id.GetPrimaryIndex()].IsNested()) return std::nullopt;
    names += (names.empty() ? "" : ", ") + Literal(get.names[id.GetPrimaryIndex()].GetIdentifierName());
  }
  std::set<std::string> basenames;
  // A listed entry without a size (a DuckLake's inlined rows) has no data file and no columns' sizes.
  for (const auto& file : files) {
    if (file.bytes > 0) basenames.insert(file.path.substr(file.path.find_last_of("/\\") + 1));
  }
  if (names.empty() || basenames.empty() || snapshot.find_first_not_of("0123456789") != std::string::npos) return std::nullopt;
  std::string listed;
  for (const auto& name : basenames) listed += (listed.empty() ? "" : ", ") + Literal(name);
  const std::string meta = "\"__ducklake_metadata_" + dd::StringUtil::Replace(lake, "\"", "\"\"") + "\"";
  ColumnBytesRequest request;
  request.files = basenames.size();
  request.sql =
      "SELECT COALESCE(sum(s.column_size_bytes), 0)::BIGINT::VARCHAR || ' ' || count(DISTINCT f.data_file_id)::VARCHAR FROM " + meta +
      ".ducklake_file_column_stats s JOIN " + meta + ".ducklake_data_file f ON f.data_file_id = s.data_file_id JOIN " + meta +
      ".ducklake_column c ON c.table_id = s.table_id AND c.column_id = s.column_id WHERE c.parent_column IS NULL AND c.begin_snapshot <= " +
      snapshot + " AND (c.end_snapshot IS NULL OR c.end_snapshot > " + snapshot + ") AND c.column_name IN (" + names +
      ") AND regexp_extract(f.path, '[^/]+$') IN (" + listed + ")";
  return request;
}

// The answer to a ColumnBytesSql question, asked outside a planning pass's transaction: nothing
// when the lake's metadata does not give every file's sizes.
std::optional<int64_t> ColumnBytes(const PlannerContext& context, dd::ClientContext& client, const ColumnBytesRequest& request) {
  try {
    std::string text;
    {
      // The server's own question, of the lake's metadata tables (the caller may hold no SELECT on
      // them), like the bounds: sizes of columns the caller's checked statement reads, in files
      // of the snapshot it reads. Only the bound's decision and its note use them.
      authz::RbacSessionState::BypassScope own(client);
      text = chargewire_duckdb::QueryText(context.connection, request.sql);
    }
    const auto space = text.find(' ');
    if (space == std::string::npos || std::stoull(text.substr(space + 1)) != request.files) return std::nullopt;
    return static_cast<int64_t>(std::stoll(text.substr(0, space)));
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

struct FilteredRequest {
  std::string id;
  std::string table;
  std::string column;
  std::string sql;  // one row: the side's rows, then hex of its key's sketch, then of each group set's
  size_t groups = 0;
  int64_t files = 0;
  int64_t bytes = 0;
};

// A filtered side as read: its key's sketch (its Rows() are the side's rows) and one of each
// column set an aggregate groups it by (FilteredSide::group_names, in order).
struct FilteredAnswer {
  std::shared_ptr<const ColumnSketch> key;
  std::vector<std::shared_ptr<const ColumnSketch>> groups;
};

// The side's sketches from the store, or read now; `note` says which, and what it cost.
std::shared_ptr<const FilteredAnswer> FetchFiltered(const PlannerContext& context, dd::ClientContext& client, const FilteredRequest& request,
                                                    std::string* note) {
  auto& store = NdvStore::For(*client.db);
  if (store.Capacity() != kNdvCacheBytes) store.SetCapacity(kNdvCacheBytes);
  auto group_id = [&](size_t g) { return request.id + "\ngroup " + std::to_string(g); };
  {
    FilteredAnswer cached;
    cached.key = store.Get(request.id);
    for (size_t g = 0; cached.key && g < request.groups; ++g) {
      cached.groups.push_back(store.Get(group_id(g)));
      if (!cached.groups.back()) cached.key = nullptr;
    }
    if (cached.key) {
      *note = "estimate: filtered " + request.table + " read earlier (cached for this snapshot and filter)\n";
      return std::make_shared<const FilteredAnswer>(std::move(cached));
    }
  }
  const auto start = std::chrono::steady_clock::now();
  // As the caller: no bypass, their grants and the boundary they passed.
  const std::string text = chargewire_duckdb::QueryText(context.connection, request.sql);
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
  std::vector<std::string> fields;
  for (size_t from = 0;;) {
    const auto sep = text.find('\1', from);
    fields.push_back(text.substr(from, sep == std::string::npos ? std::string::npos : sep - from));
    if (sep == std::string::npos) break;
    from = sep + 1;
  }
  if (fields.size() != 2 + request.groups || fields[0].empty() || fields[0].find_first_not_of("0123456789") != std::string::npos) {
    throw std::runtime_error("an unreadable answer");
  }
  const uint64_t rows = std::stoull(fields[0]);
  auto parse = [rows](const std::string& hex) {
    ColumnSketch sketch;
    if (!hex.empty()) {
      std::string blob;
      blob.reserve(hex.size() / 2);
      auto digit = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
      for (size_t i = 0; i + 1 < hex.size(); i += 2) blob.push_back(static_cast<char>(digit(hex[i]) * 16 + digit(hex[i + 1])));
      auto parsed = ColumnSketch::Parse(blob);
      if (!parsed) throw std::runtime_error("a sketch this server cannot read");
      sketch = std::move(*parsed);
    }
    if (sketch.Rows() != rows) throw std::runtime_error("a sketch that does not count the side's rows");
    return sketch;
  };
  FilteredAnswer answer;
  ColumnSketch key = parse(fields[1]);
  std::vector<ColumnSketch> groups;
  for (size_t g = 0; g < request.groups; ++g) groups.push_back(parse(fields[2 + g]));
  *note = "estimate: filtered " + request.table + " read at plan time as the caller: " + std::to_string(request.files) + " files, " +
          std::to_string(request.bytes) + " bytes, " + std::to_string(ms) + " ms\n";
  for (size_t g = 0; g < groups.size(); ++g) {
    store.Put(group_id(g), groups[g]);
    answer.groups.push_back(std::make_shared<const ColumnSketch>(std::move(groups[g])));
  }
  store.Put(request.id, key);
  answer.key = std::make_shared<const ColumnSketch>(std::move(key));
  return std::make_shared<const FilteredAnswer>(std::move(answer));
}

// The id a runtime filter's merged row is kept under on the asking node.
std::string RuntimeFilterId(const PlannerContext& context, int stage) { return context.stage_prefix + "-rf" + std::to_string(stage); }

// The id a stage run on the nodes is shown under (the SQL Monitor's document): nothing is
// kept under it; a gather stage is read by the result statement as it streams.
std::string NodeStageId(const PlannerContext& context, int stage) { return context.stage_prefix + "-s" + std::to_string(stage); }

// A stage's columns as a node's result gives them to hardcharger_cluster_fragments: through Arrow,
// under the settings a node's session answers with (kPeerSessionSetup). What Arrow does not carry as
// itself arrives as what it is made of (an aggregate's state as its fields).
std::shared_ptr<arrow::Schema> GatheredSchema(dd::ClientContext& client, const plan::Stage& stage) {
  dd::vector<dd::string> names(stage.names.begin(), stage.names.end());
  auto properties = client.GetClientProperties();
  properties.arrow_output_version = dd::ArrowFormatVersion::V1_5;
  ArrowSchema exported;
  dd::ArrowConverter::ToArrowSchema(&exported, stage.types, names, properties);
  const std::function<bool(const ArrowSchema&)> complete = [&](const ArrowSchema& node) {
    if (!node.format) return false;
    for (int64_t i = 0; i < node.n_children; ++i)
      if (!node.children[i] || !complete(*node.children[i])) return false;
    return true;
  };
  if (!complete(exported)) {
    if (exported.release) exported.release(&exported);
    throw plan::NotPlaced("a gathered stage has a column Arrow does not carry");
  }
  auto schema = arrow::ImportSchema(&exported);
  if (!schema.ok()) throw plan::NotPlaced("a gathered stage's columns: " + schema.status().ToString());
  return *schema;
}

// Runtime filters (cluster_runtime_filter.hpp) for the placement: sized under the session's
// cap (hardcharger.exchange_bloom_max_bytes) and the smallest node's allowance per filter
// (BloomMemoryCap: one per thread while it is built), read where they are probed from the
// asking node. A probe in a stage that feeds an exchange is bound at plan time: the filter's shape
// is declared under its id there first (its id goes to `declared`).
plan::PlacementOptions::RuntimeFilters RuntimeFilters(const PlannerContext& context, std::vector<std::string>* declared) {
  plan::PlacementOptions::RuntimeFilters filters;
  const int64_t max_bytes = std::min(context.exchange_bloom_max_bytes, context.bloom_memory_cap);
  const int tasks = static_cast<int>(context.nodes.size());
  filters.choose = [max_bytes, tasks](double probe_rows, double passing_rows, double build_rows, bool reread, double move_cost,
                                      double build_keys, bool on_workers) -> std::optional<plan::RuntimeFilterPlan> {
    auto chosen = ChooseRuntimeFilter(probe_rows, passing_rows, build_rows, tasks, max_bytes, reread, move_cost, build_keys,
                                      on_workers ? tasks : 1);
    if (!chosen) return std::nullopt;
    return plan::RuntimeFilterPlan{chosen->bytes, chosen->pass};
  };
  filters.build_sql = [](const std::string& rows, const std::string& hash, const std::vector<std::string>& keys,
                         const plan::RuntimeFilterPlan& plan) { return RuntimeFilterBuildSql(rows, hash, keys, plan.bytes); };
  filters.probe_sql = [&context, declared](int stage, const std::vector<plan::Stage>&, const std::string& hash) {
    const std::string id = RuntimeFilterId(context, stage);
    if (context.declare_stage && std::find(declared->begin(), declared->end(), id) == declared->end()) {
      auto schema = arrow::schema({arrow::field("f", arrow::binary())});
      context.declare_stage(id, arrow::Table::MakeEmpty(schema).ValueOrDie());
      declared->push_back(id);
    }
    return RuntimeFilterProbeSql("SELECT f FROM hardcharger_cluster_stage(" + Literal(id) + ", " + Literal(context.node) + ")", hash);
  };
  return filters;
}

}  // namespace

bool PlanningForTheNodes() { return planning_for_the_nodes; }

bool PlannedShapes::Active() { return planned_shapes != nullptr; }

std::shared_ptr<arrow::Schema> PlannedShapes::Of(const std::string& stage) {
  if (planned_shapes == nullptr) return nullptr;
  const auto found = planned_shapes->find(stage);
  return found == planned_shapes->end() ? nullptr : found->second;
}

PlanningBind::PlanningBind() {
  if (planning_binds++ == 0) planning_bind_refused.clear();
}
PlanningBind::~PlanningBind() { --planning_binds; }
bool PlanningBind::Active() { return planning_binds > 0; }
void PlanningBind::Refuse(const std::string& function) {
  planning_bind_refused = "it calls " + function + "(), which answers on the node that is asked";
  throw chargewire::Error(chargewire::ErrorCode::kSqlError, planning_bind_refused, "0A000");
}
std::string PlanningBind::Refused() { return planning_bind_refused; }

std::optional<IcebergSnapshotAt> IcebergSnapshotAtTime(std::string_view metadata_json, int64_t at_ms) {
  namespace json = boost::json;
  const json::value parsed = json::parse(metadata_json);
  const json::object& metadata = parsed.as_object();
  auto number = [](const json::value* value) -> std::optional<int64_t> {
    if (value == nullptr) return std::nullopt;
    if (value->is_int64()) return value->get_int64();
    if (value->is_uint64() && value->get_uint64() <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      return static_cast<int64_t>(value->get_uint64());
    }
    return std::nullopt;
  };
  auto array = [&](const char* key) -> const json::array* {
    const auto* value = metadata.if_contains(key);
    return value != nullptr && value->is_array() ? &value->get_array() : nullptr;
  };
  // The snapshots the table has, by id: when each was written, and with which schema.
  std::map<int64_t, std::pair<int64_t, int64_t>> snapshots;
  if (const auto* listed = array("snapshots")) {
    for (const auto& entry : *listed) {
      if (!entry.is_object()) continue;
      const auto id = number(entry.as_object().if_contains("snapshot-id"));
      const auto written = number(entry.as_object().if_contains("timestamp-ms"));
      if (!id || !written) continue;
      snapshots[*id] = {*written, number(entry.as_object().if_contains("schema-id")).value_or(-1)};
    }
  }
  std::optional<int64_t> found;
  const auto* log = array("snapshot-log");
  if (log != nullptr && !log->empty()) {
    // Kept in the order it was written: the newest entry is the last.
    for (auto entry = log->rbegin(); entry != log->rend() && !found; ++entry) {
      if (!entry->is_object()) continue;
      const auto id = number(entry->as_object().if_contains("snapshot-id"));
      const auto written = number(entry->as_object().if_contains("timestamp-ms"));
      if (id && written && *written <= at_ms && snapshots.count(*id)) found = *id;
    }
  } else {
    int64_t newest = std::numeric_limits<int64_t>::min();
    for (const auto& [id, snapshot] : snapshots) {
      if (snapshot.first <= at_ms && snapshot.first >= newest) {
        newest = snapshot.first;
        found = id;
      }
    }
  }
  if (!found) return std::nullopt;
  IcebergSnapshotAt out;
  out.snapshot_id = *found;
  out.schema_id = snapshots[*found].second;
  out.current_schema_id = number(metadata.if_contains("current-schema-id")).value_or(-1);
  return out;
}

DistributedPlan PlanByPlacement(const PlannerContext& context, std::string_view sql_view, bool force) {
  DistributedPlan out;
  out.planner = "plan";
  const std::string sql(sql_view);
  planning_bind_refused.clear();  // a reason found below is this call's own
  if (context.nodes.size() < 2) {
    out.reason = "fewer than two nodes";
    return out;
  }
  // Anyone's statement is planned as its caller's own (bound and checked on the caller's
  // connection: a grant it lacks refuses it here, as on one node), and every stage runs on
  // the nodes as the caller (a token of theirs), where access control applies again. That
  // gives the one-node answer only when nothing of the statement was read with rights or
  // rules other than the caller's own: a row or masking policy bound into this plan would be
  // applied again by the node over the stage's SQL (and the stage's SQL and EXPLAIN would
  // show it), and a view read with its owner's rights would be read with the caller's (and
  // show what it reads). Such statements, a full administrator's aside, run on this node.
  // What remains in the stages (file names, snapshot ids, and range cuts, which are taken
  // only on a column the statement itself reads from that scan) is what the caller may read.
  auto& client = *dd::capiv2::Convert(context.connection)->context;
  // Exchanges between the nodes: their readers are bound here, in the caller's session, to
  // the columns their stages were bound to (never to rows); nothing of that outlives the planning.
  const bool exchanges = !context.exchange_statement.empty();
  struct ForgetPlanned {
    dd::ClientContext& client;
    const std::string& statement;
    ~ForgetPlanned() {
      if (!statement.empty()) exchange::ForgetPlannedExchanges(client, statement);
    }
  } forget_planned{client, context.exchange_statement};
  std::string nodes;
  for (const auto& node : context.nodes) nodes += (nodes.empty() ? "" : ",") + node;
  std::string tag_suffix;
  for (char c : context.stage_prefix) {
    if (std::isalnum(static_cast<unsigned char>(c))) tag_suffix += c;
  }
  // The snapshot each lake is read at, by every stage on every node: the one this node sees now.
  // A retry after a lost node reads at the first run's snapshots.
  std::map<std::string, std::string> snapshots = context.pinned_snapshots;
  std::set<std::string> lakes_to_pin;
  // An Iceberg table is pinned by itself, as LakeKey's note says: the tables to ask the
  // snapshot of (by IcebergName), and for EXPLAIN what each table of the plan is read at.
  std::set<std::string> tables_to_pin;
  std::map<std::string, std::string> iceberg_notes;
  // Iceberg tables the plan has other columns of than their pinned snapshot has.
  std::set<std::string> tables_changed;
  // The unit of the snapshot the statement names itself for a scan's table (plan::ScanAtUnit),
  // by the scan's table index, in this pass.
  std::map<uint64_t, std::string> named_units;
  // When the first planning pass's transaction started (ms since the epoch): what the Iceberg
  // tables are pinned at (IcebergSnapshotAtTime).
  int64_t planned_at_ms = -1;
  double scan_rows = -1;
  double read_rows = 0;
  plan::StagePlan stages;
  std::vector<std::string> names;
  int64_t files = -1, bytes = 0;
  std::string source;
  // Scans the statement joins on a whole-number key, cut into the same ranges of it where
  // their files are clustered on it: such a join runs on every node with nothing sent
  // between nodes. The bounds are asked for between planning passes (a pass holds the plan
  // in a transaction of the caller's connection).
  struct Ranged {
    std::string key;
    std::vector<int64_t> cuts;
    int family = 0;
  };
  std::map<uint64_t, std::vector<Ranged>> ranged;  // by the scan's table index, in this pass
  BoundsAnswers bounds;
  std::vector<BoundsRequest> bounds_wanted;
  std::string bounds_notes;  // for EXPLAIN: shared footer reads across all planning passes
  // A source of Parquet files (read_parquet, a DuckLake table) too few or too uneven to share
  // out whole is shared out by its rows' numbers in their files, cut by the files' row
  // groups: asked for between passes like the bounds, by the files' paths.
  // Footers read to plan it, at most: these, or two for each task (files alike are no more
  // uneven than that with more of them). Each is a read at plan time, and of object storage a request.
  static constexpr size_t kRowShareFiles = 16;
  static constexpr double kRowShareBytes = double{256} * (1 << 20);  // a source known to be smaller is not worth the footers
  static constexpr double kRowShareUneven = 1.5;                     // whole files give a task this many times its share
  std::map<std::string, std::optional<RowGroupsRead>> row_groups;
  struct RowGroupsRequest {
    std::string id;
    std::string lake;         // empty for files the statement names
    std::string inlined_sql;  // counts the rows the scan reads that are in no file, when the listing has such an entry
    std::vector<plan::ScanFile> files;
  };
  std::vector<RowGroupsRequest> row_groups_wanted;
  // For EXPLAIN: the Iceberg tables the statement reads that only the asking node reads.
  std::set<std::string> asked_node_tables;
  const int tasks = static_cast<int>(context.nodes.size());
  std::string range_notes;  // for EXPLAIN: what was decided for each join key, and why
  // Materialized CTEs whose readers could each have a copy of the CTE's plan (plan::InlineCtes):
  // such a statement is planned both ways, and the cheaper plan kept.
  bool local_cte = false;             // defer reconsideration until the copies can beat a local CTE-once plan
  bool cte_copies = false;            // this pass plans with the copies
  // Copies are planned only for a statement the CTE-once plan estimates at this much or more:
  // whatever the copies save is less than that plan's cost, and planning them takes a few tens of
  // milliseconds (another planning pass or two), which a shorter statement would not get back.
  static constexpr double kCteCopiesWorthSeconds = 0.5;
  // What the copies' plan must cost less than for its stages to be written (the CTE-once plan's cost).
  double cost_to_beat = std::numeric_limits<double>::infinity();
  std::vector<plan::CopiedCte> ctes;  // such CTEs, as the last pass found (or copied) them
  std::string cte_notes;              // for EXPLAIN: which way was kept, and both estimates
  auto key_ranges = [&](dd::LogicalOperator& root) {
    ranged.clear();
    bounds_wanted.clear();
    range_notes.clear();
    int family = 0;
    for (const auto& members : plan::JoinKeyClasses(root)) {
      ++family;
      std::string named;
      for (const auto& member : members) {
        named += (named.empty() ? "" : " = ") +
                 (member.get->GetTable() ? member.get->GetTable()->name.GetIdentifierName() : member.get->function.GetName().GetIdentifierName()) +
                 "." + member.column;
      }
      auto note = [&](const std::string& what) { range_notes += "join key " + named + ": " + what + "\n"; };
      struct Member {
        const plan::JoinKey* key;
        const std::vector<plan::KeyBound>* bounds;
        double weight;
      };
      std::vector<Member> known;
      const auto before = bounds_wanted.size();
      for (const auto& member : members) {
        auto request = BoundsOf(*member.get, member.column, tasks);
        if (!request) continue;
        auto found = bounds.find(request->id);
        if (found == bounds.end()) {
          bounds_wanted.push_back(std::move(*request));
        } else if (found->second) {
          double weight = 0;
          for (const auto& bound : *found->second) weight += bound.weight;
          known.push_back({&member, &*found->second, weight});
        }
      }
      // Matching cuts need at least two sources. Don't open up to 32 Parquet
      // footers (or query a lake catalog) just to learn one side's ranges.
      if (known.empty() && bounds_wanted.size() == before + 1) {
        bounds_wanted.pop_back();
        note("no key ranges, skipped bounds lookup for a single eligible source");
        continue;
      }
      if (bounds_wanted.size() != before) continue;
      if (known.size() < 2) {
        note("no key ranges, fewer than two of its sources have every file's bounds of it (" + std::to_string(known.size()) + " of " +
             std::to_string(members.size()) + ")");
        continue;
      }
      // The biggest source chooses the cuts; the others take them where they pass the same check.
      const auto biggest = std::max_element(known.begin(), known.end(), [](const Member& a, const Member& b) { return a.weight < b.weight; });
      const auto cuts = plan::RangeCuts(*biggest->bounds, tasks);
      if (!cuts) {
        note("no key ranges, the biggest source's files are not clustered on it");
        continue;
      }
      std::vector<const Member*> alike;
      for (const auto& member : known) {
        if (&member == &*biggest || plan::RangeCuts(*member.bounds, tasks, *cuts)) alike.push_back(&member);
      }
      if (alike.size() < 2) {
        note("no key ranges, no other source's files are clustered like the biggest one's");
        continue;
      }
      std::string at;
      for (int64_t cut : *cuts) at += (at.empty() ? "" : ", ") + std::to_string(cut);
      note(std::to_string(alike.size()) + " of " + std::to_string(members.size()) + " sources can be read in key ranges cut at " + at);
      for (const auto* member : alike) ranged[member->key->get->table_index.index].push_back({member->key->column, *cuts, family});
    }
  };
  // Distinct-count sketches asked for between passes, like the bounds: answers by request id.
  std::map<std::string, std::optional<NdvAnswer>> ndv_answers;
  // One plan and caller only. Check file access, sizes and timestamps afresh
  // for every subsequent plan, including in the same session.
  FileListings file_listings;
  std::vector<NdvRequest> ndv_wanted;
  // What the sketches say, worked out once for the statement: every pass (and each way a CTE is
  // planned) asks the same of them, and each answer unions a table's files' sketches. By the
  // answer (an entry of ndv_answers, which keeps its place in the map once made).
  std::map<const NdvAnswer*, plan::ColumnStats> ndv_estimated;
  std::map<std::pair<const NdvAnswer*, const NdvAnswer*>, double> overlap_estimated;
  // Shares of a column's values among a filtered side's keys (NdvSource::matched), by both.
  std::map<std::pair<const ColumnSketch*, const NdvAnswer*>, std::optional<double>> matched_estimated;
  std::string ndv_notes;
  // Filtered sides read at plan time, by request id; asked for between passes too.
  std::map<std::string, std::shared_ptr<const FilteredAnswer>> filtered_answers;
  std::vector<FilteredRequest> filtered_wanted;
  std::set<std::string> filtered_noted;
  // The bytes of the columns filtered sides read, by question (ColumnBytesSql).
  std::map<std::string, std::optional<int64_t>> column_bytes;
  std::vector<ColumnBytesRequest> column_bytes_wanted;
  auto pass = [&] {
    lakes_to_pin.clear();
    tables_to_pin.clear();
    tables_changed.clear();
    iceberg_notes.clear();
    named_units.clear();
    row_groups_wanted.clear();
    asked_node_tables.clear();
    ndv_wanted.clear();
    filtered_wanted.clear();
    column_bytes_wanted.clear();
    files = -1;
    struct Planning {
      Planning() { planning_for_the_nodes = true; }
      ~Planning() { planning_for_the_nodes = false; }
    } planning;
    client.RunFunctionInTransaction([&] {
      // The first pass binds the statement as one node would: in a transaction that sees each
      // Iceberg table as it was when the transaction started (the extension's rule). Every
      // table is pinned at what it was then: one instant for all, as one node's transaction.
      if (planned_at_ms < 0)
        planned_at_ms =
            dd::Timestamp::GetEpochMs(dd::MetaTransaction::Get(client).GetCurrentTransactionStartTimestamp());
      authz::BeginDistributionCheck(client);
      // The caller's statement alone is bound under a PlanningBind: the stage SQL written below
      // is the planner's own, and reads the stages before it through functions of this server.
      auto optimized = [&] {
        PlanningBind bind;
        return plan::Optimize(client, sql);
      }();
      // Before anything reads statistics of what the statement scans or cuts ranges from them.
      if (!context.unrestricted_admin) {
        if (const std::string boundary = authz::DistributionBoundaryAfterPlanning(client); !boundary.empty()) {
          throw plan::NotPlaced("for this caller, " + boundary);
        }
      }
      // A volatile function runs where one node runs the statement: one sequence, one random state.
      if (const std::string called = plan::VolatileFunction(*optimized.root); !called.empty()) {
        throw plan::NotPlaced("the statement calls a volatile function (" + called + "), which runs on one node");
      }
      scan_rows = ScanRows(*optimized.root).value_or(-1);
      if (context.applied_by_row_id) read_rows = ReadRows(client, *optimized.root);
      names = optimized.names;
      // No new source: the copies read what the checked plan reads, bound as the statement was.
      {
        PlanningBind bind;
        ctes = plan::InlineCtes(optimized, tasks, cte_copies);
      }
      key_ranges(*optimized.root);
      plan::PlacementOptions options;
      // After the boundary check above, and only for columns the checked plan reads.
      std::map<std::string, std::string> request_of;  // by "<table index>\n<column>"; read by options.ndv in Place
      if (context.ndv_estimates) {
        auto id_of = [&](const plan::ColumnOrigin& origin) -> const std::optional<NdvAnswer>* {
          const std::string at = std::to_string(origin.get->table_index.index) + "\n" + origin.column;
          auto known = request_of.find(at);
          if (known == request_of.end()) return nullptr;
          auto answer = ndv_answers.find(known->second);
          return answer == ndv_answers.end() ? nullptr : &answer->second;
        };
        for (const auto& origin : plan::EstimateColumns(*optimized.root)) {
          auto request = NdvRequestOf(origin);
          if (!request) continue;
          request_of[std::to_string(origin.get->table_index.index) + "\n" + origin.column] = request->id;
          if (!ndv_answers.count(request->id)) ndv_wanted.push_back(std::move(*request));
        }
        plan::NdvSource source;
        source.ndv = [id_of, &ndv_estimated](const plan::ColumnOrigin& origin) -> std::optional<plan::ColumnStats> {
          const auto* answer = id_of(origin);
          if (!answer || !*answer) return std::nullopt;
          const NdvAnswer* at = &**answer;
          auto known = ndv_estimated.find(at);
          if (known == ndv_estimated.end()) {
            const auto estimate = NdvOf(at->Set());
            known = ndv_estimated.emplace(at, plan::ColumnStats{estimate.estimate, at->total_rows, estimate.error, estimate.method}).first;
          }
          return known->second;
        };
        source.overlap = [id_of, &overlap_estimated](const plan::ColumnOrigin& a, const plan::ColumnOrigin& b) -> std::optional<double> {
          const auto *x = id_of(a), *y = id_of(b);
          if (!x || !*x || !y || !*y) return std::nullopt;
          const std::pair<const NdvAnswer*, const NdvAnswer*> at{&**x, &**y};
          auto known = overlap_estimated.find(at);
          if (known == overlap_estimated.end()) known = overlap_estimated.emplace(at, OverlapOf(at.first->Set(), at.second->Set()).estimate).first;
          return known->second;
        };
        // Filtered sides: read once their lake is pinned (the scan's SQL names the snapshot).
        std::map<std::pair<const dd::LogicalOperator*, std::string>, std::string> side_of;  // (scan, key column) -> request id
        // (scan, group columns) -> the request reading them and their place among its group sets
        std::map<std::pair<const dd::LogicalGet*, std::vector<std::string>>, std::pair<std::string, size_t>> groups_of;
        for (const auto& side : plan::FilteredSides(*optimized.root)) {
          std::string kind;
          const std::string lake = LakeOf(*side.get, &kind);
          auto snapshot = snapshots.find(LakeKey(lake));
          if (kind != "ducklake" || snapshot == snapshots.end()) continue;
          const std::string table = side.get->GetTable()->name.GetIdentifierName();
          auto listed = plan::BoundFiles(*side.get);
          if (!listed) continue;
          int64_t bytes = 0;
          std::string paths;
          for (const auto& file : *listed) {
            bytes += file.bytes;
            paths += "\n" + file.path;
          }
          // Bounded by the bytes of the columns read, where the lake gives them (asked between passes).
          bool columns = false;
          if (bytes > FilteredMaxBytes() && listed->size() <= kNdvMaxFiles) {
            if (auto request = ColumnBytesSql(lake, snapshot->second, *side.get, *listed)) {
              auto answer = column_bytes.find(request->sql);
              if (answer == column_bytes.end()) {
                column_bytes_wanted.push_back(std::move(*request));
                continue;  // planned again once the lake has answered
              } else if (answer->second) {
                bytes = *answer->second;
                columns = true;
              }
            }
          }
          if (bytes > FilteredMaxBytes() || listed->size() > kNdvMaxFiles) {
            if (context.reconsider_local && (ctes.empty() || local_cte) && exchanges &&
                !ExchangeService::IsObjectPlanStatement(context.exchange_statement)) {
              options.unmeasured_filters.insert(side.get);
            }
            if (filtered_noted.insert(table).second) {
              ndv_notes += "estimate: filtered " + table + " not read at plan time (" + std::to_string(listed->size()) + " files, " +
                           std::to_string(bytes) + (columns ? " bytes of the columns read" : " bytes") + "; the bound is " + std::to_string(kNdvMaxFiles) + " files, " +
                           std::to_string(FilteredMaxBytes()) + " bytes)\n";
            }
            continue;
          }
          std::string key_sql;
          try {
            key_sql = plan::FilteredKeySql(client, side, snapshot->second);
          } catch (const std::exception&) {
            continue;  // DuckDB's estimate stays
          }
          FilteredRequest request;
          request.id = "filtered\n" + lake + "\n" + side.key.column + "\n" + (side.key.whole_number ? "1" : "0") + "\n" + key_sql + paths;
          request.table = table;
          request.column = side.key.column;
          request.files = static_cast<int64_t>(listed->size());
          request.bytes = bytes;
          request.groups = side.group_names.size();
          request.sql = "SELECT count(*)::VARCHAR || chr(1) || coalesce(hex(hardcharger_ndv_sketch(" + NdvHashSql("k", side.key.whole_number) +
                        ")), '')";
          // Each group set's combinations, as hashes of the set (FilteredKeySql's g0, g1, ...).
          for (size_t g = 0; g < request.groups; ++g) {
            request.sql += " || chr(1) || coalesce(hex(hardcharger_ndv_sketch(g" + std::to_string(g) + ")), '')";
            groups_of[{side.get, side.group_names[g]}] = {request.id, g};
          }
          request.sql += " FROM (" + key_sql + ")";
          side_of[{side.scan, side.key.column}] = request.id;
          if (!filtered_answers.count(request.id)) filtered_wanted.push_back(std::move(request));
        }
        source.filtered = [&filtered_answers, side_of](const dd::LogicalOperator& scan,
                                                            const plan::ColumnOrigin* key) -> std::optional<plan::FilteredStats> {
          for (const auto& [at, id] : side_of) {
            if (at.first != &scan || (key && at.second != key->column)) continue;
            auto answer = filtered_answers.find(id);
            if (answer == filtered_answers.end() || !answer->second) return std::nullopt;
            const auto distinct = answer->second->key->Distinct();
            return plan::FilteredStats{static_cast<double>(answer->second->key->Rows()), distinct.estimate, "read at plan time, " + distinct.method};
          }
          return std::nullopt;
        };
        // The share of the other key's values among a filtered side's keys, worked out once per pair.
        source.matched = [&filtered_answers, &matched_estimated, side_of, id_of](const dd::LogicalOperator& scan, const plan::ColumnOrigin& key,
                                                                                 const plan::ColumnOrigin& other) -> std::optional<double> {
          auto at = side_of.find({&scan, key.column});
          if (at == side_of.end()) return std::nullopt;
          auto answer = filtered_answers.find(at->second);
          if (answer == filtered_answers.end() || !answer->second || !answer->second->key) return std::nullopt;
          const auto* whole = id_of(other);
          if (!whole || !*whole) return std::nullopt;
          const std::pair<const ColumnSketch*, const NdvAnswer*> pair{answer->second->key.get(), &**whole};
          auto known = matched_estimated.find(pair);
          if (known == matched_estimated.end()) known = matched_estimated.emplace(pair, ShareIn(*pair.first, pair.second->Set())).first;
          return known->second;
        };
        source.combined = [&filtered_answers, groups_of](const dd::LogicalGet& get, const std::vector<std::string>& columns) -> std::optional<double> {
          auto at = groups_of.find({&get, columns});
          if (at == groups_of.end()) return std::nullopt;
          auto answer = filtered_answers.find(at->second.first);
          if (answer == filtered_answers.end() || !answer->second || at->second.second >= answer->second->groups.size()) return std::nullopt;
          return answer->second->groups[at->second.second]->Distinct().estimate;
        };
        options.ndv = std::move(source);
      }
      options.tasks = tasks;
      options.cost_to_beat = cost_to_beat;
      options.task_memory_bytes = static_cast<double>(context.smallest_node_memory_bytes);
      options.single_memory_bytes = static_cast<double>(context.node_memory_bytes);
      // Whether a scan is shared out or read here, and what moves between the nodes, is the
      // placement's choice by cost, unless the caller insists.
      if (!exchanges) options.off = {"hash", "broadcast"};
      // How many times over rows and bytes cost: once.
      double scale = 1.0;
#ifdef HARDCHARGER_TEST_HOOKS
      // Test builds only: with HARDCHARGER_PLACEMENT_COST_SCALE set (tests of what moves between
      // the nodes), that many times over, so that data too small for a stage to pay for itself is
      // planned as data that many times bigger would be.
      static const double configured_scale = TestSetting("HARDCHARGER_PLACEMENT_COST_SCALE").value_or(1.0);
      scale = configured_scale;
      if (scale != 1.0) options.cost = options.cost.Scaled(scale);
#endif
      // Through object storage each stage waits for the manifests of the exchanges it reads.
      if (exchanges && ExchangeService::IsObjectPlanStatement(context.exchange_statement)) {
        // A repartition for each EXCEPT input costs more than gathering
        // directly on this path (Q87). Keep the existing placement here.
        options.off.insert("except");
        double wait = options.cost.object_stage_seconds;
#ifdef HARDCHARGER_TEST_HOOKS
        // Test builds only: HARDCHARGER_PLACEMENT_OBJECT_STAGE_SECONDS sets that wait (tests of the
        // exchange's mechanics through object storage plan as the direct exchange would, with 0).
        static const std::optional<double> configured = TestSetting("HARDCHARGER_PLACEMENT_OBJECT_STAGE_SECONDS", true);
        wait = configured.value_or(wait);
#endif
        options.cost.stage_seconds += wait;
        // A stage reading another's polls for its manifest: each hop waits for it.
        options.cost.hop_seconds += wait;
      }
      options.bind_exchange_stages = exchanges;
      options.across = force;
      options.one_node_margin = force ? context.one_node_margin : 0;
      if (context.written_result) options.written_byte_seconds = kWrittenByteSeconds * scale;
      // The statement scans the target (a DELETE's or UPDATE's WHERE may read more: then the
      // target is among the rows counted, and the change by row id is costed no lower).
      if (context.applied_by_row_id && read_rows > 0) options.applied_by_row_id = read_rows;
      options.task_names = context.nodes;
      options.task_name_sql = "HARDCHARGER_CLUSTER_NODE()";
      // The unit of the snapshot the statement itself names for an Iceberg table ("" for none).
      auto named_unit = [&](dd::LogicalGet& get) -> const std::string& {
        auto found = named_units.find(get.table_index.index);
        if (found == named_units.end())
          found = named_units.emplace(get.table_index.index, plan::ScanAtUnit(client, get)).first;
        return found->second;
      };
      options.scan = [&](dd::LogicalGet& get, int tasks) {
        plan::ScanInfo info;
        std::string kind;
        const std::string lake = LakeOf(get, &kind);
        if (lake.empty() && !ReadsFiles(get)) return info;
        // Every node reads an Iceberg table from the catalog itself, as the table is when its
        // own part binds: a commit in between would give two nodes two snapshots, and the
        // shares of one do not fit the other. So every part reads the one snapshot the
        // statement is pinned to (options.at_version), or the version the statement names.
        // At a time the statement names, each node would look the snapshot up itself: such a
        // scan is the asking node's, as a table only that node has.
        const bool iceberg = kind == "iceberg";
        const std::string unit = iceberg ? named_unit(get) : std::string();
        if (iceberg && !unit.empty() && unit != "version") {
          asked_node_tables.insert(lake + "." + get.GetTable()->ParentSchema().name.GetIdentifierName() + "." +
                                   get.GetTable()->name.GetIdentifierName());
          return info;
        }
        info.shared = true;
        auto listed = plan::BoundFiles(get);
        if (!listed) return info;
        const auto scan_name = get.GetTable() ? lake + "." + get.GetTable()->ParentSchema().name.GetIdentifierName() +
                                                    "." + get.GetTable()->name.GetIdentifierName()
                                              : get.function.GetName().GetIdentifierName() + "(...)";
        int64_t total = 0;
        for (const auto& file : *listed) total += file.bytes;
        if (static_cast<int64_t>(listed->size()) > files) {
          files = static_cast<int64_t>(listed->size());
          bytes = total;
          source = scan_name;
        }
        plan::FileBalance balance;
        info.split = plan::FileShares(*listed, tasks, &balance);
        // Whole files leave a task with none, or one with half as much again as its share: by
        // row numbers, when that leaves the heaviest task with less.
        // A lake's table once its snapshot is pinned: every node then reads what was asked about.
        const auto pinned =
            lake.empty() ? snapshots.end() : snapshots.find(iceberg ? IcebergKey(IcebergName(get)) : LakeKey(lake));
        const bool by_rows = tasks > 1 && listed->size() <= std::max(kRowShareFiles, static_cast<size_t>(2 * tasks)) &&
                             (force || total <= 0 || static_cast<double>(total) * scale >= kRowShareBytes) &&
                             (!info.split || balance.idle > 0 || balance.heaviest * tasks >= kRowShareUneven - 1e-6);
        // An Iceberg table that row numbers would share out better is pinned for that: the
        // pass after reads its footers. (One whole files serve is pinned when a part reads it.)
        if (iceberg && unit.empty() && pinned == snapshots.end() && by_rows) tables_to_pin.insert(IcebergName(get));
        const bool numbered = lake.empty() ? ReadsParquet(get) : unit == "version" || pinned != snapshots.end();
        if (numbered && by_rows) {
          RowGroupsRequest request;
          request.lake = lake;
          std::set<std::string> paths;
          std::string inlined;  // the listing's entries for a DuckLake table's inlined rows, which are in no file
          for (const auto& file : *listed) {
            request.id += file.path + "\n";
            paths.insert(file.path);
            if (!lake.empty() && file.path.rfind("ducklake_inlined_data_", 0) == 0) {
              inlined += (inlined.empty() ? "" : ", ") + Literal(file.path);
            } else {
              request.files.push_back(file);
            }
          }
          const auto numbers = RowNumbers(get);
          bool asked = paths.size() == listed->size() && numbers && !request.files.empty();
          if (asked && !inlined.empty()) {
            // What row numbers a reader gives rows that are in no file is its own business:
            // such a table is shared out by them only when this scan, at its snapshot, reads none.
            try {
              request.inlined_sql =
                  "SELECT count(*)::VARCHAR FROM (" +
                  plan::ScanWhere(client, get, plan::ScanColumn(get, "filename") + " IN (" + inlined + ")",
                                  pinned == snapshots.end() ? std::string() : pinned->second)
                      .query->ToString() +
                  ")";
              request.id += request.inlined_sql;
            } catch (const std::exception&) {
              asked = false;
            }
          }
          auto found = row_groups.find(request.id);
          if (!asked) {
            // A file listed twice is read twice, and a reader may give no row numbers: left
            // to the whole files' shares.
          } else if (found == row_groups.end()) {
            if (std::none_of(row_groups_wanted.begin(), row_groups_wanted.end(), [&](const auto& wanted) { return wanted.id == request.id; })) {
              row_groups_wanted.push_back(std::move(request));
            }
          } else if (found->second) {
            double heaviest = 0;
            std::vector<size_t> touched;
            const auto cuts = plan::RowCuts(found->second->groups, tasks, &heaviest, &touched);
            if (cuts && (!info.split || balance.idle > 0 || heaviest < 0.9 * balance.heaviest)) {
              info.split = plan::RowShares(*numbers, *cuts);
              std::string at;
              for (int64_t cut : *cuts) at += (at.empty() ? "" : ", ") + std::to_string(cut);
              info.split->share.counts = std::move(touched);
              info.split->share.row_note = scan_name + ": " + std::to_string(request.files.size()) +
                                           (request.files.size() == 1 ? " file" : " files") +
                                           " shared out by row numbers cut at " + at +
                                           " (footers read to plan it: " + std::to_string(found->second->read) +
                                           ", kept from earlier plans: " + std::to_string(found->second->kept) + ")\n";
            }
          }
        }
        if (info.split) info.split->share.source = scan_name;
        if (auto found = ranged.find(get.table_index.index); found != ranged.end() && info.split) {
          for (const auto& by : found->second) info.more.push_back(plan::RangeShares(plan::ScanColumn(get, by.key), by.key, by.cuts, by.family));
        }
        return info;
      };
      options.at_version = [&](dd::LogicalGet& get) -> std::string {
        std::string kind;
        const std::string lake = LakeOf(get, &kind);
        if (kind == "iceberg") {
          const std::string name = IcebergName(get);
          const std::string shown = dd::StringUtil::Replace(name, "\"", "");
          const std::string& unit = named_unit(get);
          if (unit == "version") {
            iceberg_notes[name] = shown + ": an Iceberg table, read at the version the statement names\n";
            return "";
          }
          if (!unit.empty()) return "";  // the asking node's scan: asked_node_tables
          auto found = snapshots.find(IcebergKey(name));
          if (found == snapshots.end()) {
            tables_to_pin.insert(name);
            return "";
          }
          // The nodes read the snapshot's own columns, by their places: the plan must have the same.
          if (auto columns = snapshots.find(IcebergColumnsKey(name));
              columns == snapshots.end() || columns->second != IcebergColumns(get)) {
            tables_changed.insert(shown);
          }
          iceberg_notes[name] = shown + ": an Iceberg table, read at snapshot " + found->second +
                                " wherever it is read (the one it was at when the statement was planned)\n";
          return found->second;
        }
        if (kind != "ducklake") return "";
        auto found = snapshots.find(LakeKey(lake));
        if (found != snapshots.end()) return found->second;
        lakes_to_pin.insert(lake);
        return "";
      };
      options.combine_states = [](const std::string& column, const dd::LogicalType& state) {
        // The fragments' rows arrive through Arrow, which does not carry a state as one:
        // rebuild each from DuckDB's bound state metadata, then combine (as cluster_planner.cc).
        auto value = dd::make_uniq<dd::CastExpression>(dd::LogicalType::VARIANT(),
                                                        dd::make_uniq<dd::ColumnRefExpression>(dd::Identifier(column)));
        auto rebuilt = dd::ExportAggregateFunction::StateToSQL(state, std::move(value));
        if (!rebuilt) throw plan::NotPlaced("an aggregate's bound state cannot be rebuilt after transport");
        return "list_reduce(list(" + rebuilt->ToString() + "), lambda x, y: combine(x, y))";
      };
      options.restore_state = [](const std::string& column, const dd::LogicalType& state) {
        auto value = dd::make_uniq<dd::CastExpression>(dd::LogicalType::VARIANT(),
                                                        dd::make_uniq<dd::ColumnRefExpression>(dd::Identifier(column)));
        auto rebuilt = dd::ExportAggregateFunction::StateToSQL(state, std::move(value));
        if (!rebuilt) throw plan::NotPlaced("an aggregate's bound state cannot be rebuilt after transport");
        return rebuilt->ToString();
      };
      if (context.exchange_bloom && !context.node.empty())
        options.runtime_filters = RuntimeFilters(context, &out.declared);
#ifdef HARDCHARGER_TEST_HOOKS
      // Test builds only (HARDCHARGER_TEST_HOOKS): with HARDCHARGER_TEST_RUNTIME_FILTERS_ALWAYS set,
      // every runtime filter the plan's shapes allow (and the chooser does not refuse) is taken,
      // whatever the cost says: tests of what a filter does, where on these machines it never pays.
      if (options.runtime_filters && std::getenv("HARDCHARGER_TEST_RUNTIME_FILTERS_ALWAYS") != nullptr) {
        options.runtime_filters->always = true;
      }
#endif
      options.input_sql = [&](const plan::InputRef& input, const std::vector<plan::Stage>& written) {
        const auto& producer = written.at(static_cast<size_t>(input.stage));
        if (producer.filter) throw plan::NotPlaced("a runtime filter's stage is read only by its probes");
        if (producer.output == plan::Output::kHash || producer.output == plan::Output::kBroadcast) {
          // Read where the exchange delivers: by the nodes' tasks, each its own rows of it.
          if (!exchanges) throw plan::NotPlaced("the plan needs an exchange between nodes, which this cluster does not run");
          if (input.task >= 0) throw plan::NotPlaced("an exchange between nodes is read by a stage on the nodes");
          if (producer.task_sql.size() != 1 || producer.types.empty() || producer.types.size() != producer.names.size()) {
            throw plan::NotPlaced("a stage that feeds an exchange was not bound");
          }
          std::vector<std::string> columns(producer.names.begin(), producer.names.end());
          exchange::DeclarePlannedExchange(client, exchange::ExchangeKey{context.exchange_statement, static_cast<uint32_t>(input.stage)},
                                           producer.types, columns);
          // What one node reads of it, for the plan that node makes of the reading stage.
          const double share = producer.output == plan::Output::kHash ? producer.rows / static_cast<double>(context.nodes.size()) : producer.rows;
          std::string stats;
          if (!producer.distinct.empty() && producer.distinct.size() == producer.types.size()) {
            stats = ", [";
            for (size_t i = 0; i < producer.distinct.size(); ++i) {
              if (i) stats += ", ";
              stats += std::to_string(producer.distinct[i]);
            }
            stats += "]";
          }
          return "SELECT * FROM hardcharger_exchange_scan(" + Literal(context.exchange_statement) + ", " +
                 std::to_string(input.stage) + ", " + std::to_string(static_cast<int64_t>(std::max(share, 1.0))) +
                 stats + ")";
        }
        if (!producer.on_workers || producer.output != plan::Output::kGather || producer.task_sql.size() != 1 || input.task < 0) {
          throw plan::NotPlaced("a stage of the nodes is gathered on the asking node only");
        }
        const std::string tag = "$hcp" + tag_suffix + std::to_string(input.stage) + "$";
        const std::string rows = std::to_string(static_cast<int64_t>(std::max(producer.rows, 1.0)));
        // Under the stage's own id, so the SQL Monitor shows each stage the result reads apart.
        return "SELECT * FROM hardcharger_cluster_fragments(" + tag + producer.task_sql[0] + tag + ", " + Literal(nodes) +
               ", " + Literal(NodeStageId(context, input.stage)) + ", NULL, '" + rows + "')";
      };
      // SQL the placement binds for a stage's columns starts nothing: a gathered stage it
      // reads answers with the columns declared here, just before, from the stage's own SQL.
      std::map<std::string, std::shared_ptr<arrow::Schema>> shapes;
      options.declare_gathered = [&](const plan::Stage& gathered) {
        shapes[NodeStageId(context, gathered.id)] = GatheredSchema(client, gathered);
      };
      options.shape_bind = [&](const std::function<void()>& bind) {
        struct Scope {
          explicit Scope(const std::map<std::string, std::shared_ptr<arrow::Schema>>* shapes) : before(planned_shapes) { planned_shapes = shapes; }
          ~Scope() { planned_shapes = before; }
          const std::map<std::string, std::shared_ptr<arrow::Schema>>* before;
        } scope(&shapes);
        bind();
      };
      stages = plan::Place(client, optimized, options);
    });
  };
  // One planning pass, and another with the bounds it found it could use. `passed`: the pass
  // was just made, with every answer it had, and only what it asked for is still to do.
  auto attempt = [&](bool passed) {
    if (!passed) pass();
    if (!row_groups_wanted.empty()) {
      for (const auto& request : std::vector<RowGroupsRequest>(row_groups_wanted)) {
        if (row_groups.count(request.id)) continue;
        row_groups[request.id] = std::nullopt;
        if (!request.inlined_sql.empty()) {
          // As the caller, like every read of the statement's tables at plan time.
          try {
            if (chargewire_duckdb::QueryText(context.connection, request.inlined_sql) != "0") continue;
          } catch (const std::exception&) {
            continue;
          }
        }
        // A lake's data files are the server's to read, not the caller's (who may hold no
        // right to read files): how many rows the row groups have of the files of a table the
        // caller's checked statement reads, which says nothing of what is in the rows.
        std::optional<authz::RbacSessionState::BypassScope> own;
        if (!request.lake.empty()) own.emplace(client);
        row_groups[request.id] = FetchRowGroups(context, request.files, !request.lake.empty());
      }
      pass();
    }
    if (!column_bytes_wanted.empty()) {
      for (const auto& request : std::vector<ColumnBytesRequest>(column_bytes_wanted)) {
        if (!column_bytes.count(request.sql)) column_bytes[request.sql] = ColumnBytes(context, client, request);
      }
      pass();
    }
    // Sketches are asked for once the lakes are pinned (they are read at the pinned snapshot).
    bool sketched = false;
    for (const auto& request : ndv_wanted) {
      auto snapshot = snapshots.find(LakeKey(request.lake));
      if ((!request.lake.empty() && snapshot == snapshots.end()) || ndv_answers.count(request.id)) continue;
      std::string why;
      try {
        ndv_answers[request.id] =
            FetchNdv(context, client, request, ndv_wanted, request.lake.empty() ? "" : snapshot->second, tag_suffix,
                     file_listings, &why);
      } catch (const std::exception& e) {
        // A sketch that cannot be had leaves DuckDB's estimate in place; the statement goes on.
        ndv_answers[request.id] = std::nullopt;
        why = dd::ErrorData(e).Message();
      }
      if (!ndv_answers[request.id]) {
        ndv_notes += why.rfind("being sketched", 0) == 0
                         ? "estimate: " + request.table + "." + request.column + " " + why + "\n"
                         : "estimate: no sketch of " + request.table + "." + request.column + ": " + why.substr(0, why.find('\n')) + "\n";
      }
      sketched = true;
    }
    for (const auto& request : std::vector<FilteredRequest>(filtered_wanted)) {
      if (filtered_answers.count(request.id)) continue;
      std::string note;
      try {
        filtered_answers[request.id] = FetchFiltered(context, client, request, &note);
      } catch (const std::exception& e) {
        // A side that cannot be read leaves DuckDB's estimate in place; the statement goes on.
        filtered_answers[request.id] = nullptr;
        const std::string why = dd::ErrorData(e).Message();
        note = "estimate: filtered " + request.table + " not read at plan time: " + why.substr(0, why.find('\n')) + "\n";
      }
      ndv_notes += note;
      sketched = true;
    }
    if (bounds_wanted.empty()) {
      if (sketched && lakes_to_pin.empty() && tables_to_pin.empty()) pass();
      return;
    }
    const auto wanted = bounds_wanted;
    std::map<std::vector<std::string>, std::vector<const BoundsRequest*>> parquet;
    for (const auto& request : wanted) {
      if (!bounds.emplace(request.id, std::nullopt).second) continue;
      if (request.lake.empty()) {
        std::vector<std::string> paths;
        for (const auto& file : request.files) paths.push_back(file.path);
        parquet[std::move(paths)].push_back(&request);
        continue;
      }
      // A lake's bounds are in its catalog's own tables, which are the server's to read, not
      // the caller's. What comes back is safe to show the caller: a bound of a key the
      // caller's checked statement reads (a join key: SELECT on it was required), of a table
      // no row or masking policy applies to for them (the planning stops before this
      // otherwise), so a value of a row they may read at this snapshot or an earlier one.
      authz::RbacSessionState::BypassScope own(client);
      bounds[request.id] = FetchLakeBounds(context, request);
    }
    for (const auto& [paths, requests] : parquet) {
      if (requests.size() > 1) {
        bounds_notes += "one sample of " + std::to_string(paths.size()) + " Parquet footers requested for " +
                        std::to_string(requests.size()) + " join columns\n";
      }
      FetchParquetBounds(context, paths, requests, bounds);
    }
    // A lake still to pin is planned again anyway.
    if (lakes_to_pin.empty() && tables_to_pin.empty()) pass();
  };
  // Planned once, and again with the lakes' snapshots when it reads any.
  auto planned = [&](bool passed = false) -> bool {
    attempt(passed);
    // A round for what the last plan read on the nodes unpinned: the plan with a table pinned
    // may be the first to share out another.
    for (int round = 0; !lakes_to_pin.empty() || !tables_to_pin.empty(); ++round) {
      if (round == 4) {
        out.reason = "a lake's snapshot could not be pinned";
        return false;
      }
      for (const auto& name : std::set<std::string>(tables_to_pin)) {
        // The snapshot the first pass read the table at: the one its snapshot-log says was
        // the table's when that pass's transaction started, which is not always the catalog's
        // current one (a commit since) nor the newest (a rollback leaves that behind). With
        // it, whether the table's columns are still that snapshot's: a read AT the snapshot
        // gives the snapshot's own columns, so a table whose columns were changed since is not
        // read that way. The server's own questions, as the lake's below: of a table the
        // caller's checked plan reads, and nothing of what is in its rows. Only the metadata
        // of the catalog's answer is asked for, never the storage credentials beside it.
        const std::string shown = dd::StringUtil::Replace(name, "\"", "");
        std::optional<IcebergSnapshotAt> at;
        std::string columns;
        try {
          authz::RbacSessionState::BypassScope own(client);
          at = IcebergSnapshotAtTime(
              chargewire_duckdb::QueryText(
                  context.connection,
                  "SELECT metadata::JSON::VARCHAR FROM iceberg_load_table_response(" + Literal(name) + ")"),
              planned_at_ms);
          if (!at) {
            out.reason = "Iceberg table " + shown + " has no snapshot to pin for the nodes";
            return false;
          }
          if (at->schema_id >= 0 && at->current_schema_id >= 0 && at->schema_id != at->current_schema_id) {
            out.reason = "the columns of Iceberg table " + shown +
                         " were changed after its current snapshot was written, and the nodes would read them as the "
                         "snapshot has them";
            return false;
          }
          columns = chargewire_duckdb::QueryText(
              context.connection, "SELECT typeof(any_value(__hc_row)) FROM " + name + " AS __hc_row AT (VERSION => " +
                                      std::to_string(at->snapshot_id) + ") WHERE false");
        } catch (const std::exception&) {
          // What the catalog answered stays with the server. The statement runs on one node, which reads the table
          // itself.
          out.reason = "the catalog did not say which snapshot Iceberg table " + shown +
                       " is at, so the nodes cannot be given one to read";
          return false;
        }
        snapshots[IcebergKey(name)] = std::to_string(at->snapshot_id);
        snapshots[IcebergColumnsKey(name)] = columns;
      }
      for (const auto& lake : std::set<std::string>(lakes_to_pin)) {
        // The server's own question, not the caller's (who may hold no EXECUTE on the lake's
        // functions): the snapshot of a lake whose table the caller's checked plan reads.
        std::string snapshot;
        {
          authz::RbacSessionState::BypassScope own(client);
          snapshot = chargewire_duckdb::QueryText(context.connection,
                                                  "SELECT id::VARCHAR FROM ducklake_current_snapshot(" + Literal(lake) + ")");
        }
        if (snapshot.empty() || snapshot.find_first_not_of("0123456789") != std::string::npos) {
          out.reason = "the lake has no snapshot to pin";
          return false;
        }
        snapshots[LakeKey(lake)] = snapshot;
      }
      attempt(false);
    }
    if (!tables_changed.empty()) {
      out.reason = "the columns of Iceberg table " + *tables_changed.begin() +
                   " are not those of its snapshot the nodes would read (they were changed after it was written)";
      return false;
    }
    return true;
  };
  // Planned again the other way, with the answers the planning above was given: one pass, unless
  // the pass asks for an answer that planning did not need.
  auto planned_again = [&]() -> bool {
    pass();
    const bool asks =
        !lakes_to_pin.empty() || !tables_to_pin.empty() ||
        std::any_of(row_groups_wanted.begin(), row_groups_wanted.end(),
                    [&](const auto& r) { return !row_groups.count(r.id); }) ||
        std::any_of(column_bytes_wanted.begin(), column_bytes_wanted.end(),
                    [&](const auto& r) { return !column_bytes.count(r.sql); }) ||
        std::any_of(ndv_wanted.begin(), ndv_wanted.end(),
                    [&](const auto& r) {
                      return !ndv_answers.count(r.id) && (r.lake.empty() || snapshots.count(LakeKey(r.lake)));
                    }) ||
        std::any_of(filtered_wanted.begin(), filtered_wanted.end(),
                    [&](const auto& r) { return !filtered_answers.count(r.id); }) ||
        std::any_of(bounds_wanted.begin(), bounds_wanted.end(), [&](const auto& r) { return !bounds.count(r.id); });
    return asks ? planned(true) : true;
  };
  try {
    if (!planned()) return out;
    if (!ctes.empty() && stages.cost < kCteCopiesWorthSeconds) {
      char estimate[128];
      std::snprintf(estimate, sizeof(estimate), "estimated at %.2f s, under the %.2f s that planning a copy of its plan for each is worth",
                    stages.cost, kCteCopiesWorthSeconds);
      for (const auto& cte : ctes) {
        cte_notes += "CTE " + cte.name + ": worked out once for its " + std::to_string(cte.readers) + " readers (" + estimate + ")\n";
      }
    } else if (!ctes.empty()) {
      const double once = stages.cost;
      // The plan with the CTE worked out once, as it was planned: what the planning made of it is
      // kept, and is what stands unless the copies' plan costs less. Only a plan that does has its
      // stages written (cost_to_beat), so the copies cost little more than their estimate otherwise.
      // (What a pass declared for binding its stages, exchanges and runtime filters, binds nothing
      // after the planning; the filters' ids stay in out.declared, to be let go of with the rest.)
      struct OncePlanned {
        plan::StagePlan stages;
        std::vector<std::string> names;
        double scan_rows;
        int64_t files, bytes;
        std::string source, range_notes;
        std::string ndv_notes;
        std::set<std::string> asked_node_tables;
      } once_planned{stages, names, scan_rows, files, bytes, source, range_notes, ndv_notes, asked_node_tables};
      std::vector<plan::CopiedCte> copied;
      double copies = 0;
      local_cte = stages.stages.size() == 1;
      cte_copies = true;
      cost_to_beat = once;
      try {
        if (planned_again()) {
          copied = ctes;
          copies = stages.cost;
        }
      } catch (const std::exception&) {
        // The copies do not plan: the statement keeps the plan it had, which did.
      }
      cte_copies = false;
      cost_to_beat = std::numeric_limits<double>::infinity();
      const bool kept = !copied.empty() && !stages.unwritten && copies < once;
      if (!kept) {
        out.reason.clear();
        lakes_to_pin.clear();
        stages = std::move(once_planned.stages);
        names = std::move(once_planned.names);
        scan_rows = once_planned.scan_rows;
        files = once_planned.files;
        bytes = once_planned.bytes;
        source = std::move(once_planned.source);
        range_notes = std::move(once_planned.range_notes);
        ndv_notes = std::move(once_planned.ndv_notes);
        asked_node_tables = std::move(once_planned.asked_node_tables);
      }
      char estimates[96];
      std::snprintf(estimates, sizeof(estimates), "estimated at %.2f s, against %.2f s", kept ? copies : once, kept ? once : copies);
      for (const auto& cte : copied) {
        const std::string readers = std::to_string(cte.readers) + " readers";
        cte_notes += "CTE " + cte.name + ": " +
                     (kept ? "each of its " + readers + " has a copy of its plan (" + estimates + " with the CTE worked out once)"
                           : "worked out once for its " + readers + " (" + estimates + " with a copy of its plan for each)") +
                     "\n";
      }
    }
  } catch (const plan::NotPlaced& e) {
    out.reason = e.what();
    return out;
  } catch (const std::exception& e) {
    // Refused as the caller: the very refusal one node gives, never a reason of the planner's
    // (which, under force, would replace it with another error).
    if (const dd::ErrorData error(e); error.Type() == dd::ExceptionType::PERMISSION) {
      throw chargewire::Error(chargewire::ErrorCode::kPermissionDenied, error.Message(), "42501");
    }
    // It calls a function of this server that answers where it is asked: not bound here.
    if (const std::string refused = PlanningBind::Refused(); !refused.empty()) {
      out.reason = refused;
      return out;
    }
    // The statement itself does not plan: running it gives the caller the error.
    out.reason = dd::ErrorData(e).Message();
    return out;
  }
  // Said of a plan for one node too: that choice was made from the same estimates.
  for (std::size_t at = ndv_notes.find(" being sketched in the background ("); at != std::string::npos;
       at = ndv_notes.find(" being sketched in the background (", at + 1)) {
    ++out.sketching;
  }
  if (stages.stages.size() < 2) {
    out.reason = force && context.one_node_margin <= 0 ? "nothing in it can be shared out over the nodes" : "one node is the cheaper plan";
    for (const std::string& note : stages.estimates) {
      if (note.rfind("one node: estimated at", 0) == 0) out.reason = note;  // kept on one node by the margin
    }
    if (force && !asked_node_tables.empty()) {
      out.reason +=
          " (an Iceberg table read AT a TIMESTAMP is read by the node that is asked: " +
          dd::StringUtil::Join(std::vector<std::string>(asked_node_tables.begin(), asked_node_tables.end()), ", ") +
          ")";
    }
    if (!stages.held_back.empty()) out.reason = stages.held_back;
    return out;
  }
  out.eligible = true;
  out.snapshots = snapshots;
  out.scan_rows = scan_rows;
  out.source = source;
  out.files = files;
  out.source_bytes = bytes;
  out.nodes = context.nodes;
  out.placement = stages.Explain();
  // A stage can read several scans with identical cuts, or choose key ranges over
  // whole files. Report its actual boundaries rather than matching text in its SQL.
  for (const auto& stage : stages.stages) {
    for (const auto& share : stage.shares) {
      const bool rows = !share.row_note.empty();
      out.by_rows |= rows;
      out.placement += share.row_note;
      out.placement +=
          "scan " + share.source + " (stage " + std::to_string(stage.id) + ")" + (rows ? " row groups: " : " files: ");
      for (size_t i = 0; i < share.counts.size(); ++i) {
        out.placement += (i ? ", " : "") + context.nodes.at(i) + "=" + std::to_string(share.counts[i]);
      }
      out.placement += "\n";
    }
  }
  for (const auto& table : asked_node_tables)
    out.placement += table + ": an Iceberg table read AT a TIMESTAMP, by the asking node\n";
  for (const auto& [name, note] : iceberg_notes) out.placement += note;
  out.placement += cte_notes + bounds_notes + range_notes + file_listings.sketch_notes + ndv_notes;
  for (const auto& stage : stages.stages) {
    if (!stage.filter) {
      out.fragment_sql = stage.task_sql[0];
      break;
    }
  }
  out.merge_sql = stages.stages.back().task_sql[0];
  if (stages.rows_stage >= 0) {
    out.rows_fragment_sql = stages.stages.at(static_cast<size_t>(stages.rows_stage)).task_sql[0];
    out.result_names = names;
  }
  // Every stage that runs on the nodes, as the SQL Monitor shows it.
  for (const auto& stage : stages.stages) {
    // The result stage is the statement itself; a stage of the asking node alone shows only
    // when RunStages runs it before the result: a runtime filter's build, or rows it sends
    // to the nodes.
    const bool feeds = stage.output == plan::Output::kHash || stage.output == plan::Output::kBroadcast;
    if (!stage.on_workers && !stage.filter && !feeds) continue;
    DistributedPlan::StageLabel label;
    label.on_nodes = stage.on_workers;
    label.what = stage.what;
    label.kind = stage.filter ? "runtime filter" : stage.output == plan::Output::kGather ? "gather" : "exchange";
    label.rows = stage.rows > 0 ? stage.rows : -1;
    for (int filter : stage.filters) label.filters.push_back(RuntimeFilterId(context, filter));
    out.stage_labels[stage.filter ? RuntimeFilterId(context, stage.id) : NodeStageId(context, stage.id)] = std::move(label);
  }
  // The exchanges between the nodes: every stage that reads or feeds one.
  const auto moves = [](const plan::Stage& stage) {
    return stage.output == plan::Output::kHash || stage.output == plan::Output::kBroadcast;
  };
  // Count consumers of gathers, including gathered stages with no push exchange.
  // Each keyed, non-exchange gather can retry lost shares on the asking node.
  // Count those replacements before any fragment starts, even for a late stream retry.
  const int peers = static_cast<int>(context.nodes.size()) - 1;
  std::map<int, int> gathers;
  for (const auto& stage : stages.stages) {
    for (int input : stage.inputs) {
      if (stages.stages.at(static_cast<size_t>(input)).output == plan::Output::kGather) ++gathers[input];
    }
  }
  out.replaceable_gathers_only = true;
  out.merges_partial_aggregate = stages.stages.size() == 2 && stages.stages.front().partial_aggregate &&
                                 stages.stages.front().output == plan::Output::kGather &&
                                 !stages.stages.back().on_workers;
  for (const auto& stage : stages.stages) {
    int sessions = 0;
    if (moves(stage) || (stage.on_workers && stage.filter)) sessions = 1;
    else if (stage.on_workers && stage.output == plan::Output::kGather) sessions = std::max(1, gathers[stage.id]);
    if (stage.on_workers) {
      for (const auto& node : context.nodes) out.part_slots[node] += sessions;
      // Each probe can read its materialized filter from the coordinator on a separate
      // session. The coordinator's own task reads it in-process.
      out.part_slots[context.node] += sessions * peers * static_cast<int>(stage.filters.size());
      if (stage.output == plan::Output::kGather &&
          std::none_of(stage.inputs.begin(), stage.inputs.end(), [&](int id) { return moves(stages.stages.at(id)); }) &&
          dd::StringUtil::Lower(stage.task_sql[0]).find("hardcharger_cluster_node()") != std::string::npos) {
        out.replacement_slots[context.node] += sessions * peers;
        out.replacement_slots_per_peer += sessions;
      } else if (sessions) {
        out.replaceable_gathers_only = false;
      }
    } else {
      out.part_slots[context.node] += sessions;
    }
  }
  const auto exchange_of = [&](const plan::Stage& producer) {
    PlanExchange exchange;
    exchange.number = static_cast<uint32_t>(producer.id);
    exchange.broadcast = producer.output == plan::Output::kBroadcast;
    exchange.from_nodes = producer.on_workers;
    for (int key = 0; key < producer.key_columns; ++key) {
      exchange.keys.push_back(producer.types.size() - static_cast<size_t>(producer.key_columns) + static_cast<size_t>(key));
    }
    for (const auto& type : producer.types) exchange.types.push_back(exchange::TypeToWire(type));
    exchange.names = producer.names;
    exchange.filter_bytes = static_cast<uint64_t>(producer.sink_filter_bytes);
    return exchange;
  };
  for (const auto& stage : stages.stages) {
    PlanStage described;
    described.id = stage.id;
    described.on_nodes = stage.on_workers;
    for (int input : stage.inputs) {
      const auto& producer = stages.stages.at(static_cast<size_t>(input));
      if (moves(producer)) described.in.push_back(exchange_of(producer));
    }
    if (moves(stage)) described.out = exchange_of(stage);
    if (described.in.empty() && !described.out) continue;
    out.exchange_statement = context.exchange_statement;
    if (!described.out) out.gathered_exchange_readers[stage.id] = stage.filter ? RuntimeFilterId(context, stage.id) : NodeStageId(context, stage.id);
    out.exchange_stages.push_back(std::move(described));
  }
  if (auto reader = out.gathered_exchange_readers.find(stages.rows_stage); reader != out.gathered_exchange_readers.end()) {
    out.rows_exchange_reader = reader->second;
  }
  // What runs before the result, in an order it can: the runtime filters (each built on the
  // nodes, or here, and merged here into one row kept under its id before the statement that
  // reads the stages they filter), and the stages that feed an exchange (started at their
  // place, running beside what follows).
  for (const auto& stage : stages.stages) {
    if (moves(stage)) {
      DistributedStage feed;
      feed.id = NodeStageId(context, stage.id);
      feed.what = stage.what;
      feed.feed = true;
      feed.plan_stage = stage.id;
      feed.on_nodes = stage.on_workers;
      feed.distributed = stage.on_workers;
      feed.nodes = context.nodes;
      // The statement that feeds the exchange is known on the nodes by this alias in its text.
      feed.fragment_sql = feed.sql =
          "SELECT * FROM (" + stage.task_sql[0] + ") AS " +
          exchange::FeedMarker(exchange::ExchangeKey{context.exchange_statement, static_cast<uint32_t>(stage.id)});
      for (int filter : stage.filters) {
        const auto& build = stages.stages.at(static_cast<size_t>(filter));
        if (build.sink_filter_bytes <= 0) continue;
        feed.sink_filters.push_back({filter, RuntimeFilterId(context, filter),
                                     exchange::SinkFilterId(exchange::ExchangeKey{context.exchange_statement, static_cast<uint32_t>(filter)})});
      }
      out.stages.push_back(std::move(feed));
      continue;
    }
    if (!stage.filter) continue;
    DistributedStage filter;
    filter.id = RuntimeFilterId(context, stage.id);
    filter.what = stage.what;
    filter.nodes = context.nodes;
    filter.distributed = stage.on_workers;
    filter.fragment_sql = stage.task_sql[0];
    if (stage.on_workers) {
      const std::string tag = "$hcf" + tag_suffix + std::to_string(stage.id) + "$";
      filter.sql = RuntimeFilterMergeSql("SELECT * FROM hardcharger_cluster_fragments(" + tag + stage.task_sql[0] + tag + ", " +
                                         Literal(nodes) + ", " + Literal(filter.id) + ", NULL, '" +
                                         std::to_string(context.nodes.size()) + "')");
    } else {
      filter.sql = RuntimeFilterMergeSql(stage.task_sql[0]);
    }
    if (std::find(out.declared.begin(), out.declared.end(), filter.id) == out.declared.end()) out.declared.push_back(filter.id);
    out.stages.push_back(std::move(filter));
  }
  // A statement whose rows are one stage's rows, with nothing to run before it: a client that
  // reads partitions where the servers hold them takes each node's share from that node, under
  // the statement's names (Session::RunPassThrough).
  if (stages.rows_stage < 0) {
    out.pass_through_reason = "the asking node finishes the result";
  } else if (stages.stages.size() != 2) {
    out.pass_through_reason = "the statement has stages that run before the result";
  } else {
    std::string named;
    for (size_t c = 0; c < names.size(); ++c) {
      named += (c ? ", c" : "c") + std::to_string(c) + " AS \"" + dd::StringUtil::Replace(names[c], "\"", "\"\"") + "\"";
    }
    out.pass_through = true;
    out.pass_through_sql = "SELECT " + named + " FROM (" + out.rows_fragment_sql + ") AS __hc_rows";
  }
  return out;
}

std::optional<ScanEstimate> PlanScanRows(const PlannerContext& context, std::string_view sql) {
  auto& client = *dd::capiv2::Convert(context.connection)->context;
  std::optional<ScanEstimate> rows;
  try {
    PlanningBind bind;
    plan::InTransaction(client, [&] {
      auto optimized = plan::Optimize(client, std::string(sql));
      if (auto kept = ScanRows(*optimized.root)) rows = ScanEstimate{*kept, std::max(*kept, ReadRows(client, *optimized.root))};
    });
  } catch (const std::exception&) {
    return std::nullopt;  // not a plan this planner reads: the race decides as before
  }
  return rows;
}

std::optional<std::string> WriteBoundary(const PlannerContext& context, std::string_view statement) {
  auto& client = *dd::capiv2::Convert(context.connection)->context;
  std::string boundary;
  try {
    PlanningBind bind;
    plan::InTransaction(client, [&] {
      dd::Parser parser(client);
      parser.ParseQuery(std::string(statement));
      if (parser.statements.size() != 1) throw plan::NotPlaced("not a single statement");
      authz::BeginDistributionCheck(client);
      // Bound, checked as the caller and optimized (the check records what it applied), never run.
      dd::Planner planner(client);
      planner.CreatePlan(std::move(parser.statements[0]));
      dd::Optimizer optimizer(*planner.binder, client);
      auto root = optimizer.Optimize(std::move(planner.plan));
      boundary = authz::DistributionBoundaryAfterPlanning(client);
    });
  } catch (const plan::NotPlaced& e) {
    return e.what();
  } catch (const std::exception& e) {
    // Refused as the caller: one node gives the refusal, worded as it words it.
    if (const dd::ErrorData error(e); error.Type() == dd::ExceptionType::PERMISSION) return std::nullopt;
    if (const auto* refused = dynamic_cast<const chargewire::Error*>(&e); refused && refused->code() == chargewire::ErrorCode::kPermissionDenied) {
      return std::nullopt;
    }
    if (const std::string refused = PlanningBind::Refused(); !refused.empty()) return refused;
    // The statement itself does not plan: running it on one node gives the caller the error.
    return "the statement does not plan: " + dd::ErrorData(e).Message();
  }
  return boundary;
}

std::string ServerQueryText(duckdb_v2_connection_handle connection, const std::string& sql) {
  auto& client = *dd::capiv2::Convert(connection)->context;
  authz::RbacSessionState::BypassScope own(client);
  return chargewire_duckdb::QueryText(connection, sql);
}

struct ServerRights::Scope {
  explicit Scope(dd::ClientContext& context) : bypass(context) {}
  authz::RbacSessionState::BypassScope bypass;
};

ServerRights::ServerRights(duckdb_v2_connection_handle connection)
    : scope_(std::make_unique<Scope>(*dd::capiv2::Convert(connection)->context)) {}

ServerRights::~ServerRights() = default;

void AllowClaimedWriteOn(duckdb_v2_connection_handle connection, const std::string& path, int64_t expires) {
  authz::AllowClaimedWrite(*dd::capiv2::Convert(connection)->context, path, expires);
}

}  // namespace hardcharger
