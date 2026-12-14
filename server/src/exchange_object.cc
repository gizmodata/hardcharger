#include "exchange_object.hpp"

#include <arrow/api.h>
#include <arrow/c/bridge.h>
#include <arrow/io/memory.h>
#include <arrow/ipc/api.h>
#include <boost/json.hpp>
#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

#include "duckdb.hpp"
#include "duckdb/common/arrow/arrow_appender.hpp"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/arrow/arrow_wrapper.hpp"
#include "duckdb/common/file_opener.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_file_opener.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "platform.hpp"

#ifdef _WIN32
// platform.hpp's Boost.Asio brings in <windows.h>, whose CreateDirectory, MoveFile and RemoveDirectory
// macros would rename the dd::FileSystem overrides below (DuckDB undefines them only inside its own
// header, which comes first here).
#undef CreateDirectory
#undef MoveFile
#undef RemoveDirectory
#endif

namespace hardcharger::exchange {

namespace dd = duckdb;
namespace json = boost::json;
namespace fs = std::filesystem;

namespace {

std::string Hex(const unsigned char* bytes, size_t n) {
  static const char* digits = "0123456789abcdef";
  std::string out;
  for (size_t i = 0; i < n; ++i) {
    out.push_back(digits[bytes[i] >> 4]);
    out.push_back(digits[bytes[i] & 15]);
  }
  return out;
}

std::string Join(const std::string& a, const std::string& b) {
  if (a.empty()) return b;
  return a.back() == '/' ? a + b : a + "/" + b;
}

void PutU32(std::string& out, uint32_t v) {
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}

// ---- Local directory ----

class LocalWriter : public ObjectWriter {
 public:
  LocalWriter(fs::path target) : target_(std::move(target)) {
    unsigned char r[8];
    RAND_bytes(r, sizeof(r));
    temp_ = target_;
    temp_ += ".tmp-" + Hex(r, sizeof(r));
    std::error_code ec;
    fs::create_directories(target_.parent_path(), ec);
    out_.open(temp_, std::ios::binary | std::ios::trunc);
    if (!out_) throw std::runtime_error("can't create " + temp_.string());
  }
  ~LocalWriter() override {
    if (out_.is_open()) {
      out_.close();
      std::error_code ec;
      fs::remove(temp_, ec);
    }
  }
  void Write(const void* data, uint64_t size) override {
    out_.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    if (!out_) throw std::runtime_error("can't write " + temp_.string());
  }
  void Close() override {
    out_.flush();
    if (!out_) throw std::runtime_error("can't write " + temp_.string());
    out_.close();
    fs::rename(temp_, target_);
  }

 private:
  fs::path target_, temp_;
  std::ofstream out_;
};

class LocalStore : public ObjectStore {
 public:
  explicit LocalStore(std::string root) : root_(std::move(root)) {
    if (root_.rfind("file://", 0) == 0) root_ = root_.substr(7);
    std::error_code ec;
    fs::create_directories(PathFromUtf8(root_), ec);
  }
  std::string location() const override { return root_; }
  std::unique_ptr<ObjectWriter> Create(const std::string& name) override {
    puts++;
    return std::make_unique<LocalWriter>(PathFromUtf8(root_) / PathFromUtf8(name));
  }
  std::optional<std::string> Get(const std::string& name) override {
    gets++;
    std::ifstream in(PathFromUtf8(root_) / PathFromUtf8(name), std::ios::binary);
    if (!in) return std::nullopt;
    return std::string(std::istreambuf_iterator<char>(in), {});
  }
  std::string GetRange(const std::string& name, uint64_t offset, uint64_t length) override {
    gets++;
    std::ifstream in(PathFromUtf8(root_) / PathFromUtf8(name), std::ios::binary);
    if (!in) throw std::runtime_error("exchange object " + name + " is missing");
    in.seekg(static_cast<std::streamoff>(offset));
    std::string out(length, '\0');
    in.read(out.data(), static_cast<std::streamsize>(length));
    if (static_cast<uint64_t>(in.gcount()) != length)
      throw std::runtime_error("exchange object " + name + " is shorter than its marker says");
    return out;
  }
  std::vector<std::string> List(const std::string& prefix) override {
    lists++;
    std::vector<std::string> out;
    const fs::path base = PathFromUtf8(root_) / PathFromUtf8(prefix);
    std::error_code ec;
    if (!fs::exists(base, ec)) return out;
    for (auto it = fs::recursive_directory_iterator(base, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
      if (!it->is_regular_file(ec)) continue;
      const std::string name = Utf8Path(fs::relative(it->path(), PathFromUtf8(root_), ec));
      if (name.find(".tmp-") != std::string::npos) continue;
      out.push_back(name);
    }
    std::sort(out.begin(), out.end());
    return out;
  }
  uint64_t RemovePrefix(const std::string& prefix) override {
    removes++;
    std::error_code ec;
    const auto n = fs::remove_all(PathFromUtf8(root_) / PathFromUtf8(prefix), ec);
    return n == static_cast<std::uintmax_t>(-1) ? 0 : n;
  }

 private:
  std::string root_;
};

// ---- Through DuckDB's file systems ----

// Set while the exchange's own store looks a path up on the virtual file system: the location's guard lets that
// lookup through to the file system that serves the scheme (and refuses every other one).
thread_local bool tl_exchange_io = false;
struct ExchangeIo {
  ExchangeIo() : previous(tl_exchange_io) { tl_exchange_io = true; }
  ~ExchangeIo() { tl_exchange_io = previous; }
  bool previous;
};

// Every operation runs in a transaction of a connection of the store's own (pooled, one per concurrent caller): the
// secret manager looks credentials up in the catalog, which needs one. Never a user's session.
class DuckDbStore;

class DuckDbWriter : public ObjectWriter {
 public:
  DuckDbWriter(DuckDbStore& store, std::unique_ptr<dd::Connection> connection, dd::unique_ptr<dd::FileHandle> handle)
      : store_(store), connection_(std::move(connection)), handle_(std::move(handle)) {}
  ~DuckDbWriter() override;
  void Write(const void* data, uint64_t size) override;
  void Close() override;

 private:
  DuckDbStore& store_;
  std::unique_ptr<dd::Connection> connection_;
  dd::unique_ptr<dd::FileHandle> handle_;
};

class DuckDbStore : public ObjectStore {
 public:
  DuckDbStore(dd::DatabaseInstance& database, std::string location) : database_(database), location_(std::move(location)) {
    while (location_.size() > 1 && location_.back() == '/') location_.pop_back();
  }
  std::string location() const override { return location_; }

