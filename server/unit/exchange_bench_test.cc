// Exchange microbenchmarks (single thread unless stated). Run with HC_XOPS_BENCH=1:
//   HC_XOPS_BENCH=1 hardcharger-unit-tests --gtest_filter='ExchangeBench.*'
// Optional: HC_XOPS_HITS_SQL=<ClickBench duckdb/create.sql> for the real hits schema.
#include <arrow/api.h>
#include <arrow/c/bridge.h>
#include <arrow/compute/api.h>
#include <arrow/io/memory.h>
#include <arrow/ipc/api.h>
#include <arrow/util/compression.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <regex>
#include <sstream>

#include "duckdb.hpp"
#include "duckdb/common/arrow/arrow_appender.hpp"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/arrow/arrow_wrapper.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "exchange.hpp"
#include "exchange_operators.hpp"

namespace dd = duckdb;
using namespace hardcharger::exchange;
using Clock = std::chrono::steady_clock;

namespace {

bool Enabled() { return std::getenv("HC_XOPS_BENCH") != nullptr; }
double Seconds(Clock::duration d) { return std::chrono::duration<double>(d).count(); }

void Sql(dd::Connection& con, const std::string& sql) {
  auto r = con.Query(sql);
  if (r->HasError()) throw std::runtime_error(r->GetError());
}

std::vector<std::unique_ptr<dd::DataChunk>> Fetch(dd::Connection& con, const std::string& sql) {
  auto r = con.Query(sql);
  if (r->HasError()) throw std::runtime_error(r->GetError());
  std::vector<std::unique_ptr<dd::DataChunk>> chunks;
  while (auto c = r->Fetch()) chunks.push_back(std::move(c));
  return chunks;
}

const char* kLineitem =
    "CREATE TABLE lineitem AS SELECT i // 4 AS l_orderkey, (hash(i) % 200000)::BIGINT AS l_partkey, "
    "(hash(i + 1) % 10000)::BIGINT AS l_suppkey, (i % 7 + 1)::INTEGER AS l_linenumber, "
    "((hash(i + 2) % 5000) / 100.0)::DECIMAL(15,2) AS l_quantity, ((hash(i + 3) % 10000000) / 100.0)::DECIMAL(15,2) AS l_extendedprice, "
    "((hash(i + 4) % 11) / 100.0)::DECIMAL(15,2) AS l_discount, ((hash(i + 5) % 9) / 100.0)::DECIMAL(15,2) AS l_tax, "
    "['A','N','R'][i % 3 + 1] AS l_returnflag, ['F','O'][i % 2 + 1] AS l_linestatus, "
    "DATE '1992-01-01' + (hash(i + 6) % 2500)::INTEGER AS l_shipdate, DATE '1992-01-01' + (hash(i + 7) % 2500)::INTEGER AS l_commitdate, "
    "DATE '1992-01-01' + (hash(i + 8) % 2500)::INTEGER AS l_receiptdate, "
    "['DELIVER IN PERSON','COLLECT COD','NONE','TAKE BACK RETURN'][i % 4 + 1] AS l_shipinstruct, "
    "['AIR','MAIL','SHIP','TRUCK','RAIL','REG AIR','FOB'][i % 7 + 1] AS l_shipmode, "
    "substr(md5(i::VARCHAR) || md5((i + 1)::VARCHAR), 1, (10 + hash(i + 9) % 33)::INTEGER) AS l_comment "
    "FROM range(6001215) t(i)";

// hits with its real schema (ClickBench duckdb/create.sql when given), 1M generated rows.
void CreateHits(dd::Connection& con) {
  std::string ddl;
  if (auto path = std::getenv("HC_XOPS_HITS_SQL")) {
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    ddl = std::regex_replace(ss.str(), std::regex(",\\s*PRIMARY KEY[^)]*\\)"), "");
  } else {
    GTEST_SKIP() << "HC_XOPS_HITS_SQL not set";
  }
  Sql(con, ddl);
  auto cols = Fetch(con, "SELECT column_name, data_type FROM information_schema.columns WHERE table_name = 'hits' ORDER BY ordinal_position");
  std::string select;
  int k = 0;
  for (auto& c : cols) {
    for (dd::idx_t r = 0; r < c->size(); ++r, ++k) {
      auto name = c->GetValue(0, r).ToString();
      auto type = c->GetValue(1, r).ToString();
      auto h = "hash(i, " + std::to_string(k) + ")";
      std::string e;
      if (type == "VARCHAR") {
        if (name == "URL" || name == "Referer" || name == "OriginalURL")
          e = "'https://' || substr(md5(" + h + "::VARCHAR), 1, 12) || '.example/' || md5((i // 7)::VARCHAR) || '?id=' || (" + h + " % 100000)";
        else if (name == "Title")
          e = "md5((i // 3)::VARCHAR) || ' ' || substr(md5(" + h + "::VARCHAR), 1, (" + h + " % 24)::INTEGER)";
        else
          e = "CASE WHEN " + h + " % 4 = 0 THEN substr(md5(" + h + "::VARCHAR), 1, (" + h + " % 12)::INTEGER) ELSE '' END";
      } else if (type == "BIGINT") {
        e = "(" + h + " >> 1)::BIGINT";
      } else if (type == "INTEGER") {
        e = "(" + h + " % 1000000)::INTEGER";
      } else if (type == "SMALLINT") {
        e = "(" + h + " % 100)::SMALLINT";
      } else if (type.rfind("TIMESTAMP", 0) == 0) {
        e = "TIMESTAMP '2013-07-01' + to_seconds((" + h + " % 2678400)::BIGINT)";
      } else if (type == "DATE") {
        e = "DATE '2013-07-01' + (" + h + " % 31)::INTEGER";
      } else {
        e = "NULL";
      }
      select += (select.empty() ? "" : ", ") + e;
    }
  }
  Sql(con, "INSERT INTO hits SELECT " + select + " FROM range(1000000) t(i)");
}

struct Result {
  std::string format;
  uint64_t rows = 0, wire = 0;
  double encode = 0, store = 0, decode = 0;
};

// (b) DuckDB native: DataChunk::Serialize (BinarySerializer) into ~1 MiB frames, store/load through the buffer
// pool, deserialize to DataChunks. `codec` compresses each frame as a whole (Arrow's codec, for comparison).
Result Native(dd::DatabaseInstance& db, const std::vector<std::unique_ptr<dd::DataChunk>>& chunks,
              arrow::Compression::type codec) {
  Result r;
  r.format = std::string("native") + (codec == arrow::Compression::UNCOMPRESSED ? "" : "+" + arrow::util::Codec::GetCodecAsString(codec));
  std::unique_ptr<arrow::util::Codec> c;
  if (codec != arrow::Compression::UNCOMPRESSED) c = arrow::util::Codec::Create(codec).ValueOrDie();
  std::vector<std::pair<std::string, uint64_t>> frames;  // bytes, uncompressed size
  auto t0 = Clock::now();
  dd::MemoryStream stream(2 << 20);
  auto cut = [&] {
    std::string raw(reinterpret_cast<const char*>(stream.GetData()), stream.GetPosition());
    if (c) {
      std::string out(c->MaxCompressedLen(raw.size(), reinterpret_cast<const uint8_t*>(raw.data())), '\0');
      auto n = c->Compress(raw.size(), reinterpret_cast<const uint8_t*>(raw.data()), out.size(), reinterpret_cast<uint8_t*>(out.data())).ValueOrDie();
      out.resize(n);
      frames.emplace_back(std::move(out), raw.size());
    } else {
      frames.emplace_back(std::move(raw), raw.size());
    }
    stream.Rewind();
  };
  for (auto& chunk : chunks) {
    AppendChunk(stream, *chunk);
    r.rows += chunk->size();
    if (stream.GetPosition() >= (1u << 20)) cut();
  }
  if (stream.GetPosition() > 0) cut();
  r.encode = Seconds(Clock::now() - t0);
  for (auto& f : frames) r.wire += f.first.size();
  auto& manager = dd::BufferManager::GetBufferManager(db);
  t0 = Clock::now();
  std::vector<std::unique_ptr<StoredBytes>> stored;
  for (auto& f : frames) stored.push_back(std::make_unique<StoredBytes>(&manager, f.first));
  std::vector<StoredBytes::View> views;
  for (auto& s : stored) views.push_back(s->Load());
  r.store = Seconds(Clock::now() - t0);
  t0 = Clock::now();
  uint64_t rows = 0;
  auto& allocator = dd::Allocator::DefaultAllocator();
  std::string raw;
  for (size_t i = 0; i < views.size(); ++i) {
    const uint8_t* data = views[i].data;
    uint64_t size = views[i].size;
    if (c) {
      raw.resize(frames[i].second);
      c->Decompress(size, data, raw.size(), reinterpret_cast<uint8_t*>(raw.data())).ValueOrDie();
      data = reinterpret_cast<const uint8_t*>(raw.data());
      size = raw.size();
    }
    ForEachChunk(data, size, allocator, [&](dd::DataChunk& chunk) { rows += chunk.size(); });
  }
  r.decode = Seconds(Clock::now() - t0);
  EXPECT_EQ(rows, r.rows);
  return r;
}

// (a) Arrow IPC as today: DataChunks -> Arrow arrays (ArrowAppender, 16 chunks = 32768 rows per batch) -> IPC
// messages (optionally compressed buffers), store/load through the buffer pool, IPC read -> DataChunks
// (ArrowToDuckDBConversion, as the v2 importer does).
Result Arrow(dd::ClientContext& context, const std::vector<std::unique_ptr<dd::DataChunk>>& chunks,
             arrow::Compression::type codec) {
  Result r;
  r.format = std::string("arrow-ipc") + (codec == arrow::Compression::UNCOMPRESSED ? "" : "+" + arrow::util::Codec::GetCodecAsString(codec));
  auto types = chunks[0]->GetTypes();
  dd::vector<dd::string> names;
  for (size_t i = 0; i < types.size(); ++i) names.push_back("c" + std::to_string(i));
  auto props = context.GetClientProperties();
  ArrowSchema c_schema;
  dd::ArrowConverter::ToArrowSchema(&c_schema, types, names, props);
  auto schema = arrow::ImportSchema(&c_schema).ValueOrDie();
  auto options = arrow::ipc::IpcWriteOptions::Defaults();
  options.use_threads = false;  // per-thread numbers: no compression thread pool
  if (codec != arrow::Compression::UNCOMPRESSED) options.codec = arrow::util::Codec::Create(codec).ValueOrDie();
  std::vector<std::shared_ptr<arrow::Buffer>> messages;
  auto t0 = Clock::now();
  for (size_t at = 0; at < chunks.size(); at += 16) {
    dd::ArrowAppender appender(types, 16 * STANDARD_VECTOR_SIZE, props, {});
    for (size_t i = at; i < std::min(chunks.size(), at + 16); ++i) {
      appender.Append(*chunks[i], 0, chunks[i]->size(), chunks[i]->size());
      r.rows += chunks[i]->size();
    }
    ArrowArray array = appender.Finalize();
    auto batch = arrow::ImportRecordBatch(&array, schema).ValueOrDie();
    messages.push_back(arrow::ipc::SerializeRecordBatch(*batch, options).ValueOrDie());
  }
  r.encode = Seconds(Clock::now() - t0);
  for (auto& m : messages) r.wire += m->size();
  auto& manager = dd::BufferManager::GetBufferManager(*context.db);
  t0 = Clock::now();
  std::vector<std::unique_ptr<StoredBytes>> stored;
  for (auto& m : messages) stored.push_back(std::make_unique<StoredBytes>(&manager, m->ToString()));
  std::vector<StoredBytes::View> views;
  for (auto& s : stored) views.push_back(s->Load());
  r.store = Seconds(Clock::now() - t0);

  dd::ArrowTableSchema table;
  ArrowSchema export_schema;
  (void)arrow::ExportSchema(*schema, &export_schema);
  dd::ArrowTableFunction::PopulateArrowTableSchema(context, table, export_schema);
  auto& arrow_types = table.GetColumns();
  auto read_options = arrow::ipc::IpcReadOptions::Defaults();
  read_options.use_threads = false;
  t0 = Clock::now();
  uint64_t rows = 0;
  for (auto& v : views) {
    auto buffer = std::make_shared<arrow::Buffer>(v.data, v.size);
    arrow::io::BufferReader reader(buffer);
    arrow::ipc::DictionaryMemo memo;
    auto batch = arrow::ipc::ReadRecordBatch(schema, &memo, read_options, &reader).ValueOrDie();
    auto owner = dd::make_shared_ptr<dd::ArrowArrayWrapper>();
    (void)arrow::ExportRecordBatch(*batch, &owner->arrow_array);
    auto& array = owner->arrow_array;
    for (int64_t from = 0; from < array.length; from += STANDARD_VECTOR_SIZE) {
      const auto n = std::min<int64_t>(STANDARD_VECTOR_SIZE, array.length - from);
      dd::DataChunk chunk;
      chunk.Initialize(dd::Allocator::DefaultAllocator(), types, n);
      chunk.SetChildCardinality(n);
      for (dd::idx_t i = 0; i < types.size(); ++i) {
        dd::ArrowArrayScanState state(context);
        state.owned_data = owner;
        auto& child = *array.children[i];
        dd::ArrowToDuckDBConversion::SetValidityMask(chunk.data[i], child, from, n, array.offset, -1);
        dd::ArrowToDuckDBConversion::ColumnArrowToDuckDB(chunk.data[i], child, from, state, n, *arrow_types.at(i));
      }
      chunk.SetCardinality(n);
      rows += n;
    }
  }
  r.decode = Seconds(Clock::now() - t0);
  EXPECT_EQ(rows, r.rows);
  return r;
}

void Report(const std::string& data, uint64_t base_bytes, const Result& r) {
  auto rate = [&](double s) { return std::to_string(int64_t(r.rows / s / 1e6 * 10) / 10.0).substr(0, 5) + " M rows/s, " +
                                     std::to_string(int64_t(base_bytes / s / 1e6)) + " MB/s"; };
  const double trip = r.encode + r.store + r.decode;
  std::printf("| %-8s | %-16s | %8.1f MB | %-30s | %-30s | %-30s | %-30s |\n", data.c_str(), r.format.c_str(), r.wire / 1e6,
              rate(r.encode).c_str(), rate(r.decode).c_str(), rate(r.store).c_str(), rate(trip).c_str());
}

void Compare(const std::string& data, dd::DuckDB& db, dd::Connection& con, const std::string& table) {
  auto chunks = Fetch(con, "SELECT * FROM " + table);
  auto& context = *con.context;
  std::printf("| data | format | wire | encode (per thread) | decode | store+load (pool) | round trip |\n|---|---|---|---|---|---|---|\n");
  uint64_t base = 0;
  for (auto codec : {arrow::Compression::UNCOMPRESSED, arrow::Compression::LZ4_FRAME, arrow::Compression::ZSTD}) {
    if (codec != arrow::Compression::UNCOMPRESSED && !arrow::util::Codec::IsAvailable(codec)) continue;
    auto n = Native(*db.instance, chunks, codec);
    if (base == 0) base = n.wire;  // MB/s are measured against the uncompressed native size for every row
    Report(data, base, n);
    Report(data, base, Arrow(context, chunks, codec));
  }
}

}  // namespace