  std::unique_ptr<dd::Connection> Take() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!pool_.empty()) {
        auto c = std::move(pool_.back());
        pool_.pop_back();
        return c;
      }
    }
    return std::make_unique<dd::Connection>(database_);
  }
  void Return(std::unique_ptr<dd::Connection> c) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pool_.size() < 16) pool_.push_back(std::move(c));
  }
  // Runs `f(file_system)` in a transaction of a pooled connection; the connection's own file system pushes its
  // opener (secrets, settings). ExchangeIo lets the lookup past the location's guard.
  template <typename F>
  void Run(dd::Connection& c, F&& f) {
    ExchangeIo io;
    c.context->RunFunctionInTransaction([&] { f(dd::FileSystem::GetFileSystem(*c.context)); });
  }
  template <typename F>
  void Run(F&& f) {
    auto c = Take();
    Run(*c, f);
    Return(std::move(c));
  }

  std::unique_ptr<ObjectWriter> Create(const std::string& name) override {
    puts++;
    auto c = Take();
    dd::unique_ptr<dd::FileHandle> handle;
    Run(*c, [&](dd::FileSystem& fs) {
      handle = fs.OpenFile(Join(location_, name), dd::FileFlags::FILE_FLAGS_WRITE | dd::FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
    });
    return std::make_unique<DuckDbWriter>(*this, std::move(c), std::move(handle));
  }
  std::optional<std::string> Get(const std::string& name) override {
    gets++;
    std::optional<std::string> out;
    Run([&](dd::FileSystem& fs) {
      auto handle = fs.OpenFile(Join(location_, name), dd::FileFlags::FILE_FLAGS_READ | dd::FileFlags::FILE_FLAGS_NULL_IF_NOT_EXISTS);
      if (!handle) return;
      const auto size = handle->GetFileSize();
      std::string bytes(size, '\0');
      if (size) handle->Read(bytes.data(), size, 0);
      out = std::move(bytes);
    });
    return out;
  }
  std::string GetRange(const std::string& name, uint64_t offset, uint64_t length) override {
    gets++;
    std::string out(length, '\0');
    Run([&](dd::FileSystem& fs) {
      auto handle = fs.OpenFile(Join(location_, name), dd::FileFlags::FILE_FLAGS_READ);
      if (length) handle->Read(out.data(), length, offset);
    });
    return out;
  }
  std::vector<std::string> List(const std::string& prefix) override {
    lists++;
    std::vector<std::string> out;
    const std::string base = location_ + "/";
    Run([&](dd::FileSystem& fs) {
      for (auto& f : fs.Glob(Join(location_, prefix) + "/**")) {
        std::string path = f.path;
        if (path.rfind(base, 0) == 0) path = path.substr(base.size());
        out.push_back(path);
      }
    });
    std::sort(out.begin(), out.end());
    return out;
  }
  uint64_t RemovePrefix(const std::string& prefix) override {
    removes++;
    uint64_t n = 0;
    const auto names = List(prefix);
    Run([&](dd::FileSystem& fs) {
      for (auto& name : names)
        if (fs.TryRemoveFile(Join(location_, name))) ++n;
    });
    return n;
  }

 private:
  dd::DatabaseInstance& database_;
  std::string location_;
  std::mutex mutex_;
  std::vector<std::unique_ptr<dd::Connection>> pool_;
};

DuckDbWriter::~DuckDbWriter() {
  if (connection_) store_.Return(std::move(connection_));
}
void DuckDbWriter::Write(const void* data, uint64_t size) {
  store_.Run(*connection_, [&](dd::FileSystem&) { handle_->Write(const_cast<void*>(data), size); });
}
void DuckDbWriter::Close() {
  store_.Run(*connection_, [&](dd::FileSystem&) { handle_->Close(); });
}

// ---- Arrow ----

dd::ClientProperties ArrowProperties(dd::ClientContext& context) {
  dd::ClientProperties props;
  props.client_context = &context;
  props.time_zone = "UTC";
  props.arrow_lossless_conversion = true;  // DuckDB-only types as Arrow extension types, read back as themselves
  props.arrow_offset_size = dd::ArrowOffsetSize::REGULAR;
  return props;
}

// The type a column is written as: an ENUM (at any depth) as VARCHAR, so that no Arrow dictionary is written (a
// reader of another release need not have the same ENUM, and DuckDB reads dictionaries back as their index type).
dd::LogicalType WireType(const dd::LogicalType& type) {
  switch (type.id()) {
    case dd::LogicalTypeId::ENUM:
      return dd::LogicalType::VARCHAR;
    case dd::LogicalTypeId::LIST:
      return dd::LogicalType::LIST(WireType(dd::ListType::GetChildType(type)));
    case dd::LogicalTypeId::ARRAY:
      return dd::LogicalType::ARRAY(WireType(dd::ArrayType::GetChildType(type)), dd::ArrayType::GetSize(type));
    case dd::LogicalTypeId::MAP:
      return dd::LogicalType::MAP(WireType(dd::MapType::KeyType(type)), WireType(dd::MapType::ValueType(type)));
    case dd::LogicalTypeId::STRUCT: {
      dd::child_list_t<dd::LogicalType> children;
      for (auto& [name, child] : dd::StructType::GetChildTypes(type)) children.emplace_back(name, WireType(child));
      return dd::LogicalType::STRUCT(std::move(children));
    }
    default:
      return type;
  }
}

dd::vector<dd::LogicalType> WireTypes(const ExchangeSpec& spec) {
  dd::vector<dd::LogicalType> out;
  for (auto& t : spec.types) out.push_back(WireType(t));
  return out;
}

std::shared_ptr<arrow::Schema> SchemaOf(const ExchangeSpec& spec, dd::ClientContext& context) {
  dd::vector<dd::LogicalType> types = WireTypes(spec);
  dd::vector<dd::string> names;
  for (size_t i = 0; i < types.size(); ++i)
    names.push_back(i < spec.names.size() && !spec.names[i].empty() ? spec.names[i] : "c" + std::to_string(i));
  // Arrow fields need not be unique, but keep them so for readers that look columns up by name.
  std::set<std::string> seen;
  for (size_t i = 0; i < names.size(); ++i)
    if (!seen.insert(names[i]).second) names[i] = names[i] + "_" + std::to_string(i);
  ArrowSchema c_schema;
  auto props = ArrowProperties(context);
  dd::ArrowConverter::ToArrowSchema(&c_schema, types, names, props);
  // A type Arrow has no form for (an aggregate's state, sent between the phases of a split aggregate) is
  // exported without a format: such an exchange is written in DuckDB's own serialization (kNativeEncoding).
  const std::function<bool(const ArrowSchema&)> complete = [&](const ArrowSchema& node) {
    if (!node.format) return false;
    for (int64_t i = 0; i < node.n_children; ++i)
      if (!node.children[i] || !complete(*node.children[i])) return false;
    return true;
  };
  if (!complete(c_schema)) {
    if (c_schema.release) c_schema.release(&c_schema);
    return nullptr;
  }
  auto schema = arrow::ImportSchema(&c_schema);
  if (!schema.ok()) throw std::runtime_error("exchange: Arrow schema: " + schema.status().ToString());
  return *schema;
}

// The encodings of an object's batches: Arrow IPC streams (readable by any release that reads the object
// format), or, for an exchange with a column Arrow has no form for, the node's own serialization of DuckDB chunks
// (each batch: u64 rows, u64 length, the payload), readable only by a node of the same payload format (the marker
// names it; another node fails saying which format it met).
constexpr const char* kNativeEncoding = "duckdb-native";

void PutU64(std::string& out, uint64_t v) {
  for (int i = 0; i < 8; ++i) out.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}
uint64_t GetU64(const uint8_t* p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(p[i]) << (8 * i);
  return v;
}

std::string ToString(const std::shared_ptr<arrow::Buffer>& b) { return std::string(reinterpret_cast<const char*>(b->data()), b->size()); }

json::object FormatInfo(uint32_t version) {
  return json::object{{"format", "hardcharger-exchange-object"}, {"version", version}, {"encoding", "arrow-ipc-stream"}};
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------

void ObjectStore::Put(const std::string& name, const std::string& bytes) {
  auto w = Create(name);
  w->Write(bytes.data(), bytes.size());
  w->Close();
}

bool IsObjectStoreUrl(const std::string& location) {
  return location.find("://") != std::string::npos && location.rfind("file://", 0) != 0;
}

std::shared_ptr<ObjectStore> MakeLocalObjectStore(const std::string& directory) {
  return std::make_shared<LocalStore>(directory);
}

std::shared_ptr<ObjectStore> MakeDuckDbObjectStore(dd::DatabaseInstance& database, const std::string& location) {
  return std::make_shared<DuckDbStore>(database, location);
}

std::shared_ptr<ObjectStore> MakeObjectStore(dd::DatabaseInstance* database, const std::string& location) {
  if (!IsObjectStoreUrl(location)) return MakeLocalObjectStore(location);
  if (!database) throw std::invalid_argument("an object store URL needs the database");
  return MakeDuckDbObjectStore(*database, location);
}

std::string NewStatementPrefix() {
  unsigned char r[16];
  if (RAND_bytes(r, sizeof(r)) != 1) throw std::runtime_error("exchange: no random bytes");
  char created[17];
  std::snprintf(created, sizeof(created), "%llx",
                static_cast<unsigned long long>(std::chrono::duration_cast<std::chrono::seconds>(
                                                    std::chrono::system_clock::now().time_since_epoch())
                                                    .count()));
  return std::string("hcx-") + created + "-" + Hex(r, sizeof(r));
}

int64_t StatementPrefixCreated(const std::string& prefix) {
  if (prefix.rfind("hcx-", 0) != 0) return 0;
  const auto dash = prefix.find('-', 4);
  if (dash == std::string::npos || prefix.size() != dash + 1 + 32) return 0;
  try {
    return static_cast<int64_t>(std::stoull(prefix.substr(4, dash - 4), nullptr, 16));
  } catch (...) {
    return 0;
  }
}

std::string ExchangePrefix(const std::string& statement_prefix, uint32_t exchange) {
  return statement_prefix + "/x" + std::to_string(exchange);
}
std::string ObjectName(const std::string& p, uint32_t task, uint32_t attempt) {
  return p + "/t" + std::to_string(task) + "/a" + std::to_string(attempt) + ".arrows";
}
std::string MarkerName(const std::string& p, uint32_t task, uint32_t attempt) {
  return p + "/t" + std::to_string(task) + "/a" + std::to_string(attempt) + ".commit";
}
std::string ManifestName(const std::string& p) { return p + "/manifest.json"; }

uint64_t SweepOldPrefixes(ObjectStore& store, std::chrono::seconds age) {
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  std::set<std::string> old;
  for (auto& name : store.List("")) {
    const std::string top = name.substr(0, name.find('/'));
    const int64_t created = StatementPrefixCreated(top);
    if (created > 0 && now - created > age.count()) old.insert(top);
  }
  uint64_t n = 0;
  for (auto& p : old) n += store.RemovePrefix(p);
  return n;
}

std::vector<NodeId> ContiguousOwners(uint32_t partitions, uint32_t consumers) {
  std::vector<NodeId> owners(partitions);
  for (uint32_t p = 0; p < partitions; ++p)
    owners[p] = static_cast<NodeId>((static_cast<uint64_t>(p) * consumers) / partitions);
  return owners;
}

void WriteManifest(ObjectStore& store, const std::string& exchange_prefix, const std::map<uint32_t, uint32_t>& winners) {
  json::object o = FormatInfo(kObjectFormatVersion);
  json::object tasks;
  for (auto& [task, attempt] : winners) tasks[std::to_string(task)] = attempt;
  o["tasks"] = tasks;
  const std::string text = json::serialize(o);
  WithRetries([&] { store.Put(ManifestName(exchange_prefix), text); });
}

void WriteManifestFailure(ObjectStore& store, const std::string& exchange_prefix, const std::string& why) {
  json::object o = FormatInfo(kObjectFormatVersion);
  o["failed"] = why;
  const std::string text = json::serialize(o);
  WithRetries([&] { store.Put(ManifestName(exchange_prefix), text); });
}

// ---------------------------------------------------------------------------------------------------------------
// ObjectSink

struct ObjectSink::State {
  std::shared_ptr<ObjectRoute> route;
  ExchangeSpec spec;
  dd::BufferManager* manager = nullptr;
  std::unique_ptr<dd::Connection> connection;  // the Arrow conversion's context
  std::shared_ptr<arrow::Schema> schema;
  dd::vector<dd::LogicalType> types;  // as written (WireType)
  bool cast = false;                   // some column is written as another type
  bool native = false;                 // written in DuckDB's serialization (no Arrow form for a column)
  PayloadFormat format;                // native: the serialization's format
  std::mutex mutex;
  std::vector<std::vector<std::shared_ptr<StoredBytes>>> batches;  // per partition, Arrow IPC messages
};

ObjectSink::ObjectSink(std::shared_ptr<ObjectRoute> route, const ExchangeSpec& spec, dd::BufferManager* manager)
    : state_(std::make_unique<State>()) {
  state_->route = std::move(route);
  state_->spec = spec;
  state_->manager = manager;
  if (!state_->route->database) throw std::invalid_argument("exchange: an object route needs the database");
  state_->connection = std::make_unique<dd::Connection>(*state_->route->database);
  state_->schema = SchemaOf(spec, *state_->connection->context);
  state_->native = state_->schema == nullptr;
  state_->format = PayloadFormat::Local();
  state_->types = WireTypes(spec);
  for (size_t i = 0; i < spec.types.size(); ++i) state_->cast = state_->cast || state_->types[i] != spec.types[i];
  state_->batches.resize(spec.partitions);
}

ObjectSink::~ObjectSink() = default;

void ObjectSink::Add(uint32_t partition, const std::string& native, uint64_t rows) {
  auto& s = *state_;
  if (s.native) {
    std::string record;
    record.reserve(16 + native.size());
    PutU64(record, rows);
    PutU64(record, native.size());
    record += native;
    auto stored = std::make_shared<StoredBytes>(s.manager, record);
    std::lock_guard<std::mutex> lock(s.mutex);
    s.batches.at(partition).push_back(std::move(stored));
    return;
  }
  auto props = ArrowProperties(*s.connection->context);
  dd::ArrowAppender appender(s.types, std::max<dd::idx_t>(rows, 1), props, {});
  ForEachChunk(reinterpret_cast<const uint8_t*>(native.data()), native.size(), dd::Allocator::DefaultAllocator(),
               [&](dd::DataChunk& chunk) {
                 if (!s.cast) {
                   appender.Append(chunk, 0, chunk.size(), chunk.size());
                   return;
                 }
                 dd::DataChunk wire;
                 wire.Initialize(dd::Allocator::DefaultAllocator(), s.types, chunk.size());
                 for (dd::idx_t c = 0; c < s.types.size(); ++c) {
                   if (s.types[c] == chunk.data[c].GetType()) wire.data[c].Reference(chunk.data[c]);
                   else dd::VectorOperations::Cast(*s.connection->context, chunk.data[c], wire.data[c], chunk.size());
                 }
                 wire.SetCardinalityUnsafe(chunk.size());
                 appender.Append(wire, 0, wire.size(), wire.size());
               });
  ArrowArray array = appender.Finalize();
  auto batch = arrow::ImportRecordBatch(&array, s.schema);
  if (!batch.ok()) throw std::runtime_error("exchange: Arrow batch: " + batch.status().ToString());
  // Each batch is a complete Arrow IPC stream (schema, its dictionaries, the batch, end of stream): batches of an
  // ENUM column carry dictionaries of their own, which one stream could only hold as replacements.
  auto options = arrow::ipc::IpcWriteOptions::Defaults();
  options.use_threads = false;
  auto sink = arrow::io::BufferOutputStream::Create();
  if (!sink.ok()) throw std::runtime_error("exchange: Arrow IPC: " + sink.status().ToString());
  auto writer = arrow::ipc::MakeStreamWriter(*sink, s.schema, options);
  if (!writer.ok()) throw std::runtime_error("exchange: Arrow IPC: " + writer.status().ToString());
  auto st = (*writer)->WriteRecordBatch(**batch);
  if (st.ok()) st = (*writer)->Close();
  if (!st.ok()) throw std::runtime_error("exchange: Arrow IPC: " + st.ToString());
  auto message = (*sink)->Finish();
  if (!message.ok()) throw std::runtime_error("exchange: Arrow IPC: " + message.status().ToString());
  auto stored = std::make_shared<StoredBytes>(s.manager, ToString(*message));
  std::lock_guard<std::mutex> lock(s.mutex);
  s.batches.at(partition).push_back(std::move(stored));
}

uint64_t ObjectSink::retained_bytes() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  uint64_t n = 0;
  for (auto& p : state_->batches)
    for (auto& b : p) n += b->size();
  return n;
}