TEST(ExchangeBench, PayloadEncodings) {
  if (!Enabled()) GTEST_SKIP() << "set HC_XOPS_BENCH=1";
  dd::DBConfig config;
  config.SetOptionByName("threads", dd::Value::BIGINT(4));
  dd::DuckDB db(nullptr, &config);
  dd::Connection con(db);
  Sql(con, kLineitem);
  Compare("lineitem", db, con, "lineitem");
  CreateHits(con);
  Compare("hits", db, con, "hits");
}

// The sink (hash + scatter + serialize + land, self-owned partitions) against today's single-thread split
// (sql_functions.cc ClusterKeepTable: per batch, per partition a scan of every row's __hc_part and an Arrow Take).
TEST(ExchangeBench, SinkAgainstTheSingleThreadSplit) {
  if (!Enabled()) GTEST_SKIP() << "set HC_XOPS_BENCH=1";
  constexpr uint32_t kPartitions = 16;
  for (int threads : {1, 4}) {
    LoopbackNetwork net(1);
    dd::DBConfig config;
    config.SetOptionByName("threads", dd::Value::BIGINT(threads));
    dd::DuckDB db(nullptr, &config);
    ExchangeNode node(net.transport(0), &dd::BufferManager::GetBufferManager(*db.instance));
    net.Attach(0, &node);
    AttachExchange(*db.instance, &node);
    dd::Connection con(db);
    Sql(con, kLineitem);
    ExchangeSpec spec;
    spec.key = {"bench" + std::to_string(threads), 1};
    spec.partitions = kPartitions;
    spec.owners = ExchangeSpec::ModuloOwners(kPartitions, 1);
    spec.senders = {0};
    node.OpenInbound(spec);
    RegisterSink(*db.instance, SinkSpec{spec, {0}});
    auto t0 = Clock::now();
    AuthorizeExchangeStage(*con.context, spec.key.statement);
    Sql(con, "SET hardcharger_exchange_sink = '" + spec.key.ToString() + "'");
    Sql(con, "SET hardcharger_exchange_sink = '" + spec.key.ToString() + "'");
    t0 = Clock::now();
    Sql(con, "SELECT * FROM lineitem");
    const double sink = Seconds(Clock::now() - t0);
    const auto rows = node.FindOutbound(spec.key)->rows_sent();
    EXPECT_EQ(rows, 6001215u);
    std::printf("sink, %d thread(s), %u partitions: %.2f s for %llu rows = %.1f M rows/s per thread (lineitem in memory, landing included)\n",
                threads, kPartitions, sink, (unsigned long long)rows, rows / sink / 1e6 / threads);
    DetachExchange(*db.instance);
  }
  // today's split on Arrow batches of 122,880 rows with a __hc_part column
  dd::DuckDB db(nullptr);
  dd::Connection con(db);
  Sql(con, kLineitem);
  auto chunks = Fetch(con, "SELECT *, hash(l_orderkey) AS __hc_part FROM lineitem");
  auto types = chunks[0]->GetTypes();
  dd::vector<dd::string> names;
  for (size_t i = 0; i < types.size(); ++i) names.push_back(i + 1 == types.size() ? "__hc_part" : "c" + std::to_string(i));
  auto props = con.context->GetClientProperties();
  ArrowSchema c_schema;
  dd::ArrowConverter::ToArrowSchema(&c_schema, types, names, props);
  auto schema = arrow::ImportSchema(&c_schema).ValueOrDie();
  std::vector<std::shared_ptr<arrow::RecordBatch>> batches;
  for (size_t at = 0; at < chunks.size(); at += 60) {
    dd::ArrowAppender appender(types, 60 * STANDARD_VECTOR_SIZE, props, {});
    for (size_t i = at; i < std::min(chunks.size(), at + 60); ++i) appender.Append(*chunks[i], 0, chunks[i]->size(), chunks[i]->size());
    ArrowArray array = appender.Finalize();
    batches.push_back(arrow::ImportRecordBatch(&array, schema).ValueOrDie());
  }
  const int64_t count = kPartitions;
  uint64_t kept = 0;
  auto t0 = Clock::now();
  for (auto& batch : batches) {
    const int part_index = batch->num_columns() - 1;
    const auto& parts = static_cast<const arrow::UInt64Array&>(*batch->column(part_index));
    std::vector<int32_t> part_of(batch->num_rows());
    std::vector<int64_t> sizes(count, 0);
    for (int64_t i = 0; i < batch->num_rows(); ++i) {
      part_of[i] = static_cast<int32_t>(parts.Value(i) % static_cast<uint64_t>(count));
      sizes[part_of[i]]++;
    }
    auto without = batch->RemoveColumn(part_index).ValueOrDie();
    for (int64_t j = 0; j < count; ++j) {
      if (sizes[j] == 0) continue;
      arrow::Int64Builder indexes;
      (void)indexes.Reserve(sizes[j]);
      for (int64_t i = 0; i < batch->num_rows(); ++i)
        if (part_of[i] == j) indexes.UnsafeAppend(i);
      std::shared_ptr<arrow::Int64Array> take;
      (void)indexes.Finish(&take);
      std::vector<std::shared_ptr<arrow::Array>> columns;
      for (const auto& column : without->columns()) columns.push_back(arrow::compute::Take(*column, *take).ValueOrDie());
      kept += take->length();
    }
  }
  const double split = Seconds(Clock::now() - t0);
  EXPECT_EQ(kept, 6001215u);
  std::printf("today's split, 1 thread, %u partitions (Arrow in, no fetch, no store): %.2f s = %.1f M rows/s\n",
              kPartitions, split, kept / split / 1e6);
}