void ObjectSink::Commit(const std::vector<PartitionCount>& counts) {
  auto& s = *state_;
  auto& route = *s.route;
  const std::string object = ObjectName(route.prefix, route.task, route.attempt);

  json::object footer = FormatInfo(route.format_version);
  footer["statement"] = s.spec.key.statement;
  footer["exchange"] = s.spec.key.exchange;
  footer["task"] = route.task;
  footer["attempt"] = route.attempt;
  footer["writer"] = route.writer_version;
  footer["object"] = object;
  if (s.native) {
    footer["encoding"] = kNativeEncoding;
    footer["payload_layout"] = s.format.layout;
    footer["payload_duckdb"] = s.format.duckdb;
  }

  std::lock_guard<std::mutex> lock(s.mutex);
  WithRetries([&] {
    auto writer = route.store->Create(object);
    uint64_t at = 0;
    auto write = [&](const void* data, uint64_t n) {
      writer->Write(data, n);
      at += n;
    };
    json::object header = FormatInfo(route.format_version);
    header["task"] = route.task;
    header["attempt"] = route.attempt;
    if (s.native) header["encoding"] = kNativeEncoding;
    const std::string header_text = json::serialize(header);
    std::string head = "HCXO";
    PutU32(head, route.format_version);
    PutU32(head, static_cast<uint32_t>(header_text.size()));
    head += header_text;
    write(head.data(), head.size());
    json::array partitions;
    for (uint32_t p = 0; p < s.spec.partitions; ++p) {
      const uint64_t offset = at;
      for (auto& b : s.batches[p]) {
        auto view = b->Load();
        write(view.data, view.size);
      }
      const PartitionCount c = p < counts.size() ? counts[p] : PartitionCount{p, 0, 0};
      partitions.push_back(json::array{offset, at - offset, c.rows, c.batches});
    }
    footer["partitions"] = partitions;
    footer["size"] = at;  // the footer's own bytes follow
    const std::string footer_text = json::serialize(footer);
    std::string tail = footer_text;
    PutU32(tail, static_cast<uint32_t>(footer_text.size()));
    tail += "HCXF";
    write(tail.data(), tail.size());
    writer->Close();
    route.bytes_written += at + tail.size();
  });
  // Visible only now: the marker carries the footer (a reader needs no extra request for the index).
  const std::string marker = json::serialize(footer);
  WithRetries([&] { route.store->Put(MarkerName(route.prefix, route.task, route.attempt), marker); });
}

// ---------------------------------------------------------------------------------------------------------------
// Reading

void FetchObjects(std::shared_ptr<ObjectRoute> route_ptr, const ExchangeSpec& spec, Inbound& inbound,
                  const std::atomic<bool>& stop) {
  auto& route = *route_ptr;
  const std::string what = "exchange " + spec.key.ToString() + " (object storage " + route.store->location() + ")";
  try {
    // 1. The barrier: the coordinator's manifest, written once every task committed.
    const auto deadline = std::chrono::steady_clock::now() + route.wait;
    std::chrono::milliseconds pause(10);
    std::optional<std::string> manifest;
    while (!stop) {
      manifest = WithRetries([&] { return route.store->Get(ManifestName(route.prefix)); });
      if (manifest) break;
      if (std::chrono::steady_clock::now() >= deadline) {
        // Name the tasks that committed nothing.
        std::set<uint32_t> committed;
        for (auto& name : route.store->List(route.prefix)) {
          const auto t = name.rfind("/t");
          if (name.size() > 7 && name.compare(name.size() - 7, 7, ".commit") == 0 && t != std::string::npos)
            committed.insert(static_cast<uint32_t>(std::stoul(name.substr(t + 2))));
        }
        std::string missing;
        for (auto s : spec.senders)
          if (!committed.count(s)) missing += (missing.empty() ? "" : ", ") + std::to_string(s);
        throw std::runtime_error(
            what + ": the producing stage did not finish within " +
            std::to_string(std::chrono::duration_cast<std::chrono::seconds>(route.wait).count()) +
            " seconds (cluster_exchange_object_wait_seconds); " +
            (missing.empty() ? std::string("every task committed its output, but the coordinator wrote no manifest")
                             : "tasks with no committed output: " + missing));
      }
      std::this_thread::sleep_for(pause);
      // Every 25 ms for the first seconds (short statements), then up to every 500 ms (one GET each: S3 bills them).
      const bool early = std::chrono::steady_clock::now() - (deadline - route.wait) < std::chrono::seconds(10);
      pause = early ? std::chrono::milliseconds(25) : std::min(pause * 2, std::chrono::milliseconds(500));
    }
    if (stop) return;
    const json::object m = json::parse(*manifest).as_object();
    if (m.at("version").to_number<uint32_t>() != kObjectFormatVersion)
      throw std::runtime_error(what + ": the manifest is in exchange object format version " +
                               std::to_string(m.at("version").to_number<uint32_t>()) + "; this server reads version " +
                               std::to_string(kObjectFormatVersion));
    if (auto* failed = m.if_contains("failed"))
      throw std::runtime_error(what + ": the producing stage failed: " + json::value_to<std::string>(*failed));
    const json::object& tasks = m.at("tasks").as_object();

    // 2. The partitions this consumer owns, as runs of consecutive partitions (one range read per run per task).
    std::vector<std::pair<uint32_t, uint32_t>> runs;  // [first, last]
    for (uint32_t p = 0; p < spec.partitions; ++p) {
      if (spec.owners[p] != route.consumer) continue;
      if (!runs.empty() && runs.back().second + 1 == p) runs.back().second = p;
      else runs.emplace_back(p, p);
    }
    dd::Connection connection(*route.database);
    auto& context = *connection.context;
    auto schema = SchemaOf(spec, context);
    dd::ArrowTableSchema table;
    if (schema) {
      ArrowSchema export_schema;
      (void)arrow::ExportSchema(*schema, &export_schema);
      dd::ArrowTableFunction::PopulateArrowTableSchema(context, table, export_schema);
      if (export_schema.release) export_schema.release(&export_schema);
    }
    const auto& arrow_types = table.GetColumns();
    const dd::vector<dd::LogicalType> types(spec.types.begin(), spec.types.end());
    const dd::vector<dd::LogicalType> wire_types = WireTypes(spec);

    // 3. Each task's chosen attempt: its marker, then its partitions. Tasks in parallel (at most 8 at once).
    std::vector<NodeId> senders = spec.senders;
    std::atomic<size_t> next{0};
    std::mutex error_mutex;
    std::string error;
    auto work = [&] {
      dd::Connection local(*route.database);
      auto& ctx = *local.context;
      for (size_t i; (i = next++) < senders.size() && !stop;) {
        const uint32_t task = senders[i];
        try {
          auto chosen = tasks.find(std::to_string(task));
          if (chosen == tasks.end()) throw std::runtime_error("the manifest names no attempt of task " + std::to_string(task));
          const uint32_t attempt = chosen->value().to_number<uint32_t>();
          auto marker_text = WithRetries([&] { return route.store->Get(MarkerName(route.prefix, task, attempt)); });
          if (!marker_text)
            throw std::runtime_error("task " + std::to_string(task) + " attempt " + std::to_string(attempt) +
                                     " has no commit marker");
          const json::object marker = json::parse(*marker_text).as_object();
          const auto version = marker.at("version").to_number<uint32_t>();
          if (version != kObjectFormatVersion || json::value_to<std::string>(marker.at("format")) != "hardcharger-exchange-object") {
            const auto writer = marker.if_contains("writer") ? json::value_to<std::string>(marker.at("writer")) : "?";
            throw std::runtime_error("task " + std::to_string(task) + " wrote its rows in exchange object format version " +
                                     std::to_string(version) + " (server " + writer + "), and this server (" +
                                     route.writer_version + ") reads version " + std::to_string(kObjectFormatVersion) +
                                     ": the nodes run releases that can't exchange rows; run the statement again when they run the same");
          }
          const std::string object = json::value_to<std::string>(marker.at("object"));
          const auto* encoding = marker.if_contains("encoding");
          const bool native = encoding && json::value_to<std::string>(*encoding) == kNativeEncoding;
          PayloadFormat written;
          if (native) {
            written.layout = marker.at("payload_layout").to_number<uint32_t>();
            written.duckdb = marker.at("payload_duckdb").to_number<uint64_t>();
            if (written != inbound.node_.payload_format()) {
              const auto writer = marker.if_contains("writer") ? json::value_to<std::string>(marker.at("writer")) : "?";
              throw std::runtime_error("task " + std::to_string(task) + " wrote its rows in the payload format " + written.ToString() +
                                       " (server " + writer + "), and this server (" + route.writer_version + ") reads " +
                                       inbound.node_.payload_format().ToString() +
                                       ": the nodes run releases that can't exchange these rows; run the statement again when they run the same");
            }
          } else if (!schema) {
            throw std::runtime_error("task " + std::to_string(task) + " wrote Arrow, which has no form for a column of the exchange");
          }
          const json::array& parts = marker.at("partitions").as_array();
          if (parts.size() != spec.partitions)
            throw std::runtime_error("task " + std::to_string(task) + " wrote " + std::to_string(parts.size()) +
                                     " partitions, the exchange has " + std::to_string(spec.partitions));
          Frame final;
          final.kind = FrameKind::kFinal;
          final.key = spec.key;
          final.sender = task;
          for (auto [first, last] : runs) {
            const auto& f = parts[first].as_array();
            const auto& l = parts[last].as_array();
            const uint64_t begin = f[0].to_number<uint64_t>();
            const uint64_t end = l[0].to_number<uint64_t>() + l[1].to_number<uint64_t>();
            const std::string bytes = WithRetries([&] { return route.store->GetRange(object, begin, end - begin); });
            route.bytes_read += bytes.size();
            for (uint32_t p = first; p <= last; ++p) {
              const auto& e = parts[p].as_array();
              const uint64_t offset = e[0].to_number<uint64_t>() - begin, length = e[1].to_number<uint64_t>();
              if (native) {
                // Each batch as the node serialized it: a frame of the writer's payload format (Inbound refuses a
                // format it does not read, naming it).
                const auto* data = reinterpret_cast<const uint8_t*>(bytes.data()) + offset;
                for (uint64_t at = 0; at < length && !stop;) {
                  if (length - at < 16) throw std::runtime_error("partition " + std::to_string(p) + " ends inside a batch");
                  const uint64_t rows = GetU64(data + at), size = GetU64(data + at + 8);
                  if (size > length - at - 16) throw std::runtime_error("partition " + std::to_string(p) + " ends inside a batch");
                  Frame frame;
                  frame.kind = FrameKind::kData;
                  frame.key = spec.key;
                  frame.sender = task;
                  frame.partition = p;
                  frame.rows = rows;
                  frame.payload = std::make_shared<const std::string>(reinterpret_cast<const char*>(data + at + 16), size);
                  frame.format = written;
                  inbound.OnData(task, frame);
                  at += 16 + size;
                }
                PartitionCount c;
                c.partition = p;
                c.rows = e[2].to_number<uint64_t>();
                c.batches = e[3].to_number<uint64_t>();
                final.counts.push_back(c);
                continue;
              }
              auto buffer = std::make_shared<arrow::Buffer>(reinterpret_cast<const uint8_t*>(bytes.data()) + offset, length);
              auto input = std::make_shared<arrow::io::BufferReader>(buffer);
              std::shared_ptr<arrow::RecordBatchReader> reader;
              while (!stop) {
                std::shared_ptr<arrow::RecordBatch> batch;
                if (reader) {
                  auto st = reader->ReadNext(&batch);
                  if (!st.ok()) throw std::runtime_error("partition " + std::to_string(p) + ": " + st.ToString());
                }
                if (!batch) {
                  // the next batch's stream, if any
                  auto at = input->Tell();
                  if (!at.ok() || static_cast<uint64_t>(*at) >= length) break;
                  auto opened = arrow::ipc::RecordBatchStreamReader::Open(input);
                  if (!opened.ok()) throw std::runtime_error("partition " + std::to_string(p) + ": " + opened.status().ToString());
                  reader = *opened;
                  if (!reader->schema()->Equals(*schema, false))
                    throw std::runtime_error("partition " + std::to_string(p) + " has the columns " + reader->schema()->ToString() +
                                             ", the exchange " + schema->ToString());
                  continue;
                }
                auto owner = dd::make_shared_ptr<dd::ArrowArrayWrapper>();
                (void)arrow::ExportRecordBatch(*batch, &owner->arrow_array);
                auto& array = owner->arrow_array;
                std::vector<std::unique_ptr<dd::DataChunk>> chunks;
                for (int64_t from = 0; from < array.length; from += STANDARD_VECTOR_SIZE) {
                  const auto n = std::min<int64_t>(STANDARD_VECTOR_SIZE, array.length - from);
                  auto chunk = std::make_unique<dd::DataChunk>();
                  chunk->Initialize(dd::Allocator::DefaultAllocator(), types, n);
                  for (dd::idx_t c = 0; c < types.size(); ++c) {
                    dd::ArrowArrayScanState state(ctx);
                    state.owned_data = owner;
                    auto& child = *array.children[c];
                    // Written as another type (WireType): read as that, then cast.
                    const auto& read_type = wire_types[c];
                    if (read_type == types[c]) {
                      dd::ArrowToDuckDBConversion::SetValidityMask(chunk->data[c], child, from, n, array.offset, -1);
                      dd::ArrowToDuckDBConversion::ColumnArrowToDuckDB(chunk->data[c], child, from, state, n,
                                                                       *arrow_types.at(c));
                    } else {
                      dd::Vector read(read_type, n);
                      dd::ArrowToDuckDBConversion::SetValidityMask(read, child, from, n, array.offset, -1);
                      dd::ArrowToDuckDBConversion::ColumnArrowToDuckDB(read, child, from, state, n, *arrow_types.at(c));
                      dd::VectorOperations::Cast(ctx, read, chunk->data[c], n);
                    }
                  }
                  chunk->SetCardinalityUnsafe(n);
                  // Strings and intervals read from Arrow point into its buffers in a form DuckDB's serializer
                  // does not write back faithfully: copy into plain vectors first.
                  auto plain = std::make_unique<dd::DataChunk>();
                  plain->Initialize(dd::Allocator::DefaultAllocator(), types, n);
                  chunk->Copy(*plain);
                  chunks.push_back(std::move(plain));
                }
                std::vector<std::reference_wrapper<dd::DataChunk>> refs;
                for (auto& c : chunks) refs.emplace_back(*c);
                Frame frame;
                frame.kind = FrameKind::kData;
                frame.key = spec.key;
                frame.sender = task;
                frame.partition = p;
                frame.rows = static_cast<uint64_t>(array.length);
                frame.payload = std::make_shared<const std::string>(SerializeChunks(refs));
                frame.format = inbound.node_.payload_format();
                inbound.OnData(task, frame);
              }
              PartitionCount c;
              c.partition = p;
              c.rows = e[2].to_number<uint64_t>();
              c.batches = e[3].to_number<uint64_t>();
              final.counts.push_back(c);
            }
          }
          if (!stop) inbound.OnFinal(task, final);
        } catch (const std::exception& e) {
          std::lock_guard<std::mutex> lock(error_mutex);
          if (error.empty()) error = e.what();
        }
      }
    };
    std::vector<std::thread> threads;
    const size_t n = std::min<size_t>(8, std::max<size_t>(1, senders.size()));
    for (size_t t = 0; t < n; ++t) threads.emplace_back(work);
    for (auto& t : threads) t.join();
    if (!error.empty()) throw std::runtime_error(what + ": " + error);
  } catch (const std::exception& e) {
    const std::string message = e.what();
    inbound.Fail(message.rfind("exchange ", 0) == 0 ? message : what + ": " + message);
  }
}

// ---------------------------------------------------------------------------------------------------------------
// The location's guard

namespace {

std::string LowerText(std::string text) {
  for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}

bool EndsWith(const std::string& text, const std::string& tail) {
  return text.size() >= tail.size() && text.compare(text.size() - tail.size(), tail.size(), tail) == 0;
}

// A URL key's spellings that name the same object to some client: as written (repeated and trailing slashes
// dropped), with %XX escapes decoded, and with "." and ".." segments resolved. Leading slashes go.
std::vector<std::string> KeySpellings(const std::string& key) {
  auto collapse = [](const std::string& text) {
    std::vector<std::string> segments;
    std::string segment;
    for (const char c : text + "/") {
      if (c == '/') {
        if (!segment.empty()) segments.push_back(segment);
        segment.clear();
      } else {
        segment += c;
      }
    }
    return segments;
  };
  auto join = [](const std::vector<std::string>& segments) {
    std::string out;
    for (const auto& segment : segments) out += (out.empty() ? "" : "/") + segment;
    return out;
  };
  auto decoded = [](const std::string& text) {
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
      if (text[i] == '%' && i + 2 < text.size() && std::isxdigit(static_cast<unsigned char>(text[i + 1])) &&
          std::isxdigit(static_cast<unsigned char>(text[i + 2]))) {
        out += static_cast<char>(std::stoi(text.substr(i + 1, 2), nullptr, 16));
        i += 2;
      } else {
        out += text[i];
      }
    }
    return out;
  };
  auto resolved = [](const std::vector<std::string>& segments) {
    std::vector<std::string> out;
    for (const auto& segment : segments) {
      if (segment == ".") continue;
      if (segment == "..") {
        if (!out.empty()) out.pop_back();
        continue;
      }
      out.push_back(segment);
    }
    return out;
  };
  std::vector<std::string> spellings;
  for (const std::string& form : {key, decoded(key)}) {
    const auto segments = collapse(form);
    for (const std::string& spelling : {join(segments), join(resolved(segments))}) {
      if (std::find(spellings.begin(), spellings.end(), spelling) == spellings.end()) spellings.push_back(spelling);
    }
  }
  return spellings;
}

// An object-store URL as (provider, bucket or container, key), whichever of its spellings the server's extensions
// take: s3/s3a/s3n and the AWS https endpoints; gs/gcs and storage.googleapis.com; r2 and its https endpoint (these
// three as one provider: below); azure/az with or without the
// account's blob or dfs host, abfs/abfss (container@account or account/container) and the https blob endpoint.
// The Azure account is left out: a location's container is guarded in every account, which may refuse more,
// never less. Buckets and containers compare without case (no provider allows upper case in them).
std::optional<std::array<std::string, 3>> ObjectUrl(const std::string& url) {
  const auto scheme_end = url.find("://");
  if (scheme_end == std::string::npos) return std::nullopt;
  std::string scheme = LowerText(url.substr(0, scheme_end));
  std::string rest = url.substr(scheme_end + 3);
  while (!rest.empty() && rest.front() == '/') rest.erase(0, 1);
  const auto slash = rest.find('/');
  std::string authority = LowerText(rest.substr(0, slash));
  std::string path = slash == std::string::npos ? "" : rest.substr(slash + 1);
  // The first segment of the path, taken off it.
  auto take_first = [&path]() {
    while (!path.empty() && path.front() == '/') path.erase(0, 1);
    const auto at = path.find('/');
    std::string first = path.substr(0, at);
    path = at == std::string::npos ? "" : path.substr(at + 1);
    return LowerText(first);
  };
  auto azure_host = [](const std::string& host) {
    return EndsWith(host, ".blob.core.windows.net") || EndsWith(host, ".dfs.core.windows.net");
  };
  if (scheme == "s3a" || scheme == "s3n") scheme = "s3";
  if (scheme == "gcs") scheme = "gs";
  if (scheme == "az") scheme = "azure";
  std::string provider = scheme, bucket = authority;
  if (scheme == "azure") {
    if (azure_host(authority)) bucket = take_first();
  } else if (scheme == "abfs" || scheme == "abfss") {
    provider = "azure";
    if (const auto at = authority.find('@'); at != std::string::npos) {
      bucket = authority.substr(0, at);
    } else {
      bucket = take_first();
    }
  } else if (scheme == "http" || scheme == "https") {
    const std::string host = authority.substr(0, authority.find(':'));
    if (azure_host(host)) {
      provider = "azure";
      bucket = take_first();
    } else if (host == "storage.googleapis.com") {
      provider = "gs";
      bucket = take_first();
    } else if (EndsWith(host, ".storage.googleapis.com")) {
      provider = "gs";
      bucket = host.substr(0, host.size() - std::string(".storage.googleapis.com").size());
    } else if (EndsWith(host, ".r2.cloudflarestorage.com")) {
      provider = "r2";  // <account>.r2.cloudflarestorage.com/<bucket>
      bucket = take_first();
    } else if (EndsWith(host, ".amazonaws.com")) {
      // s3.amazonaws.com / s3.<region>.amazonaws.com / s3-<region>.amazonaws.com: path style;
      // <bucket>.s3[.-]... : virtual-hosted style.
      provider = "s3";
      if (host.starts_with("s3.") || host.starts_with("s3-")) {
        bucket = take_first();
      } else if (const auto s3 = host.find(".s3"); s3 != std::string::npos) {
        bucket = host.substr(0, s3);
      } else {
        return std::nullopt;
      }
    } else {
      bucket = host;
    }
  }
  // DuckDB reaches a GCS or R2 bucket (and any S3-compatible store) through s3:// too, with an S3 secret whose
  // ENDPOINT is that store's, and a gs:// or r2:// secret can point at another store: which store a bucket name
  // means is the secret's choice, not the URL's. So these are one provider here, which may refuse more, never less.
  if (provider == "gs" || provider == "r2") provider = "s3";
  return std::array<std::string, 3>{provider, bucket, path};
}

bool UnderKey(const std::string& key, const std::string& location_key) {
  return location_key.empty() || key == location_key ||
         (key.size() > location_key.size() && key.compare(0, location_key.size(), location_key) == 0 &&
          key[location_key.size()] == '/');
}

// A local path made absolute, without "." and "..", through symbolic links as far as it exists.
fs::path LocalPath(const std::string& path) {
  std::string p = path;
  if (p.rfind("file://", 0) == 0) p = p.substr(7);
  std::error_code ec;
  auto absolute = fs::absolute(PathFromUtf8(p), ec);
  fs::path out = (ec ? PathFromUtf8(p) : absolute).lexically_normal();
  auto real = fs::weakly_canonical(out, ec);
  return ec ? out : real;
}

}  // namespace

bool ExchangeLocationCovers(const std::string& location, const std::string& path) {
  const bool location_is_url = location.find("://") != std::string::npos && location.rfind("file://", 0) != 0;
  const bool path_is_url = path.find("://") != std::string::npos && path.rfind("file://", 0) != 0;
  if (location_is_url != path_is_url) return false;
  if (location_is_url) {
    const auto where = ObjectUrl(location);
    const auto what = ObjectUrl(path);
    if (!where || !what || (*where)[0] != (*what)[0] || (*where)[1] != (*what)[1]) return false;
    const auto location_keys = KeySpellings((*where)[2]);
    const std::string& location_key = location_keys.back();  // decoded and resolved
    for (const auto& key : KeySpellings((*what)[2])) {
      if (UnderKey(key, location_key)) return true;
    }
    return false;
  }
  const fs::path guarded = LocalPath(location);
  const fs::path asked = LocalPath(path);
  auto under = [](const std::string& p, const std::string& g) {
    return p == g || (p.size() > g.size() && p.compare(0, g.size(), g) == 0 && (p[g.size()] == '/' || g.back() == '/'));
  };
  std::string g = Utf8Path(guarded), a = Utf8Path(asked);
  while (g.size() > 1 && g.back() == '/') g.pop_back();
  while (a.size() > 1 && a.back() == '/') a.pop_back();
  if (under(a, g)) return true;
#if defined(__APPLE__) || defined(_WIN32)
  // The usual file systems here ignore case: /Shared/Exchange is /shared/exchange.
  if (under(LowerText(a), LowerText(g))) return true;
#endif
  // Whatever the spelling (case, a link, a second mount of the same directory): the location itself, by file
  // identity, among the path's existing ancestors.
  std::error_code ec;
  if (!fs::exists(guarded, ec)) return false;
  for (fs::path at = asked; !at.empty(); at = at.parent_path()) {
    if (fs::exists(at, ec) && fs::equivalent(at, guarded, ec) && !ec) return true;
    if (at == at.parent_path()) break;
  }
  return false;
}

namespace {

class ExchangeLocationGuard : public dd::FileSystem {
 public:
  explicit ExchangeLocationGuard(std::vector<std::string> locations) : locations_(std::move(locations)) {}
  std::string GetName() const override { return "HardchargerExchangeObjects"; }
  bool IsManuallySet() override { return true; }
  bool CanHandleFile(const std::string& path) override { return !tl_exchange_io && Guarded(path); }

  dd::unique_ptr<dd::FileHandle> OpenFile(const std::string& path, dd::FileOpenFlags, dd::optional_ptr<dd::FileOpener>) override {
    Refuse(path);
  }
  dd::unique_ptr<dd::FileHandle> OpenFileExtended(const dd::OpenFileInfo& file, dd::FileOpenFlags,
                                                  dd::optional_ptr<dd::FileOpener>) override {
    Refuse(file.path);
  }
  bool SupportsOpenFileExtended() const override { return true; }
  bool FileExists(const std::string& path, dd::optional_ptr<dd::FileOpener>) override { Refuse(path); }
  bool DirectoryExists(const std::string& path, dd::optional_ptr<dd::FileOpener>) override { Refuse(path); }
  void CreateDirectory(const std::string& path, dd::optional_ptr<dd::FileOpener>) override { Refuse(path); }
  void RemoveDirectory(const std::string& path, dd::optional_ptr<dd::FileOpener>) override { Refuse(path); }
  void RemoveFile(const std::string& path, dd::optional_ptr<dd::FileOpener>) override { Refuse(path); }
  bool TryRemoveFile(const std::string& path, dd::optional_ptr<dd::FileOpener>) override { Refuse(path); }
  void MoveFile(const std::string& source, const std::string&, dd::optional_ptr<dd::FileOpener>) override { Refuse(source); }
  bool ListFiles(const std::string& path, const std::function<void(const std::string&, bool)>&, dd::FileOpener*) override {
    Refuse(path);
  }
  dd::vector<dd::OpenFileInfo> Glob(const std::string& path, dd::FileOpener*) override { Refuse(path); }
  dd::unique_ptr<dd::MultiFileList> GlobFilesExtended(const std::string& path, const dd::FileGlobInput&,
                                                      dd::optional_ptr<dd::FileOpener>) override {
    Refuse(path);
  }
  bool SupportsGlobExtended() const override { return true; }

 private:
  bool Guarded(const std::string& path) const {
    for (auto& g : locations_)
      if (ExchangeLocationCovers(g, path)) return true;
    // A glob whose fixed part lies above the location but names it ("/data/**" over "/data/exchange"): its matches
    // inside the location are refused when opened; listing names alone are random.
    return false;
  }
  [[noreturn]] void Refuse(const std::string& path) const {
    throw dd::PermissionException("%s is inside the cluster exchange's object location: those objects are internal to "
                                  "the cluster, and no statement may read, list or write them",
                                  path);
  }
  std::vector<std::string> locations_;
};

}  // namespace

void GuardExchangeLocation(dd::DatabaseInstance& database, const std::string& location) {
  auto& vfs = dd::FileSystem::GetFileSystem(database);
  for (auto& name : vfs.ListSubSystems())
    if (name == "HardchargerExchangeObjects") return;
  // Ours first: the virtual file system takes the first sub-system that claims a path manually, and the server's
  // own guard of local files claims every local path when sensitive paths are blocked. Re-register those after.
  std::vector<dd::unique_ptr<dd::FileSystem>> after;
  for (auto& name : vfs.ListSubSystems()) {
    if (name == "HardchargerPrivateFiles") {
      auto fs = vfs.ExtractSubSystem(name);
      if (fs) after.push_back(std::move(fs));
    }
  }
  vfs.RegisterSubSystem(dd::make_uniq<ExchangeLocationGuard>(std::vector<std::string>{location}));
  for (auto& fs : after) vfs.RegisterSubSystem(std::move(fs));
}

}  // namespace hardcharger::exchange
