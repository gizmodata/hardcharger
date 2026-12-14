#include "sql_functions.hpp"
#include "local_cluster.hpp"

#include <arrow/api.h>
#include <arrow/compute/api.h>
#include <arrow/c/bridge.h>

#include <boost/json.hpp>

#include <algorithm>
#include <thread>
#include <deque>
#include <charconv>
#include <condition_variable>
#include <cstdio>
#include <cmath>
#include <set>
#include <sstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include <duckdb/parser/parser.hpp>

#include "duckdb_v2.hpp"
#include "engine.hpp"
#include "exchange_stage.hpp"
#include "instrumentation.hpp"
#include "chargewire/client.hpp"
#include "cluster.hpp"
#include "cluster_memory.hpp"
#include "plan/cost.hpp"
#include "cluster_ndv.hpp"
#include "cluster_placement.hpp"
#include "cluster_runtime_filter.hpp"
#include "login_guard.hpp"
#include "runtime.hpp"
#include "authz/authz.hpp"
#include "platform.hpp"
#include "settings.hpp"
#include "sql_text.hpp"
#include "version.hpp"
#include "chargewire/server.hpp"

namespace hardcharger {

namespace {

using chargewire_duckdb::Call;
using chargewire_duckdb::Str;
using chargewire::Error;
using chargewire::ErrorCode;

using ScalarFunction = chargewire_duckdb::Owned<duckdb_v2_scalar_function_handle, duckdb_v2_scalar_function_destroy>;
using TableFunction = chargewire_duckdb::Owned<duckdb_v2_table_function_handle, duckdb_v2_table_function_destroy>;
using ArrowImporter = chargewire_duckdb::Owned<duckdb_v2_arrow_importer_handle, duckdb_v2_arrow_importer_destroy>;
using Schema = chargewire_duckdb::Owned<duckdb_v2_schema_handle, duckdb_v2_schema_destroy>;

constexpr idx_t kChunkRows = 2048;

// Callbacks run inside DuckDB: errors go through the slot DuckDB hands over.
template <typename Fn>
void Guarded(duckdb_v2_error_info_handle* err, Fn&& fn) {
  try {
    fn();
  } catch (const Error& e) {
    duckdb_v2_error_info_set_code(*err, e.code() == ErrorCode::kPermissionDenied
                                            ? DUCKDB_V2_ERROR_CONFIGURATION_PERMISSION
                                            : DUCKDB_V2_ERROR_INPUT_INVALID);
    const duckdb_v2_str text = Str(e.what());
    duckdb_v2_error_info_set_text(*err, &text);
  } catch (const std::exception& e) {
    duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
    const duckdb_v2_str text = Str(e.what());
    duckdb_v2_error_info_set_text(*err, &text);
  }
}

chargewire_duckdb::LogicalType Type(duckdb_v2_factory_handle factory, std::string_view name) {
  chargewire_duckdb::LogicalType type;
  const duckdb_v2_str text = Str(name);
  Call([&](auto* e) { return duckdb_v2_factory_create_type_from_text(factory, &text, type.out(), e); });
  return type;
}

// ---- Scalar functions of the session context ----

// A value known when the statement is bound: text (or NULL), or a boolean.
struct ContextValue {
  std::optional<std::string> text;
  std::optional<bool> boolean;
  std::optional<int64_t> integer;
  // The value is the node's that runs the row, not known where the statement is planned:
  // evaluating it fails, so the optimizer keeps the call (constant folding gives up) and
  // the SQL written for the nodes asks each node.
  bool elsewhere = false;
};

struct ScalarSpec {
  Runtime* runtime;
  std::function<ContextValue(Runtime&, const Session*)> value;
};

void ScalarBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_scalar_function_bind_info_handle result,
                duckdb_v2_context_handle, duckdb_v2_error_info_handle* err) {
  Guarded(err, [&] {
    void* user = nullptr;
    Call([&](auto* e) { return duckdb_v2_function_bind_get_user_data(info, &user, e); });
    const auto& spec = *static_cast<ScalarSpec*>(user);
    auto value = std::make_unique<ContextValue>(spec.value(*spec.runtime, CurrentSession()));
    duckdb_v2_opaque data{value.release(), [](void* p) { delete static_cast<ContextValue*>(p); },
                          [](void* a, void* b) {
                            const auto& x = *static_cast<const ContextValue*>(a);
                            const auto& y = *static_cast<const ContextValue*>(b);
                            return x.text == y.text && x.boolean == y.boolean && x.elsewhere == y.elsewhere;
                          }};
    Call([&](auto* e) { return duckdb_v2_scalar_function_bind_set_bind_data(result, &data, e); });
  });
}

void ScalarExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                duckdb_v2_error_info_handle* err) {
  Guarded(err, [&] {
    void* data = nullptr;
    Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_bind_data(info, &data, e); });
    const auto& value = *static_cast<const ContextValue*>(data);
    if (value.elsewhere) throw std::runtime_error("this value is the node's that runs the statement");
    duckdb_v2_factory_handle factory = nullptr;
    Call([&](auto* e) { return duckdb_v2_context_get_factory(context, &factory, e); });
    chargewire_duckdb::Value out;
    if (value.boolean) {
      Call([&](auto* e) { return duckdb_v2_value_create_bool(factory, *value.boolean, out.out(), e); });
    } else if (value.integer) {
      Call([&](auto* e) { return duckdb_v2_value_create_bigint(factory, *value.integer, out.out(), e); });
    } else if (value.text) {
      const duckdb_v2_str text = Str(*value.text);
      Call([&](auto* e) { return duckdb_v2_value_create_varchar(factory, &text, out.out(), e); });
    } else {
      auto type = Type(factory, "VARCHAR");
      Call([&](auto* e) { return duckdb_v2_value_create_null(factory, type.get(), out.out(), e); });
    }
    idx_t rows = 0;
    Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_row_count(info, &rows, e); });
    duckdb_v2_vector_handle vector = nullptr;
    Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_result(info, &vector, e); });
    Call([&](auto* e) { return duckdb_v2_vector_make_constant(vector, out.get(), rows, e); });
  });
}

void RegisterScalar(duckdb_v2_connection_handle connection, duckdb_v2_factory_handle factory, Runtime& runtime,
                    const std::string& name, std::string_view type,
                    std::function<ContextValue(Runtime&, const Session*)> value) {
  ScalarFunction function;
  Call([&](auto* e) { return duckdb_v2_scalar_function_create(factory, function.out(), e); });
  const duckdb_v2_str function_name = Str(name);
  Call([&](auto* e) { return duckdb_v2_scalar_function_set_name(function.get(), &function_name, e); });
  duckdb_v2_function_signature_handle signature = nullptr;
  Call([&](auto* e) { return duckdb_v2_scalar_function_get_signature(function.get(), &signature, e); });
  auto return_type = Type(factory, type);
  Call([&](auto* e) { return duckdb_v2_function_signature_set_return_type(signature, return_type.get(), e); });
  // Same answer for the whole statement, but not across statements (a prepared
  // statement may outlive a SET that changes it).
  Call([&](auto* e) {
    return duckdb_v2_scalar_function_set_property(function.get(), DUCKDB_V2_FUNCTION_PROPERTY_STABILITY,
                                                  DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_CONSISTENT_WITHIN_QUERY, e);
  });
  auto spec = std::make_unique<ScalarSpec>(ScalarSpec{&runtime, std::move(value)});
  duckdb_v2_opaque user{spec.release(), [](void* p) { delete static_cast<ScalarSpec*>(p); }, nullptr};
  Call([&](auto* e) { return duckdb_v2_scalar_function_set_user_data(function.get(), &user, e); });
  Call([&](auto* e) { return duckdb_v2_scalar_function_set_bind_callback(function.get(), ScalarBind, e); });
  Call([&](auto* e) { return duckdb_v2_scalar_function_set_exec_callback(function.get(), ScalarExec, e); });
  Call([&](auto* e) { return duckdb_v2_connection_register_scalar_function(connection, function.get(), e); });
}

// ---- is_role_active(name), session_attribute(name) ----
//
// What a row or masking policy's calls answer, for the session binding the statement (a
// store user's prepared statement is bound again once SET ROLE or the store changed).
// Outside a client session: NULL.

struct PolicyContextBinding {
  bool session = false;
  authz::SessionPolicyContext answers;
};

enum class PolicyContextFunction { kIsRoleActive, kSessionAttribute };

void PolicyContextBind(duckdb_v2_function_bind_info_handle, duckdb_v2_scalar_function_bind_info_handle result,
                       duckdb_v2_context_handle, duckdb_v2_error_info_handle* err) {
  Guarded(err, [&] {
    auto binding = std::make_unique<PolicyContextBinding>();
    if (const Session* session = CurrentSession()) {
      binding->session = true;
      binding->answers = session->policy_context();
    }
    duckdb_v2_opaque data{binding.release(), [](void* p) { delete static_cast<PolicyContextBinding*>(p); },
                          [](void* a, void* b) {
                            const auto& x = *static_cast<const PolicyContextBinding*>(a);
                            const auto& y = *static_cast<const PolicyContextBinding*>(b);
                            return x.session == y.session && x.answers == y.answers;
                          }};
    Call([&](auto* e) { return duckdb_v2_scalar_function_bind_set_bind_data(result, &data, e); });
  });
}

void PolicyContextExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                       duckdb_v2_error_info_handle* err, PolicyContextFunction function) {
  Guarded(err, [&] {
    void* data = nullptr;
    Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_bind_data(info, &data, e); });
    const auto& binding = *static_cast<const PolicyContextBinding*>(data);
    duckdb_v2_factory_handle factory = nullptr;
    Call([&](auto* e) { return duckdb_v2_context_get_factory(context, &factory, e); });
    idx_t rows = 0;
    Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_row_count(info, &rows, e); });
    duckdb_v2_vector_handle input = nullptr;
    Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_arg(info, 0, &input, e); });
    duckdb_v2_vector_handle output = nullptr;
    Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_result(info, &output, e); });
    auto type = Type(factory, function == PolicyContextFunction::kIsRoleActive ? "BOOLEAN" : "VARCHAR");
    Call([&](auto* e) { return duckdb_v2_vector_set_size(output, rows, e); });  // written row by row
    for (idx_t row = 0; row < rows; row++) {
      chargewire_duckdb::Value in;
      Call([&](auto* e) { return duckdb_v2_vector_get_value(input, row, in.out(), e); });
      bool null = true;
      Call([&](auto* e) { return duckdb_v2_value_is_null(in.get(), &null, e); });
      std::optional<std::string> name;
      if (!null) {
        duckdb_v2_str text{};
        Call([&](auto* e) { return duckdb_v2_value_get_varchar(in.get(), &text, e); });
        name = std::string(text.ptr, text.len);
      }
      chargewire_duckdb::Value out;
      std::optional<std::string> attribute;
      if (name && binding.session && function == PolicyContextFunction::kSessionAttribute) {
        attribute = binding.answers.Attribute(*name);
      }
      if (!name || !binding.session || (function == PolicyContextFunction::kSessionAttribute && !attribute)) {
        Call([&](auto* e) { return duckdb_v2_value_create_null(factory, type.get(), out.out(), e); });
      } else if (function == PolicyContextFunction::kIsRoleActive) {
        const bool active = binding.answers.RoleActive(*name);
        Call([&](auto* e) { return duckdb_v2_value_create_bool(factory, active, out.out(), e); });
      } else {
        const duckdb_v2_str text = Str(*attribute);
        Call([&](auto* e) { return duckdb_v2_value_create_varchar(factory, &text, out.out(), e); });
      }
      Call([&](auto* e) { return duckdb_v2_vector_set_value(output, row, out.get(), e); });
    }
  });
}

void IsRoleActiveExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                      duckdb_v2_error_info_handle* err) {
  PolicyContextExec(info, context, err, PolicyContextFunction::kIsRoleActive);
}
void SessionAttributeExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                          duckdb_v2_error_info_handle* err) {
  PolicyContextExec(info, context, err, PolicyContextFunction::kSessionAttribute);
}

void RegisterPolicyContextFunction(duckdb_v2_connection_handle connection, duckdb_v2_factory_handle factory,
                                   PolicyContextFunction which) {
  ScalarFunction function;
  Call([&](auto* e) { return duckdb_v2_scalar_function_create(factory, function.out(), e); });
  const bool role = which == PolicyContextFunction::kIsRoleActive;
  const duckdb_v2_str function_name = Str(role ? "is_role_active" : "session_attribute");
  Call([&](auto* e) { return duckdb_v2_scalar_function_set_name(function.get(), &function_name, e); });
  duckdb_v2_function_signature_handle signature = nullptr;
  Call([&](auto* e) { return duckdb_v2_scalar_function_get_signature(function.get(), &signature, e); });
  auto varchar = Type(factory, "VARCHAR");
  const duckdb_v2_identifier_t parameter = Str("name");
  Call([&](auto* e) {
    return duckdb_v2_function_signature_add_parameter(signature, &parameter, varchar.get(), nullptr,
                                                      DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY, e);
  });
  auto return_type = Type(factory, role ? "BOOLEAN" : "VARCHAR");
  Call([&](auto* e) { return duckdb_v2_function_signature_set_return_type(signature, return_type.get(), e); });
  // Same answer for the whole statement, but not across statements (as HARDCHARGER_USER()).
  Call([&](auto* e) {
    return duckdb_v2_scalar_function_set_property(function.get(), DUCKDB_V2_FUNCTION_PROPERTY_STABILITY,
                                                  DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_CONSISTENT_WITHIN_QUERY, e);
  });
  // NULL in, NULL out, handled by the function itself (NULL outside a client session too).
  Call([&](auto* e) {
    return duckdb_v2_scalar_function_set_property(function.get(), DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING,
                                                  DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING_SPECIAL, e);
  });
  Call([&](auto* e) { return duckdb_v2_scalar_function_set_bind_callback(function.get(), PolicyContextBind, e); });
  Call([&](auto* e) {
    return duckdb_v2_scalar_function_set_exec_callback(function.get(), role ? IsRoleActiveExec : SessionAttributeExec,
                                                       e);
  });
  Call([&](auto* e) { return duckdb_v2_connection_register_scalar_function(connection, function.get(), e); });
}

// ---- Table functions over Arrow batches, built for each execution ----

// A table function's arguments: its optional VARCHAR parameters, in order (nullopt: NULL).
using TableArgs = std::vector<std::optional<std::string>>;
using TableProvider = std::function<std::shared_ptr<arrow::RecordBatch>(Runtime&, const Session*, const TableArgs&)>;
// A table function whose rows arrive over time (a stage read as its producer appends to
// it): the reader is pulled from as DuckDB asks for chunks, never read whole first.
using TableStreamProvider = std::function<std::shared_ptr<arrow::RecordBatchReader>(
    Runtime&, const Session*, const TableArgs&, std::optional<int64_t>*, const boost::json::value&)>;

struct TableSpec {
  Runtime* runtime;
  TableProvider rows;
  TableStreamProvider stream;  // one of the two
  std::string name;
  // A stream whose rows have no order (the batches of several nodes, as they arrive), read by
  // as many of DuckDB's threads as the statement has: one thread over a gather is the one
  // thread every operator above it gets, up to the next pipeline breaker (TPC-DS Q67 at SF1000:
  // its ROLLUP over 578M gathered rows took 300 s on one thread, 86 s when one node ran it all).
  bool parallel = false;
};

struct TableBinding {
  Session* session;  // the session that bound the statement (null outside a client session)
  TableArgs args;
  // A later scan of this same binding belongs to the attempt that bound it,
  // even if its cursor outlives the session's current execution.
  boost::json::value admission;
  // The rows the bind produced, for the first scan to take (a function that does real work,
  // such as running fragments across the cluster, runs once per statement). A later scan
  // of the same binding (a prepared statement run again) produces fresh rows.
  mutable std::mutex mutex;
  mutable std::shared_ptr<arrow::RecordBatch> bound_rows;
  mutable std::shared_ptr<arrow::RecordBatchReader> bound_stream;  // a streaming function's
};

// The call's arguments, as the bind callback sees them.
TableArgs ArgumentsOf(duckdb_v2_function_bind_info_handle info) {
  idx_t count = 0;
  Call([&](auto* e) { return duckdb_v2_function_bind_get_arg_count(info, &count, nullptr, nullptr, nullptr, e); });
  TableArgs args;
  for (idx_t i = 0; i < count; i++) {
    chargewire_duckdb::Value value;
    Call([&](auto* e) { return duckdb_v2_function_bind_get_arg_value(info, i, value.out(), e); });
    bool is_null = true;
    Call([&](auto* e) { return duckdb_v2_value_is_null(value.get(), &is_null, e); });
    if (is_null) {
      args.emplace_back();
      continue;
    }
    duckdb_v2_str text{};
    Call([&](auto* e) { return duckdb_v2_value_get_varchar(value.get(), &text, e); });
    args.emplace_back(chargewire_duckdb::ToString(text));
  }
  return args;
}

struct TableScan {
  ArrowArrayStream stream{};
  ArrowImporter importer;
  bool input_finished = false;
  ~TableScan() {
    importer.reset();
    if (stream.release != nullptr) stream.release(&stream);
  }
};

// Opens a scan of `reader`: an Arrow stream over it and the importer that turns it into chunks.
std::unique_ptr<TableScan> OpenScan(const std::shared_ptr<arrow::RecordBatchReader>& reader,
                                    duckdb_v2_context_handle context) {
  auto scan = std::make_unique<TableScan>();
  if (auto status = arrow::ExportRecordBatchReader(reader, &scan->stream); !status.ok()) {
    throw Error(ErrorCode::kInternalError, status.message());
  }
  ArrowSchema schema{};
  if (int code = scan->stream.get_schema(&scan->stream, &schema); code != 0) {
    throw Error(ErrorCode::kInternalError, "cannot read the table's schema");
  }
  try {
    Call([&](auto* e) {
      return duckdb_v2_arrow_importer_create(context, &schema, kChunkRows, scan->importer.out(), e);
    });
  } catch (...) {
    schema.release(&schema);
    throw;
  }
  schema.release(&schema);
  return scan;
}
std::unique_ptr<TableScan> OpenScan(const std::shared_ptr<arrow::RecordBatch>& batch, duckdb_v2_context_handle context) {
  auto reader = arrow::RecordBatchReader::Make({batch}, batch->schema());
  if (!reader.ok()) throw Error(ErrorCode::kInternalError, reader.status().message());
  return OpenScan(*reader, context);
}

// Bind only names the columns. The rows are read again for every execution (TableInit): a
// prepared statement is bound once and may run many times, and each run must see the rows
// as they are then, from the start.
void TableBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_table_function_bind_info_handle result,
               duckdb_v2_context_handle context, duckdb_v2_error_info_handle* err) {
  Guarded(err, [&] {
    void* user = nullptr;
    Call([&](auto* e) { return duckdb_v2_function_bind_get_user_data(info, &user, e); });
    const auto& spec = *static_cast<TableSpec*>(user);
    // Bound to be planned across the nodes, not to run: the function answers when it is
    // bound, and the statement is bound again when it runs (cluster_placement.hpp).
    if (PlanningBind::Active()) PlanningBind::Refuse(spec.name);
    auto binding = std::make_unique<TableBinding>();
    binding->session = CurrentSession();
    binding->args = ArgumentsOf(info);
    std::unique_ptr<TableScan> scan;
    if (spec.stream) {
      // A streaming function: its reader is kept for the first scan; the columns come
      // from its schema alone (nothing is read at bind).
      std::optional<int64_t> cardinality;
      if (binding->session) binding->admission = binding->session->WorkerAdmission();
      auto reader = spec.stream(*spec.runtime, binding->session, binding->args, &cardinality, binding->admission);
      if (cardinality) {
        // A prepared scan can be executed again. Only use the observed count for costing.
        Call([&](auto* e) { return duckdb_v2_table_function_bind_set_cardinality(result, *cardinality, false, e); });
      }
      binding->bound_stream = reader;
      auto shape = arrow::RecordBatchReader::Make({}, reader->schema());
      if (!shape.ok()) throw Error(ErrorCode::kInternalError, shape.status().message());
      scan = OpenScan(*shape, context);
    } else {
      auto batch = spec.rows(*spec.runtime, binding->session, binding->args);
      binding->bound_rows = batch;
      scan = OpenScan(batch, context);
    }
    Schema columns;
    Call([&](auto* e) { return duckdb_v2_arrow_importer_get_schema(scan->importer.get(), columns.out(), e); });
    idx_t count = 0;
    Call([&](auto* e) { return duckdb_v2_schema_get_count(columns.get(), &count, e); });
    for (idx_t i = 0; i < count; i++) {
      duckdb_v2_identifier_t name{};
      duckdb_v2_logical_type_handle type = nullptr;  // borrowed from the schema: not ours to destroy
      Call([&](auto* e) { return duckdb_v2_schema_get_field(columns.get(), i, &name, &type, e); });
      Call([&](auto* e) { return duckdb_v2_table_function_bind_add_result_column(result, &name, type, e); });
    }
    if (spec.parallel) {
      Call([&](auto* e) { return duckdb_v2_table_function_bind_set_order_preservation(result, DUCKDB_V2_ORDER_PRESERVATION_NO_ORDER, e); });
    }
    // Execution runs outside the session's scope (results stream after the engine call
    // returns, on DuckDB's threads): it reads the rows for the session that bound it, which
    // outlives its statements.
    duckdb_v2_opaque data{binding.release(), [](void* p) { delete static_cast<TableBinding*>(p); }, nullptr};
    Call([&](auto* e) { return duckdb_v2_function_bind_set_bind_data(info, &data, e); });
  });
}

void TableInit(duckdb_v2_table_function_init_global_info_handle info, duckdb_v2_context_handle context,
               duckdb_v2_error_info_handle* err) {
  Guarded(err, [&] {
    void* user = nullptr;
    Call([&](auto* e) { return duckdb_v2_table_function_init_global_get_user_data(info, &user, e); });
    const auto& spec = *static_cast<TableSpec*>(user);
    void* bound = nullptr;
    Call([&](auto* e) { return duckdb_v2_table_function_init_global_get_bind_data(info, &bound, e); });
    const auto& binding = *static_cast<TableBinding*>(bound);
    std::unique_ptr<TableScan> scan;
    if (spec.stream) {
      std::shared_ptr<arrow::RecordBatchReader> stream;
      {
        std::lock_guard lock(binding.mutex);
        stream = std::move(binding.bound_stream);
        binding.bound_stream.reset();
      }
      if (!stream) stream = spec.stream(*spec.runtime, binding.session, binding.args, nullptr, binding.admission);
      scan = OpenScan(stream, context);
    } else {
      std::shared_ptr<arrow::RecordBatch> rows;
      {
        std::lock_guard lock(binding.mutex);
        rows = std::move(binding.bound_rows);
        binding.bound_rows.reset();
      }
      if (!rows) rows = spec.rows(*spec.runtime, binding.session, binding.args);
      scan = OpenScan(rows, context);
    }
    duckdb_v2_opaque state{scan.release(), [](void* p) { delete static_cast<TableScan*>(p); }, nullptr};
    Call([&](auto* e) { return duckdb_v2_table_function_init_global_set_global_state(info, &state, e); });
  });
}

void TableExec(duckdb_v2_table_function_exec_info_handle info, duckdb_v2_context_handle,
               duckdb_v2_error_info_handle* err) {
  Guarded(err, [&] {
    void* data = nullptr;
    Call([&](auto* e) { return duckdb_v2_table_function_exec_get_global_state(info, &data, e); });
    auto& scan = *static_cast<TableScan*>(data);
    duckdb_v2_data_chunk_handle output = nullptr;
    Call([&](auto* e) { return duckdb_v2_table_function_exec_get_output_chunk(info, &output, e); });
    for (;;) {
      chargewire_duckdb::DataChunk chunk;
      Call([&](auto* e) { return duckdb_v2_arrow_importer_next_chunk(scan.importer.get(), chunk.out(), e); });
      duckdb_v2_vector_handle first = nullptr;
      Call([&](auto* e) { return duckdb_v2_data_chunk_get_vector(output, 0, &first, e); });
      if (chunk) {
        idx_t vectors = 0;
        idx_t rows = 0;
        Call([&](auto* e) { return duckdb_v2_data_chunk_get_vector_count(chunk.get(), &vectors, e); });
        Call([&](auto* e) { return duckdb_v2_data_chunk_get_size(chunk.get(), &rows, e); });
        for (idx_t i = 0; i < vectors; i++) {
          duckdb_v2_vector_handle source = nullptr;
          duckdb_v2_vector_handle target = nullptr;
          Call([&](auto* e) { return duckdb_v2_data_chunk_get_vector(chunk.get(), i, &source, e); });
          Call([&](auto* e) { return duckdb_v2_data_chunk_get_vector(output, i, &target, e); });
          Call([&](auto* e) { return duckdb_v2_vector_reference(target, source, e); });
        }
        Call([&](auto* e) { return duckdb_v2_vector_set_size(first, rows, e); });
        return;
      }
      if (scan.input_finished) {
        Call([&](auto* e) { return duckdb_v2_vector_set_size(first, 0, e); });
        return;
      }
      ArrowArray array{};
      if (int code = scan.stream.get_next(&scan.stream, &array); code != 0) {
        // The stream's own words (a node's share that failed, a share let go): the whole
        // reason, never just that it failed.
        const char* why = scan.stream.get_last_error ? scan.stream.get_last_error(&scan.stream) : nullptr;
        throw Error(ErrorCode::kExecutionError, why != nullptr && *why != '\0' ? std::string(why) : "cannot read the table's rows");
      }
      if (array.release == nullptr) {
        scan.input_finished = true;
        Call([&](auto* e) { return duckdb_v2_arrow_importer_append(scan.importer.get(), nullptr, false, true, e); });
      } else {
        Call([&](auto* e) { return duckdb_v2_arrow_importer_append(scan.importer.get(), &array, true, false, e); });
        if (array.release != nullptr) array.release(&array);
      }
    }
  });
}

// ---- A streaming table read by many threads (TableSpec::parallel) ----

// The stream, shared by the threads: each takes the next batch under the lock and turns it
// into chunks on its own (ParallelLocal).
struct ParallelScan {
  std::shared_ptr<arrow::RecordBatchReader> reader;
  std::mutex mutex;
  bool finished = false;
};
struct ParallelLocal {
  ArrowImporter importer;
  bool input_finished = false;
};


void ParallelInit(duckdb_v2_table_function_init_global_info_handle info, duckdb_v2_context_handle, duckdb_v2_error_info_handle* err) {
  Guarded(err, [&] {
    void* user = nullptr;
    Call([&](auto* e) { return duckdb_v2_table_function_init_global_get_user_data(info, &user, e); });
    const auto& spec = *static_cast<TableSpec*>(user);
    void* bound = nullptr;
    Call([&](auto* e) { return duckdb_v2_table_function_init_global_get_bind_data(info, &bound, e); });
    const auto& binding = *static_cast<TableBinding*>(bound);
    auto scan = std::make_unique<ParallelScan>();
    {
      std::lock_guard lock(binding.mutex);
      scan->reader = std::move(binding.bound_stream);
      binding.bound_stream.reset();
    }
    if (!scan->reader) scan->reader = spec.stream(*spec.runtime, binding.session, binding.args, nullptr, binding.admission);
    duckdb_v2_opaque state{scan.release(), [](void* p) { delete static_cast<ParallelScan*>(p); }, nullptr};
    Call([&](auto* e) { return duckdb_v2_table_function_init_global_set_global_state(info, &state, e); });
    // A quarter of the node's threads (plan::GatherThreads, which the placement costs with).
    const int threads = spec.runtime->engine_instance ? EngineThreads(spec.runtime->engine_instance) : 1;
    const auto readers = static_cast<idx_t>(plan::GatherThreads(threads));
    Call([&](auto* e) { return duckdb_v2_table_function_init_global_set_max_threads(info, readers, e); });
  });
}

void ParallelLocalInit(duckdb_v2_table_function_init_local_info_handle info, duckdb_v2_context_handle context,
                       duckdb_v2_error_info_handle* err) {
  Guarded(err, [&] {
    void* global = nullptr;
    Call([&](auto* e) { return duckdb_v2_table_function_init_local_get_global_state(info, &global, e); });
    const auto& scan = *static_cast<ParallelScan*>(global);
    auto local = std::make_unique<ParallelLocal>();
    ArrowSchema schema{};
    if (auto status = arrow::ExportSchema(*scan.reader->schema(), &schema); !status.ok()) {
      throw Error(ErrorCode::kInternalError, status.message());
    }
    try {
      Call([&](auto* e) { return duckdb_v2_arrow_importer_create(context, &schema, kChunkRows, local->importer.out(), e); });
    } catch (...) {
      schema.release(&schema);
      throw;
    }
    schema.release(&schema);
    duckdb_v2_opaque state{local.release(), [](void* p) { delete static_cast<ParallelLocal*>(p); }, nullptr};
    Call([&](auto* e) { return duckdb_v2_table_function_init_local_set_local_state(info, &state, e); });
  });
}

void ParallelExec(duckdb_v2_table_function_exec_info_handle info, duckdb_v2_context_handle, duckdb_v2_error_info_handle* err) {
  Guarded(err, [&] {
    void* global = nullptr;
    Call([&](auto* e) { return duckdb_v2_table_function_exec_get_global_state(info, &global, e); });
    auto& scan = *static_cast<ParallelScan*>(global);
    void* state = nullptr;
    Call([&](auto* e) { return duckdb_v2_table_function_exec_get_local_state(info, &state, e); });
    auto& local = *static_cast<ParallelLocal*>(state);
    duckdb_v2_data_chunk_handle output = nullptr;
    Call([&](auto* e) { return duckdb_v2_table_function_exec_get_output_chunk(info, &output, e); });
    for (;;) {
      chargewire_duckdb::DataChunk chunk;
      Call([&](auto* e) { return duckdb_v2_arrow_importer_next_chunk(local.importer.get(), chunk.out(), e); });
      duckdb_v2_vector_handle first = nullptr;
      Call([&](auto* e) { return duckdb_v2_data_chunk_get_vector(output, 0, &first, e); });
      if (chunk) {
        idx_t vectors = 0;
        idx_t rows = 0;
        Call([&](auto* e) { return duckdb_v2_data_chunk_get_vector_count(chunk.get(), &vectors, e); });
        Call([&](auto* e) { return duckdb_v2_data_chunk_get_size(chunk.get(), &rows, e); });
        for (idx_t i = 0; i < vectors; i++) {
          duckdb_v2_vector_handle source = nullptr;
          duckdb_v2_vector_handle target = nullptr;
          Call([&](auto* e) { return duckdb_v2_data_chunk_get_vector(chunk.get(), i, &source, e); });
          Call([&](auto* e) { return duckdb_v2_data_chunk_get_vector(output, i, &target, e); });
          Call([&](auto* e) { return duckdb_v2_vector_reference(target, source, e); });
        }
        Call([&](auto* e) { return duckdb_v2_vector_set_size(first, rows, e); });
        return;
      }
      if (local.input_finished) {
        Call([&](auto* e) { return duckdb_v2_vector_set_size(first, 0, e); });
        return;
      }
      std::shared_ptr<arrow::RecordBatch> batch;
      {
        std::lock_guard lock(scan.mutex);
        if (!scan.finished) {
          // The stream's own words (a node's share that failed, a share let go): the whole
          // reason, never just that it failed. Every thread after it sees the stream ended.
          auto status = scan.reader->ReadNext(&batch);
          if (!status.ok()) {
            scan.finished = true;
            throw Error(ErrorCode::kExecutionError, status.message().empty() ? "cannot read the table's rows" : status.message());
          }
          if (!batch) scan.finished = true;
        }
      }
      if (!batch) {
        local.input_finished = true;
        Call([&](auto* e) { return duckdb_v2_arrow_importer_append(local.importer.get(), nullptr, false, true, e); });
        continue;
      }
      ArrowArray array{};
      if (auto status = arrow::ExportRecordBatch(*batch, &array); !status.ok()) {
        throw Error(ErrorCode::kInternalError, status.message());
      }
      batch.reset();
      Call([&](auto* e) { return duckdb_v2_arrow_importer_append(local.importer.get(), &array, true, false, e); });
      if (array.release != nullptr) array.release(&array);
    }
  });
}

// `parameters`: optional VARCHAR parameters (default NULL), passed by position or name.
void RegisterTableSpec(duckdb_v2_connection_handle connection, duckdb_v2_factory_handle factory, const std::string& name,
                       std::unique_ptr<TableSpec> spec, const std::vector<std::string>& parameters) {
  spec->name = name;
  const bool spec_parallel = spec->parallel && spec->stream;
  TableFunction function;
  Call([&](auto* e) { return duckdb_v2_table_function_create(factory, function.out(), e); });
  const duckdb_v2_str function_name = Str(name);
  Call([&](auto* e) { return duckdb_v2_table_function_set_name(function.get(), &function_name, e); });
  if (!parameters.empty()) {
    duckdb_v2_function_signature_handle signature = nullptr;
    Call([&](auto* e) { return duckdb_v2_table_function_get_signature(function.get(), &signature, e); });
    auto varchar = Type(factory, "VARCHAR");
    for (const auto& parameter : parameters) {
      chargewire_duckdb::Value null;
      Call([&](auto* e) { return duckdb_v2_value_create_null(factory, varchar.get(), null.out(), e); });
      const duckdb_v2_identifier_t parameter_name = Str(parameter);
      Call([&](auto* e) {
        return duckdb_v2_function_signature_add_parameter(signature, &parameter_name, varchar.get(), null.get(),
                                                          DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD, e);
      });
    }
  }
  duckdb_v2_opaque user{spec.release(), [](void* p) { delete static_cast<TableSpec*>(p); }, nullptr};
  Call([&](auto* e) { return duckdb_v2_table_function_set_user_data(function.get(), &user, e); });
  Call([&](auto* e) { return duckdb_v2_table_function_set_bind_callback(function.get(), TableBind, e); });
  if (spec_parallel) {
    Call([&](auto* e) { return duckdb_v2_table_function_set_init_global_callback(function.get(), ParallelInit, e); });
    Call([&](auto* e) { return duckdb_v2_table_function_set_init_local_callback(function.get(), ParallelLocalInit, e); });
    Call([&](auto* e) { return duckdb_v2_table_function_set_exec_callback(function.get(), ParallelExec, e); });
  } else {
    Call([&](auto* e) { return duckdb_v2_table_function_set_init_global_callback(function.get(), TableInit, e); });
    Call([&](auto* e) { return duckdb_v2_table_function_set_exec_callback(function.get(), TableExec, e); });
  }
  Call([&](auto* e) { return duckdb_v2_connection_register_table_function(connection, function.get(), e); });
}
void RegisterTable(duckdb_v2_connection_handle connection, duckdb_v2_factory_handle factory, Runtime& runtime,
                   const std::string& name, TableProvider rows, const std::vector<std::string>& parameters = {}) {
  RegisterTableSpec(connection, factory, name, std::make_unique<TableSpec>(TableSpec{&runtime, std::move(rows), nullptr, {}}), parameters);
}
void RegisterStreamingTable(duckdb_v2_connection_handle connection, duckdb_v2_factory_handle factory, Runtime& runtime,
                            const std::string& name, TableStreamProvider stream, const std::vector<std::string>& parameters = {},
                            bool parallel = false) {
  RegisterTableSpec(connection, factory, name, std::make_unique<TableSpec>(TableSpec{&runtime, nullptr, std::move(stream), {}, parallel}),
                    parameters);
}

// (`function` a string_view: a std::string temporary made from a literal looked to GCC's
// -Wdangling-reference like what the returned reference might point into.)
const Session& RequireSession(const Session* session, std::string_view function) {
  if (session == nullptr) {
    throw Error(ErrorCode::kSqlError, std::string(function) + "() is only available in a client session");
  }
  return *session;
}

std::shared_ptr<arrow::RecordBatch> SessionsTable(Runtime& runtime, const Session& session) {
  arrow::StringBuilder id, user, role, method, client_ip;
  arrow::TimestampBuilder started(arrow::timestamp(arrow::TimeUnit::MICRO, "UTC"), arrow::default_memory_pool());
  arrow::BooleanBuilder running, current, client_is_local, system_admin;
  std::map<std::string, std::string> clients;
  for (chargewire::Server* server : {runtime.server, runtime.cluster_server}) {
    if (server == nullptr) continue;
    for (const auto& activity : server->Sessions()) clients.emplace(activity.session_id, ClientIpAddress(activity.client_address));
  }
  const auto local_addresses = LocalIpAddresses();
  // Unrestricted admins see every session (to KILL one); everyone else, a restricted
  // admin included, its own principal's (SeesSession).
  for (const auto& s : runtime.sessions.List(session)) {
    (void)id.Append(s.session_id);
    (void)user.Append(s.username);
    (void)role.Append(s.role);
    (void)method.Append(s.auth_method);
    (void)started.Append(s.started_at_us);
    (void)running.Append(s.running);
    (void)current.Append(s.session_id == session.id());
    (void)system_admin.Append(s.system_admin);
    const auto found = clients.find(s.session_id);
    if (found == clients.end() || found->second.empty()) {
      (void)client_ip.AppendNull();
      (void)client_is_local.AppendNull();
    } else {
      const auto& ip = found->second;
      boost::system::error_code ec;
      const auto address = boost::asio::ip::make_address(ip, ec);
      (void)client_ip.Append(ip);
      (void)client_is_local.Append((!ec && address.is_loopback()) ||
                                   std::find(local_addresses.begin(), local_addresses.end(), ip) != local_addresses.end());
    }
  }
  std::vector<std::shared_ptr<arrow::Array>> columns(10);
  (void)id.Finish(&columns[0]);
  (void)user.Finish(&columns[1]);
  (void)role.Finish(&columns[2]);
  (void)method.Finish(&columns[3]);
  (void)started.Finish(&columns[4]);
  (void)running.Finish(&columns[5]);
  (void)current.Finish(&columns[6]);
  (void)client_ip.Finish(&columns[7]);
  (void)client_is_local.Finish(&columns[8]);
  (void)system_admin.Finish(&columns[9]);
  auto schema = arrow::schema({arrow::field("session_id", arrow::utf8()), arrow::field("username", arrow::utf8()),
                               arrow::field("role", arrow::utf8()), arrow::field("auth_method", arrow::utf8()),
                               arrow::field("start_time", arrow::timestamp(arrow::TimeUnit::MICRO, "UTC")),
                               arrow::field("running", arrow::boolean()), arrow::field("is_current", arrow::boolean()),
                               arrow::field("client_ip", arrow::utf8()), arrow::field("client_is_local", arrow::boolean()),
                               // A store user's session acting as System Admin right now.
                               arrow::field("system_admin", arrow::boolean())});
  return arrow::RecordBatch::Make(schema, columns[0]->length(), columns);
}

std::shared_ptr<arrow::RecordBatch> MetricsTable(Runtime& runtime) {
  if (!runtime.metrics.enabled()) {
    throw Error(ErrorCode::kSqlError, "hardcharger_metrics() is disabled: start the server with enable_metrics");
  }
  auto map_type = arrow::map(arrow::utf8(), arrow::utf8());
  arrow::StringBuilder name;
  arrow::DoubleBuilder value;
  auto keys = std::make_shared<arrow::StringBuilder>();
  auto items = std::make_shared<arrow::StringBuilder>();
  arrow::MapBuilder labels(arrow::default_memory_pool(), keys, items, map_type);
  for (const auto& sample : runtime.metrics.Snapshot()) {
    (void)name.Append(sample.name);
    (void)value.Append(sample.value);
    (void)labels.Append();
    for (const auto& [k, v] : sample.labels) {
      (void)keys->Append(k);
      (void)items->Append(v);
    }
  }
  std::vector<std::shared_ptr<arrow::Array>> columns(3);
  (void)name.Finish(&columns[0]);
  (void)value.Finish(&columns[1]);
  (void)labels.Finish(&columns[2]);
  auto schema = arrow::schema({arrow::field("name", arrow::utf8()), arrow::field("value", arrow::float64()),
                               arrow::field("labels", map_type)});
  return arrow::RecordBatch::Make(schema, columns[0]->length(), columns);
}


// ---- hardcharger_active_connections() ----

using Micros = int64_t;  // since the epoch

Micros ToMicros(std::chrono::system_clock::time_point time) {
  return std::chrono::duration_cast<std::chrono::microseconds>(time.time_since_epoch()).count();
}

Micros NowMicros() { return ToMicros(std::chrono::system_clock::now()); }

std::shared_ptr<arrow::DataType> Timestamptz() { return arrow::timestamp(arrow::TimeUnit::MICRO, "UTC"); }

// One row, gathered under the session table's lock and built into arrays outside it.
struct ConnectionRow {
  std::string session_id, username, role, tenant, auth_method;
  bool system_admin = false;  // a store user's session acting as System Admin right now
  std::vector<std::pair<std::string, std::string>> tags;
  std::string transaction;
  bool busy = false;  // running a statement or an ingest (Hardcharger's side)
  Session::Activity activity;
  Micros session_started_at = 0;
  bool killed = false;
  bool is_current = false;
};

// A session's tags: the Chargewire session_tag option's keys, then SET hardcharger.session_tag's
// (which win). Text values as they are, any other value as JSON.
std::vector<std::pair<std::string, std::string>> SessionTags(const std::string& option, const std::string& setting) {
  std::map<std::string, std::string> tags;
  for (const auto& item : MergedSessionTags(option, setting)) {
    tags[std::string(item.key())] =
        item.value().is_string() ? std::string(item.value().as_string()) : boost::json::serialize(item.value());
  }
  return {tags.begin(), tags.end()};
}

// idle, queued, running, streaming, idle_in_transaction or idle_in_transaction_aborted.
std::string ConnectionState(const ConnectionRow& row, const chargewire::SessionActivity* sdk) {
  if (row.activity.queued_since_us != 0) return "queued";
  if (sdk != nullptr && !sdk->statement_id.empty()) {
    if (sdk->statement_state == "queued") return "queued";
    // Running until its first batch is out (an aggregate computes everything first), then
    // streaming: sending rows, as the engine produces them.
    if (sdk->statement_state == "running") {
      if (sdk->statement_batches > 0) return "streaming";
      // The transport starts its worker before Track acquires admission.
      return row.activity.statement_started_us != 0 ? "running" : "queued";
    }
    if (sdk->open_result_streams > 0) return "streaming";  // a finished result still being read
  }
  if (row.busy) return "running";
  if (row.transaction == "open") return "idle_in_transaction";
  if (row.transaction == "aborted") return "idle_in_transaction_aborted";
  return "idle";
}

std::shared_ptr<arrow::RecordBatch> ActiveConnectionsTable(Runtime& runtime, const Session& viewer) {
  // The transport's side first (connections, statements, results), then the engine's.
  std::map<std::string, chargewire::SessionActivity> transport;
  for (chargewire::Server* server : {runtime.server, runtime.cluster_server}) {
    if (server == nullptr) continue;
    for (auto& activity : server->Sessions()) transport.emplace(activity.session_id, std::move(activity));
  }
  std::vector<ConnectionRow> rows;
  runtime.sessions.ForEach([&](Session& s) {
    if (!SeesSession(viewer, s)) return;
    ConnectionRow row;
    row.session_id = s.id();
    row.username = s.principal().name;
    row.role = s.principal().role.empty() ? "user" : s.principal().role;
    row.tenant = s.tenant();
    row.system_admin = s.system_admin();
    row.auth_method = s.principal().auth_method.empty() ? "token" : s.principal().auth_method;
    row.transaction = std::string(chargewire::TransactionStateName(s.transaction()));
    row.activity = s.activity();
    row.busy = s.running() || row.activity.ingesting;
    row.tags = SessionTags(row.activity.session_tag_option, s.settings().session_tag);
    row.session_started_at = s.started_at_us();
    row.killed = s.killed();
    row.is_current = &s == &viewer;
    rows.push_back(std::move(row));
  });
  std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
    return a.session_started_at != b.session_started_at ? a.session_started_at < b.session_started_at
                                                        : a.session_id < b.session_id;
  });

  arrow::MemoryPool* pool = arrow::default_memory_pool();
  arrow::StringBuilder session_id, instance_id, cluster_id, username, role, tenant, auth_method, client_address,
      proxy_address, client_info, tls_version, certificate_identity, certificate_thumbprint, state, transaction,
      statement_id, statement, cancel_reason;
  auto tag_keys = std::make_shared<arrow::StringBuilder>();
  auto tag_values = std::make_shared<arrow::StringBuilder>();
  auto map_type = arrow::map(arrow::utf8(), arrow::utf8());
  arrow::MapBuilder session_tags(pool, tag_keys, tag_values, map_type);
  arrow::BooleanBuilder tls, token_certificate_bound, is_current, system_admin;
  arrow::TimestampBuilder statement_started_at(Timestamptz(), pool), queued_since(Timestamptz(), pool),
      session_started_at(Timestamptz(), pool), last_activity_at(Timestamptz(), pool);
  arrow::Int32Builder result_partitions, open_result_streams, open_ingest_parts, retained_results;
  arrow::Int64Builder retained_rows;
  auto text = [](arrow::StringBuilder& b, const std::string& v) { (void)(v.empty() ? b.AppendNull() : b.Append(v)); };
  auto when = [](arrow::TimestampBuilder& b, Micros v) { (void)(v == 0 ? b.AppendNull() : b.Append(v)); };
  const std::string& cluster = runtime.config.cluster_id;
  for (const auto& row : rows) {
    const auto found = transport.find(row.session_id);
    const chargewire::SessionActivity* sdk = found == transport.end() ? nullptr : &found->second;
    (void)session_id.Append(row.session_id);
    (void)instance_id.Append(runtime.instance_id);
    text(cluster_id, cluster);
    (void)username.Append(row.username);
    (void)role.Append(row.role);
    (void)system_admin.Append(row.system_admin);
    text(tenant, row.tenant);
    (void)auth_method.Append(row.auth_method);
    text(client_address, sdk ? sdk->client_address : "");
    text(proxy_address, sdk ? sdk->proxy_address : "");
    text(client_info, sdk ? sdk->user_agent : "");
    (void)session_tags.Append();
    for (const auto& [k, v] : row.tags) {
      (void)tag_keys->Append(k);
      (void)tag_values->Append(v);
    }
    (void)(sdk ? tls.Append(sdk->tls) : tls.AppendNull());
    text(tls_version, sdk ? sdk->tls_version : "");
    text(certificate_identity, sdk ? sdk->certificate_identity : "");
    text(certificate_thumbprint, sdk ? sdk->client_certificate_thumbprint : "");
    (void)(sdk ? token_certificate_bound.Append(sdk->token_certificate_bound) : token_certificate_bound.AppendNull());
    const auto connection_state = ConnectionState(row, sdk);
    (void)state.Append(connection_state);
    (void)transaction.Append(row.transaction);
    text(statement_id, sdk ? sdk->statement_id : "");
    text(statement, row.activity.statement);
    when(statement_started_at, row.activity.statement_started_us);
    Micros queued = row.activity.queued_since_us;
    if (queued == 0 && sdk && connection_state == "queued") queued = ToMicros(sdk->statement_submitted_at);
    when(queued_since, queued);
    when(session_started_at, row.session_started_at);
    when(last_activity_at, sdk ? ToMicros(sdk->last_request_at) : 0);
    // While a cancelled statement unwinds: why. A killed session says so until it is gone.
    std::string reason = sdk ? sdk->cancel_reason : "";
    if (reason.empty() && row.killed) reason = "killed";
    if (reason.empty() && row.busy) reason = row.activity.cancel_reason;
    text(cancel_reason, reason);
    (void)(sdk && sdk->result_partitions > 0 ? result_partitions.Append(sdk->result_partitions)
                                             : result_partitions.AppendNull());
    (void)open_result_streams.Append(sdk ? sdk->open_result_streams : 0);
    (void)open_ingest_parts.Append(sdk ? sdk->open_ingest_parts : 0);
    (void)retained_results.Append(sdk ? sdk->retained_results : 0);
    (void)retained_rows.Append(sdk ? sdk->retained_rows : 0);
    (void)is_current.Append(row.is_current);
  }
  std::vector<std::pair<std::string, arrow::ArrayBuilder*>> columns = {
      {"session_id", &session_id},
      {"instance_id", &instance_id},
      {"cluster_id", &cluster_id},
      {"username", &username},
      {"role", &role},
      {"tenant", &tenant},
      {"auth_method", &auth_method},
      {"client_address", &client_address},
      {"proxy_address", &proxy_address},
      {"client_info", &client_info},
      {"session_tags", &session_tags},
      {"tls", &tls},
      {"tls_version", &tls_version},
      {"certificate_identity", &certificate_identity},
      {"certificate_thumbprint", &certificate_thumbprint},
      {"token_certificate_bound", &token_certificate_bound},
      {"state", &state},
      {"transaction", &transaction},
      {"statement_id", &statement_id},
      {"statement", &statement},
      {"statement_started_at", &statement_started_at},
      {"queued_since", &queued_since},
      {"session_started_at", &session_started_at},
      {"last_activity_at", &last_activity_at},
      {"cancel_reason", &cancel_reason},
      {"result_partitions", &result_partitions},
      {"open_result_streams", &open_result_streams},
      {"open_ingest_parts", &open_ingest_parts},
      {"retained_results", &retained_results},
      {"retained_rows", &retained_rows},
      {"is_current", &is_current},
      // Last, so the columns before it keep their places: a store user's session acting as
      // System Admin right now.
      {"system_admin", &system_admin},
  };
  std::vector<std::shared_ptr<arrow::Field>> fields;
  std::vector<std::shared_ptr<arrow::Array>> arrays;
  for (auto& [name, builder] : columns) {
    std::shared_ptr<arrow::Array> array;
    (void)builder->Finish(&array);
    fields.push_back(arrow::field(name, array->type()));
    arrays.push_back(std::move(array));
  }
  return arrow::RecordBatch::Make(arrow::schema(fields), static_cast<int64_t>(rows.size()), arrays);
}

// ---- hardcharger_server_info() ----

std::string RbacStoreType(const Config& config) {
  if (config.rbac_store_uri.empty()) return "none";
  return authz::DuckDBStoreFile(config.rbac_store_uri).empty() ? "postgresql" : "duckdb";
}

// One row. Everyone sees what the server is (versions, ids, start time and uptime); the
// host, its listeners, TLS and access control are the unrestricted administrator's, NULL
// for everyone else.
std::shared_ptr<arrow::RecordBatch> ServerInfoTable(Runtime& runtime, const Session& viewer) {
  const InstanceInfo& i = runtime.instance_info;
  const Config& c = runtime.config;
  const bool full = viewer.full_admin();
  const Micros now = NowMicros();
  const Micros started = ToMicros(i.start_time);
  std::vector<std::shared_ptr<arrow::Field>> fields;
  std::vector<std::shared_ptr<arrow::Array>> arrays;
  auto add = [&](const std::string& name, std::shared_ptr<arrow::Array> array) {
    fields.push_back(arrow::field(name, array->type()));
    arrays.push_back(std::move(array));
  };
  auto text = [&](const std::string& name, const std::string& value, bool shown = true) {
    arrow::StringBuilder b;
    (void)(!shown || value.empty() ? b.AppendNull() : b.Append(value));
    std::shared_ptr<arrow::Array> a;
    (void)b.Finish(&a);
    add(name, a);
  };
  auto int32 = [&](const std::string& name, std::optional<int32_t> value, bool shown = true) {
    arrow::Int32Builder b;
    (void)(!shown || !value ? b.AppendNull() : b.Append(*value));
    std::shared_ptr<arrow::Array> a;
    (void)b.Finish(&a);
    add(name, a);
  };
  auto int64 = [&](const std::string& name, std::optional<int64_t> value, bool shown = true) {
    arrow::Int64Builder b;
    (void)(!shown || !value ? b.AppendNull() : b.Append(*value));
    std::shared_ptr<arrow::Array> a;
    (void)b.Finish(&a);
    add(name, a);
  };
  auto boolean = [&](const std::string& name, bool value, bool shown = true) {
    arrow::BooleanBuilder b;
    (void)(!shown ? b.AppendNull() : b.Append(value));
    std::shared_ptr<arrow::Array> a;
    (void)b.Finish(&a);
    add(name, a);
  };
  auto port = [](int64_t configured) { return configured > 0 ? std::optional<int32_t>(static_cast<int32_t>(configured)) : std::nullopt; };

  text("hardcharger_version", i.hardcharger_version);
  text("duckdb_version", i.duckdb_version);
  text("arrow_version", i.arrow_version);
  text("instance_id", i.instance_id);
  text("cluster_id", i.cluster_id);
  text("instance_tag", i.instance_tag);
  {
    arrow::TimestampBuilder b(Timestamptz(), arrow::default_memory_pool());
    (void)b.Append(started);
    std::shared_ptr<arrow::Array> a;
    (void)b.Finish(&a);
    add("start_time", a);
  }
  {
    arrow::MonthDayNanoIntervalBuilder b;
    (void)b.Append(arrow::MonthDayNanoIntervalType::MonthDayNanos{0, 0, (now - started) * 1000});
    std::shared_ptr<arrow::Array> a;
    (void)b.Finish(&a);
    add("uptime", a);
  }
  int64("uptime_seconds", (now - started) / 1000000);
  // The unrestricted administrator's.
  text("hostname", i.hostname, full);
  text("os_platform", i.os_platform, full);
  text("os_name", i.os_name, full);
  text("os_version", i.os_version, full);
  text("cpu_arch", i.cpu_arch, full);
  text("cpu_model", i.cpu_model, full);
  int32("cpu_count", i.cpu_count, full);
  int64("memory_total_bytes", i.memory_total_bytes, full);
  const double resident = ResidentMemoryBytes();
  int64("memory_resident_bytes",
        resident == resident ? std::optional<int64_t>(static_cast<int64_t>(resident)) : std::nullopt, full);
  text("database_path", i.database_path, full);
  boolean("read_only", i.readonly, full);
  text("listen_address", i.hostname_arg, full);
  int32("port", runtime.server ? std::optional<int32_t>(runtime.server->port()) : port(c.port), full);
  int32("health_port", port(c.health_port), full);
  text("metrics_address", c.enable_metrics && c.metrics_port > 0 ? c.metrics_bind_address : "", full);
  int32("metrics_port", c.enable_metrics ? port(c.metrics_port) : std::nullopt, full);
  boolean("oauth_enabled", !c.oauth_client_id.empty(), full);
  boolean("tls_enabled", i.tls_enabled, full);
  boolean("mtls_enabled", i.mtls_required, full);
  boolean("mtls_client_certificate_required", i.mtls_required && c.mtls_require_client_cert, full);
  text("server_certificate_sha256", i.server_certificate_sha256, full);
  boolean("web_ui_enabled", c.web_ui, full);
  text("rbac_store_type", RbacStoreType(c), full);
  int32("session_count", static_cast<int32_t>(runtime.sessions.size()), full);
  // Where new sessions start (default_catalog / default_schema, the init SQL's final USE, or
  // the database's own); a client's session options, a tenant's default catalog or access
  // control may start one elsewhere.
  text("default_catalog", runtime.default_catalog, full);
  text("default_schema", runtime.default_schema, full);
  // The instrumentation writer's backlog and losses (NULL with instrumentation off).
  const bool instrumented = c.enable_instrumentation;
  const InstrumentationStats& instr = runtime.instrumentation_stats;
  int64("instrumentation_queued", instrumented ? std::optional<int64_t>(instr.queued.load()) : std::nullopt, full);
  int64("instrumentation_dropped",
        instrumented ? std::optional<int64_t>(static_cast<int64_t>(instr.dropped.load())) : std::nullopt, full);
  int64("instrumentation_failed",
        instrumented ? std::optional<int64_t>(static_cast<int64_t>(instr.failed.load())) : std::nullopt, full);
  // The stores' versions (issue #85): the access-control store's format and data version (read
  // now: NULL when the store doesn't answer), and the data version of the grants this server
  // enforces, which trails the store's until its next refresh; the instrumentation store's
  // format. NULL without the store, and for everyone but the unrestricted administrator (the
  // store is only read for them).
  std::optional<Runtime::RbacVersions> rbac;
  if (full && runtime.rbac_versions) rbac = runtime.rbac_versions();
  text("rbac_store_schema_version", rbac ? rbac->schema_version : "", full && rbac);
  int64("rbac_store_data_version", rbac ? rbac->data_version : std::nullopt, full);
  int64("rbac_loaded_data_version", rbac ? std::optional<int64_t>(rbac->loaded_data_version) : std::nullopt, full);
  text("instrumentation_store_schema_version",
       runtime.instrumentation != nullptr ? Instrumentation::FormatVersion() : "", full && runtime.instrumentation);
  return arrow::RecordBatch::Make(arrow::schema(fields), 1, arrays);
}

// ---- SQL Monitor (unrestricted administrators only) ----
void RequireFullAdmin(const Session& session) {
  if (!session.full_admin())
    throw Error(ErrorCode::kPermissionDenied, "Only unrestricted administrators can monitor SQL or view server configuration", "42501");
}

std::shared_ptr<arrow::RecordBatch> MonitorInfoTable(Runtime& runtime, const Session& viewer) {
  RequireFullAdmin(viewer);
  const auto queue = runtime.admission.GetSnapshot();
  std::vector<std::shared_ptr<arrow::Field>> fields;
  std::vector<std::shared_ptr<arrow::Array>> arrays;
  auto add = [&](std::string name, const arrow::Scalar& scalar) {
    fields.push_back(arrow::field(std::move(name), scalar.type));
    arrays.push_back(arrow::MakeArrayFromScalar(scalar, 1).ValueOrDie());
  };
  add("instrumentation_enabled", arrow::BooleanScalar(runtime.instrumentation != nullptr));
  add("queueing_enabled", arrow::BooleanScalar(queue.limit > 0));
  add("concurrency_limit", arrow::Int64Scalar(queue.limit));
  add("slots_in_use", arrow::Int64Scalar(queue.active));
  add("slots_available", queue.limit > 0 ? arrow::Int64Scalar(std::max(int64_t(0), queue.limit - queue.active)) : arrow::Int64Scalar());
  add("queued_statements", arrow::Int64Scalar(queue.queued));
  add("queue_capacity", arrow::Int64Scalar(queue.max_queued));
  add("max_queue_wait_seconds", arrow::Int64Scalar(queue.max_queue_wait_seconds));
  add("admin_bypass_default", arrow::BooleanScalar(runtime.config.admin_bypass_queue_default));
  add("history_backlog", arrow::Int64Scalar(runtime.instrumentation_stats.queued.load()));
  add("history_dropped", arrow::UInt64Scalar(runtime.instrumentation_stats.dropped.load()));
  add("history_failed", arrow::UInt64Scalar(runtime.instrumentation_stats.failed.load()));
  // The cluster this node is in, for the Monitor's cluster view (NULL: a server on its own).
  const bool clustered = runtime.cluster != nullptr;
  add("cluster_id", clustered ? arrow::StringScalar(runtime.cluster->options().cluster_id) : arrow::StringScalar());
  add("cluster_node", clustered ? arrow::StringScalar(runtime.cluster->options().node_name) : arrow::StringScalar());
  return arrow::RecordBatch::Make(arrow::schema(fields), 1, arrays);
}

// hardcharger_cluster_members(): every node of the cluster this server is in, itself first
// (this_node). Unrestricted administrators only, like the rest of the server's own state;
// another node signs in as one (ClusterAuthenticator).
std::shared_ptr<arrow::RecordBatch> ClusterMembersTable(Runtime& runtime, const Session& viewer) {
  RequireFullAdmin(viewer);
  auto* pool = arrow::default_memory_pool();
  arrow::StringBuilder cluster_id, instance_id, node_name, url, client_url, role, state, source, hardcharger_version,
      duckdb_version, hostname, error;
  arrow::BooleanBuilder this_node, alive;
  arrow::TimestampBuilder started_at(Timestamptz(), pool), heartbeat_at(Timestamptz(), pool);
  arrow::DoubleBuilder heartbeat_age_seconds;
  arrow::Int32Builder threads, fragment_slots, running_fragments;
  arrow::Int64Builder memory_limit_bytes;
  const std::vector<ClusterMember> members = runtime.cluster ? runtime.cluster->Members() : std::vector<ClusterMember>{};
  // A node that has missed five heartbeats is not alive (a departed node's row stays for a while).
  const double alive_within = runtime.cluster ? 5.0 * static_cast<double>(runtime.cluster->options().heartbeat.count()) : 0;
  auto text = [](arrow::StringBuilder& b, const std::string& v) { (void)(v.empty() ? b.AppendNull() : b.Append(v)); };
  auto time = [](arrow::TimestampBuilder& b, const std::optional<WallTime>& v) { (void)(v ? b.Append(ToMicros(*v)) : b.AppendNull()); };
  for (const auto& m : members) {
    text(cluster_id, m.cluster_id); text(instance_id, m.instance_id); text(node_name, m.node_name); text(url, m.url);
    text(client_url, m.client_url); text(role, m.role); text(state, m.state); text(source, m.source); text(hardcharger_version, m.hardcharger_version);
    text(duckdb_version, m.duckdb_version); text(hostname, m.hostname); text(error, m.error);
    (void)this_node.Append(m.source == "self");
    const bool live = (m.state == "ready" || m.state == "draining" || m.state == "joining") &&
                      m.heartbeat_age_seconds && *m.heartbeat_age_seconds <= alive_within;
    (void)alive.Append(live);
    time(started_at, m.started_at); time(heartbeat_at, m.heartbeat_at);
    (void)(m.heartbeat_age_seconds ? heartbeat_age_seconds.Append(*m.heartbeat_age_seconds) : heartbeat_age_seconds.AppendNull());
    (void)(m.threads ? threads.Append(*m.threads) : threads.AppendNull());
    (void)(m.memory_limit_bytes ? memory_limit_bytes.Append(*m.memory_limit_bytes) : memory_limit_bytes.AppendNull());
    (void)(m.fragment_slots ? fragment_slots.Append(*m.fragment_slots) : fragment_slots.AppendNull());
    (void)(m.running_fragments ? running_fragments.Append(*m.running_fragments) : running_fragments.AppendNull());
  }
  auto finish = [](auto& builder) { return builder.Finish().ValueOrDie(); };
  return arrow::RecordBatch::Make(
      arrow::schema({arrow::field("cluster_id", arrow::utf8()), arrow::field("instance_id", arrow::utf8()),
                     arrow::field("node_name", arrow::utf8()), arrow::field("url", arrow::utf8()),
                     arrow::field("role", arrow::utf8()), arrow::field("state", arrow::utf8()),
                     arrow::field("this_node", arrow::boolean()), arrow::field("alive", arrow::boolean()),
                     arrow::field("source", arrow::utf8()), arrow::field("hardcharger_version", arrow::utf8()),
                     arrow::field("duckdb_version", arrow::utf8()), arrow::field("hostname", arrow::utf8()),
                     arrow::field("started_at", Timestamptz()), arrow::field("heartbeat_at", Timestamptz()),
                     arrow::field("heartbeat_age_seconds", arrow::float64()), arrow::field("threads", arrow::int32()),
                     arrow::field("memory_limit_bytes", arrow::int64()), arrow::field("fragment_slots", arrow::int32()),
                     arrow::field("running_fragments", arrow::int32()), arrow::field("error", arrow::utf8()),
                     arrow::field("client_url", arrow::utf8())}),
      static_cast<int64_t>(members.size()),
      {finish(cluster_id), finish(instance_id), finish(node_name), finish(url), finish(role), finish(state),
       finish(this_node), finish(alive), finish(source), finish(hardcharger_version), finish(duckdb_version),
       finish(hostname), finish(started_at), finish(heartbeat_at), finish(heartbeat_age_seconds), finish(threads),
       finish(memory_limit_bytes), finish(fragment_slots), finish(running_fragments), finish(error), finish(client_url)});
}

// hardcharger_cluster_query(sql): `sql` run on every live node of the cluster, this one
// too (over its own cluster port, so it goes through the same gate as anyone's SQL), as
// the administrator: each node's rows with node_name and node_url in front, and one row
// with node_error (and nothing else) for a node that did not answer, so no node goes
// missing quietly. A statement that returns no rows gives one row per node that ran it.
// hardcharger_cluster_sessions() and hardcharger_cluster_live_queries() are the two the
// SQL Monitor needs.
std::shared_ptr<arrow::RecordBatch> ClusterQueryTable(Runtime& runtime, const Session& viewer, const std::string& sql) {
  RequireFullAdmin(viewer);
  if (runtime.cluster == nullptr) {
    throw Error(ErrorCode::kSqlError, "this server is in no cluster: cluster-wide functions need cluster_port", "42501");
  }
  if (sql.empty()) throw Error(ErrorCode::kSqlError, "hardcharger_cluster_query() needs the SQL to run on every node", "42601");
  // A minute per node: an administrator's look across the cluster, not a heartbeat.
  const std::vector<NodeAnswer> answers = runtime.cluster->Ask(sql, true, std::chrono::minutes(1));
  std::shared_ptr<arrow::Schema> data;  // the rows' schema: the first node's that gave rows
  for (const auto& answer : answers) {
    if (answer.table && answer.table->num_columns() > 0 && !data) data = answer.table->schema();
  }
  std::vector<std::shared_ptr<arrow::Field>> fields = {arrow::field("node_name", arrow::utf8()),
                                                       arrow::field("node_url", arrow::utf8()),
                                                       arrow::field("node_error", arrow::utf8())};
  if (data) for (const auto& field : data->fields()) fields.push_back(field);
  const auto schema = arrow::schema(fields);
  auto constant = [](const std::string& value, int64_t n) {
    return std::make_shared<arrow::ChunkedArray>(arrow::MakeArrayFromScalar(arrow::StringScalar(value), n).ValueOrDie());
  };
  auto nulls = [](const std::shared_ptr<arrow::DataType>& type, int64_t n) {
    return std::make_shared<arrow::ChunkedArray>(arrow::MakeArrayOfNull(type, n).ValueOrDie());
  };
  std::vector<std::shared_ptr<arrow::Table>> parts;
  for (const auto& answer : answers) {
    std::string error = answer.error;
    std::shared_ptr<arrow::Table> rows = answer.table;
    if (rows && rows->num_columns() > 0 && data && !rows->schema()->Equals(*data, false)) {
      error = "the node's rows have another schema than " + answers.front().node_name + "'s";
      rows.reset();
    }
    const bool no_rows = rows && rows->num_columns() == 0;  // ran, returned none
    const int64_t n = rows && !no_rows ? rows->num_rows() : 1;
    std::vector<std::shared_ptr<arrow::ChunkedArray>> columns = {
        constant(answer.node_name, n), constant(answer.url, n),
        error.empty() ? nulls(arrow::utf8(), n) : constant(error, n)};
    for (std::size_t i = 3; i < fields.size(); ++i) {
      columns.push_back(rows && !no_rows ? rows->column(static_cast<int>(i - 3)) : nulls(fields[i]->type(), n));
    }
    parts.push_back(arrow::Table::Make(schema, columns, n));
  }
  if (parts.empty()) {
    std::vector<std::shared_ptr<arrow::Array>> empty;
    for (const auto& field : fields) empty.push_back(arrow::MakeArrayOfNull(field->type(), 0).ValueOrDie());
    return arrow::RecordBatch::Make(schema, 0, empty);
  }
  auto table = arrow::ConcatenateTables(parts).ValueOrDie();
  return table->CombineChunksToBatch().ValueOrDie();
}

// hardcharger_local_cluster() and its actions (local_cluster.hpp): this server's
// --local-cluster nodes and their processes, for unrestricted administrators.
LocalCluster& RequireLocalCluster(Runtime& runtime, const Session& viewer, std::string_view function) {
  RequireFullAdmin(viewer);
  if (runtime.local_cluster == nullptr) {
    throw Error(ErrorCode::kSqlError,
                std::string(function) + "(): this server runs no local cluster (start it with --local-cluster N)", "42501");
  }
  return *runtime.local_cluster;
}

std::shared_ptr<arrow::RecordBatch> LocalClusterTable(const std::vector<LocalClusterNodeState>& nodes) {
  auto* pool = arrow::default_memory_pool();
  arrow::StringBuilder node_name, role, state, log_file;
  arrow::Int64Builder pid, client_port, cluster_port, restarts, exit_code;
  arrow::TimestampBuilder started_at(Timestamptz(), pool);
  for (const auto& n : nodes) {
    (void)node_name.Append(n.name);
    (void)role.Append(n.role);
    (void)state.Append(n.state);
    (void)(n.pid ? pid.Append(n.pid) : pid.AppendNull());
    (void)(n.client_port ? client_port.Append(n.client_port) : client_port.AppendNull());
    (void)cluster_port.Append(n.cluster_port);
    (void)restarts.Append(n.restarts);
    (void)(n.exit_code ? exit_code.Append(*n.exit_code) : exit_code.AppendNull());
    (void)(n.started_at ? started_at.Append(ToMicros(*n.started_at)) : started_at.AppendNull());
    (void)(n.log_file.empty() ? log_file.AppendNull() : log_file.Append(n.log_file));
  }
  auto finish = [](auto& builder) { return builder.Finish().ValueOrDie(); };
  return arrow::RecordBatch::Make(
      arrow::schema({arrow::field("node_name", arrow::utf8()), arrow::field("role", arrow::utf8()),
                     arrow::field("state", arrow::utf8()), arrow::field("pid", arrow::int64()),
                     arrow::field("client_port", arrow::int64()), arrow::field("cluster_port", arrow::int64()),
                     arrow::field("restarts", arrow::int64()), arrow::field("exit_code", arrow::int64()),
                     arrow::field("started_at", Timestamptz()), arrow::field("log_file", arrow::utf8())}),
      static_cast<int64_t>(nodes.size()),
      {finish(node_name), finish(role), finish(state), finish(pid), finish(client_port), finish(cluster_port),
       finish(restarts), finish(exit_code), finish(started_at), finish(log_file)});
}

std::shared_ptr<arrow::RecordBatch> LocalClusterAction(Runtime& runtime, const Session& viewer, std::string_view function,
                                                       const TableArgs& args, bool start) {
  LocalCluster& local = RequireLocalCluster(runtime, viewer, function);
  const std::string node = !args.empty() && args[0] ? *args[0] : std::string();
  const std::string how = args.size() > 1 && args[1] ? *args[1] : std::string("stop");
  if (node.empty()) throw Error(ErrorCode::kSqlError, std::string(function) + "() needs a worker's node name", "22023");
  if (!start && how != "stop" && how != "kill") {
    throw Error(ErrorCode::kSqlError, std::string(function) + "(): the second argument is 'stop' or 'kill'", "22023");
  }
  try {
    const LocalClusterNodeState state = start ? local.Start(node) : local.Stop(node, how == "kill");
    return LocalClusterTable({state});
  } catch (const std::invalid_argument& e) {
    throw Error(ErrorCode::kSqlError, e.what(), "22023");
  } catch (const std::runtime_error& e) {
    throw Error(ErrorCode::kSqlError, e.what(), "58000");
  }
}

std::shared_ptr<arrow::RecordBatch> LocalClusterSampleRows(Runtime& runtime, const Session& viewer, const TableArgs& args) {
  LocalCluster& local = RequireLocalCluster(runtime, viewer, "hardcharger_local_cluster_sample");
  const std::string scale = !args.empty() && args[0] ? *args[0] : std::string("1");
  std::vector<hardcharger::LocalClusterSampleTable> tables;
  try {
    tables = local.CreateSample(runtime, scale);
  } catch (const std::invalid_argument& e) {
    throw Error(ErrorCode::kSqlError, e.what(), "22023");
  } catch (const Error&) {
    throw;
  } catch (const std::exception& e) {
    throw Error(ErrorCode::kSqlError, std::string("hardcharger_local_cluster_sample(): ") + e.what(), "58000");
  }
  std::string suffix = scale == "1.0" ? "1" : scale == "10.0" ? "10" : scale;
  std::replace(suffix.begin(), suffix.end(), '.', '_');
  arrow::StringBuilder catalog, table;
  arrow::Int64Builder rows, files;
  for (const auto& t : tables) {
    (void)catalog.Append("tpch_sf" + suffix);
    (void)table.Append(t.table);
    (void)rows.Append(t.rows);
    (void)files.Append(t.files);
  }
  auto finish = [](auto& builder) { return builder.Finish().ValueOrDie(); };
  return arrow::RecordBatch::Make(
      arrow::schema({arrow::field("catalog", arrow::utf8()), arrow::field("table_name", arrow::utf8()),
                     arrow::field("rows", arrow::int64()), arrow::field("files", arrow::int64())}),
      static_cast<int64_t>(tables.size()), {finish(catalog), finish(table), finish(rows), finish(files)});
}

// hardcharger_cluster_check(): what differs between the cluster's live nodes, which must
// agree on everything that changes a query's answer or where it can run: versions, loaded
// extensions and their versions, secrets (by name, type, provider and persistence; never a
// value), attached catalogs, the settings that affect results, and the clock. One row per
// item and status: ok (every node agrees), differs (with each node's value), missing (which
// nodes lack it), unreachable (a node that did not answer). A cluster with nothing to report
// is all ok.
std::shared_ptr<arrow::RecordBatch> ClusterCheckTable(Runtime& runtime, const Session& viewer) {
  RequireFullAdmin(viewer);
  if (runtime.cluster == nullptr) {
    throw Error(ErrorCode::kSqlError, "this server is in no cluster: cluster-wide functions need cluster_port", "42501");
  }
  static const char* kProbe =
      "SELECT 'extension' AS kind, extension_name AS name, coalesce(extension_version, '') AS value "
      "FROM duckdb_extensions() WHERE loaded "
      "UNION ALL SELECT 'secret', name, type || '/' || provider || '/' || "
      "CASE WHEN persistent THEN 'persistent' ELSE 'temporary' END FROM duckdb_secrets() "
      "UNION ALL SELECT 'catalog', database_name, type FROM duckdb_databases() WHERE NOT internal "
      "UNION ALL SELECT 'setting', name, value FROM duckdb_settings() WHERE name IN "
      "('TimeZone', 'Calendar', 'default_collation', 'default_null_order', 'default_order', "
      "'preserve_insertion_order', 'allow_unsigned_extensions', 'custom_extension_repository', "
      "'extension_directory', 'ieee_floating_point_ops', 'old_implicit_casting') "
      "UNION ALL SELECT 'clock', 'now', epoch_ms(now())::VARCHAR";
  const auto asked_at = std::chrono::system_clock::now();
  const std::vector<NodeAnswer> answers = runtime.cluster->Ask(kProbe, true);
  const auto answered_at = std::chrono::system_clock::now();
  // (kind, name) -> node -> value, over the nodes that answered.
  std::map<std::pair<std::string, std::string>, std::map<std::string, std::string>> items;
  std::vector<std::string> nodes;  // the nodes that answered, in order
  arrow::StringBuilder kind, name, status, detail;
  auto row = [&](const std::string& k, const std::string& n, const std::string& st, const std::string& d) {
    (void)kind.Append(k); (void)name.Append(n); (void)status.Append(st); (void)detail.Append(d);
  };
  auto text_at = [](const arrow::Table& table, int column, int64_t index) {
    const auto scalar = table.column(column)->GetScalar(index);
    if (!scalar.ok() || !(*scalar)->is_valid) return std::string();
    return (*scalar)->type->id() == arrow::Type::STRING
               ? std::string(std::static_pointer_cast<arrow::StringScalar>(*scalar)->view())
               : (*scalar)->ToString();
  };
  for (const auto& answer : answers) {
    if (!answer.table || answer.table->num_columns() < 3) {
      row("node", answer.node_name, "unreachable", answer.error.empty() ? "no rows" : answer.error);
      continue;
    }
    nodes.push_back(answer.node_name);
    for (int64_t i = 0; i < answer.table->num_rows(); ++i) {
      const std::string k = text_at(*answer.table, 0, i);
      const std::string n = text_at(*answer.table, 1, i);
      const std::string v = text_at(*answer.table, 2, i);
      if (k == "clock") {
        // The node's clock against this one's, allowing for the round trip.
        try {
          const auto theirs = std::chrono::milliseconds(std::stoll(v));
          const auto ours = std::chrono::duration_cast<std::chrono::milliseconds>(
              ((asked_at.time_since_epoch()) + (answered_at.time_since_epoch())) / 2);
          const double skew = std::chrono::duration<double>(theirs - ours).count();
          const double round_trip = std::chrono::duration<double>(answered_at - asked_at).count();
          char buffer[64];
          std::snprintf(buffer, sizeof buffer, "%+.3f s", skew);
          row("clock", answer.node_name, std::abs(skew) <= std::max(2.0, round_trip) ? "ok" : "differs", buffer);
        } catch (const std::exception&) {
          row("clock", answer.node_name, "differs", "unreadable: " + v);
        }
        continue;
      }
      items[{k, n}][answer.node_name] = v;
    }
  }
  // Versions, from the membership rows (every node reports its own).
  for (const auto& member : runtime.cluster->Members()) {
    if (member.source != "self" && !runtime.cluster->Alive(member)) continue;
    if (member.node_name.empty()) continue;
    items[{"version", "hardcharger"}][member.node_name] = member.hardcharger_version;
    items[{"version", "duckdb"}][member.node_name] = member.duckdb_version;
    if (std::find(nodes.begin(), nodes.end(), member.node_name) == nodes.end()) nodes.push_back(member.node_name);
  }
  for (const auto& [key, by_node] : items) {
    std::string missing, values;
    std::set<std::string> distinct;
    for (const auto& node : nodes) {
      const auto it = by_node.find(node);
      if (it == by_node.end()) {
        if (key.first == "version") continue;  // only membership rows carry it
        missing += (missing.empty() ? "" : ", ") + node;
        continue;
      }
      distinct.insert(it->second);
      values += (values.empty() ? "" : ", ") + node + "=" + (key.first == "secret" ? it->second : it->second);
    }
    if (!missing.empty()) {
      row(key.first, key.second, "missing", "missing on " + missing + "; " + values);
    } else if (distinct.size() > 1) {
      row(key.first, key.second, "differs", values);
    } else {
      row(key.first, key.second, "ok", distinct.empty() ? "" : *distinct.begin());
    }
  }
  auto finish = [](auto& builder) { return builder.Finish().ValueOrDie(); };
  auto kinds = finish(kind);
  const int64_t count = kinds->length();
  return arrow::RecordBatch::Make(
      arrow::schema({arrow::field("kind", arrow::utf8()), arrow::field("name", arrow::utf8()),
                     arrow::field("status", arrow::utf8()), arrow::field("detail", arrow::utf8())}),
      count, {kinds, finish(name), finish(status), finish(detail)});
}

// '2026-10-17 12:00:00.000001+00', from the SQL literal SqlTimestamp writes.
std::string IsoTime(std::chrono::system_clock::time_point time) {
  const std::string literal = SqlTimestamp(time);
  const auto close = literal.find('\'', 1);
  return close == std::string::npos ? literal : literal.substr(1, close - 1);
}

// Whether a node's answer says the node could not be reached at all (gone between the plan
// and the run, or on the way), as against an error the statement itself raised there.
bool NodeUnreachable(const std::string& error) {
  return error.find("client_connection_failed") != std::string::npos ||
         error.find("client_tls_failed") != std::string::npos ||
         error.find("is not a live member") != std::string::npos || error.find("session_ended") != std::string::npos ||
         error.find("server_draining") != std::string::npos ||
         // Given up while waited for (ClusterRegistry::WhyStopWaiting): it froze, or died or was
         // cut off without its sockets closing.
         error.find("has not answered on its cluster port") != std::string::npos ||
         // The same, seen by the exchange's own connections (exchange_net.cc): the node can't
         // be dialled, sent no heartbeat for cluster_node_timeout_seconds, or closed.
         error.find("on its exchange connection") != std::string::npos ||
         error.find("closed its exchange connection") != std::string::npos ||
         // Reset rather than closed: a process killed on Windows (or on any OS with bytes it
         // never read) resets its sockets. The node is as gone as one that closed them.
         error.find("the exchange connection broke") != std::string::npos;
}

// Whether `sql` keys a share by HARDCHARGER_CLUSTER_NODE() (so it can be run as another node).
bool HasNodeNameCall(const std::string& sql) {
  static const std::string kCall = "hardcharger_cluster_node()";
  return std::search(sql.begin(), sql.end(), kCall.begin(), kCall.end(),
                     [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == b; }) != sql.end();
}

// `sql` with every hardcharger_cluster_node() pinned to `node`: a fragment or a producer
// keys its share by the name, so a live node can run a lost node's share as that node.
std::string PinNodeName(const std::string& sql, const std::string& node) {
  std::string pinned = sql;
  static const std::string kCall = "hardcharger_cluster_node()";
  const std::string literal = SqlLiteral(node);
  for (std::size_t at = 0;;) {
    auto found = std::search(pinned.begin() + static_cast<std::ptrdiff_t>(at), pinned.end(), kCall.begin(), kCall.end(),
                             [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == b; });
    if (found == pinned.end()) break;
    const auto index = static_cast<std::size_t>(found - pinned.begin());
    pinned.replace(index, kCall.size(), literal);
    at = index + literal.size();
  }
  return pinned;
}

// A node's result stream as an Arrow reader, holding the node's session and the link it
// runs on (NodeStream::hold) until the reader goes.
class HeldStream : public arrow::RecordBatchReader {
 public:
  HeldStream(NodeStream stream, std::string what) : stream_(std::move(stream)), what_(std::move(what)) {}
  ~HeldStream() override {
    stream_.reader.reset();
    stream_.hold.reset();
  }
  std::shared_ptr<arrow::Schema> schema() const override { return stream_.reader->schema(); }
  arrow::Status ReadNext(std::shared_ptr<arrow::RecordBatch>* out) override {
    try {
      *out = stream_.reader->Next();
      return arrow::Status::OK();
    } catch (const chargewire::client::Error& e) {
      return arrow::Status::IOError(what_, " from node ", stream_.node_name, ": ", e.code(), ": ", e.detail());
    } catch (const std::exception& e) {
      return arrow::Status::IOError(what_, " from node ", stream_.node_name, ": ", e.what());
    }
  }

 private:
  NodeStream stream_;
  std::string what_;
};

// The streams of every node of an exchange, read at once (one thread each) and merged as
// batches arrive, a bounded number and a bounded size ahead of the reader; the first stream
// that fails fails the read, and dropping the reader stops the others. What waits in the
// queue is reserved from the node's stream memory (cluster_memory.hpp), a part of its
// memory limit that every reader on the node shares; when that has no room, the pumps
// wait for the reader (which holds the nodes' streams back in turn) instead of queueing more.
//
// A node drops a stream its reader takes nothing of for cluster_stream_idle_seconds (the
// reader may be gone), and a reader here can have no room for longer than that: its
// statement is busy with another of its sides, or its own client reads slowly. So a pump
// that has waited for `keep_reading_after` takes a little more of its stream and sets it
// aside, and again each time it has waited that long: the node sees its reader alive, and
// what is set aside grows with the time waited, not with the size of the stream.
class MergedStreams : public arrow::RecordBatchReader {
 public:
  // Each stream's outcome, published as individual streams end.
  struct Outcome {
    std::string node_name, url, error, retried_on, statement_id;
    int64_t rows = 0, bytes = 0, read_ms = 0;
    double duration_ms = 0;
    bool finished = false;
    bool skipped = false;  // no stream at all
    std::string sql, retry_original_sql;
    boost::json::array parameters, retry_original_parameters;
  };
  using Finished = std::function<void(const std::vector<Outcome>&)>;
  // The same share once more, from a live node, for a stream whose node was lost in the
  // middle of it (empty `reader` and an `error`: it could not be). Called on a pump's
  // thread, so it must not touch the session's connection.
  using Retry = std::function<NodeStream(const NodeStream& lost)>;

  MergedStreams(std::shared_ptr<arrow::Schema> schema, std::vector<NodeStream> streams, std::string what,
                Finished finished = nullptr, Retry retry = nullptr, StreamMemory* memory = nullptr, int stream_partitions = 1,
                std::chrono::milliseconds keep_reading_after = std::chrono::milliseconds(0))
      : schema_(std::move(schema)), streams_(std::move(streams)), id_(std::move(what)), finished_(std::move(finished)),
        retry_(std::move(retry)), memory_(memory), stream_partitions_(std::max(stream_partitions, 1)),
        keep_reading_after_(keep_reading_after), began_(std::chrono::steady_clock::now()) {
    outcomes_.resize(streams_.size());
    for (std::size_t i = 0; i < streams_.size(); ++i) {
      outcomes_[i].node_name = streams_[i].node_name;
      outcomes_[i].url = streams_[i].url;
      outcomes_[i].retried_on = streams_[i].retried_on;
      outcomes_[i].statement_id = streams_[i].statement_id;
      outcomes_[i].sql = streams_[i].sql;
      outcomes_[i].retry_original_sql = streams_[i].retry_original_sql;
      outcomes_[i].parameters = streams_[i].parameters;
      outcomes_[i].retry_original_parameters = streams_[i].retry_original_parameters;
      outcomes_[i].skipped = streams_[i].reader == nullptr;
      outcomes_[i].finished = outcomes_[i].skipped;
      if (streams_[i].reader) ++live_;
    }
    if (live_ == 0) Done();
    for (std::size_t i = 0; i < streams_.size(); ++i) {
      if (!streams_[i].reader) continue;
      pumps_.emplace_back([this, i] { Pump(i); });
    }
  }
  ~MergedStreams() override {
    {
      std::lock_guard lock(mutex_);
      stop_ = true;
      // A pump that waits for more of a node's rows stops waiting: nobody reads them now.
      for (NodeStream& stream : streams_) {
        if (stream.abandon) stream.abandon->store(true);
      }
    }
    changed_.notify_all();
    for (auto& pump : pumps_) pump.join();
    for (const Queued& queued : queue_) {
      if (memory_ != nullptr) memory_->Release(queued.reserved);
    }
    queue_.clear();
    for (NodeStream& stream : streams_) {
      stream.reader.reset();
      stream.hold.reset();
    }
  }
  std::shared_ptr<arrow::Schema> schema() const override { return schema_; }
  arrow::Status ReadNext(std::shared_ptr<arrow::RecordBatch>* out) override {
    out->reset();
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [&] { return !queue_.empty() || live_ == 0 || !error_.empty(); });
    if (!error_.empty()) return arrow::Status::IOError(error_);
    if (queue_.empty()) return arrow::Status::OK();  // every stream ended
    Queued next = std::move(queue_.front());
    queue_.pop_front();
    queued_bytes_ -= next.bytes;
    changed_.notify_all();
    lock.unlock();
    if (memory_ != nullptr) memory_->Release(next.reserved);  // the reader's now (one batch at a time)
    *out = std::move(next.batch);
    return arrow::Status::OK();
  }

 private:
  // What waits ahead of the reader, all streams together: so many batches and so many
  // bytes (one batch always may, whatever its size).
  static constexpr std::size_t kAhead = 16;
  static constexpr int64_t kAheadBytes = int64_t{64} << 20;
  // A stream's batches in flight in its client, per partition it is read as (two read
  // ahead and the one being read): reserved for as long as the stream is read, by the size
  // of its first batch, so the queues shrink by what the clients hold.
  static constexpr int64_t kInFlight = 3;
  struct Queued {
    std::shared_ptr<arrow::RecordBatch> batch;
    int64_t bytes = 0;
    int64_t reserved = 0;  // of the stream memory (0: it had no room, and nothing else was queued)
  };
  // With a retry, a stream's first batch is held back until the stream ends or its second
  // batch comes, so a node lost before then can be replaced without counting rows twice:
  // the held rows are dropped and the share read again from another node. That covers a
  // share sent as one batch (up to result_batch_rows rows: partial aggregates and other
  // small results) whole, and a big scan waits for one batch at most before it streams
  // (rows reach the client while the fragments still run). A loss after the first batch
  // went on fails the statement, as it always did.
  static constexpr int kRetries = 2;  // replacements per stream
  // What a pump takes of its stream each time it has waited keep_reading_after for room
  // (at least: whole batches). More than a stream's client reads ahead of its caller, so
  // that taking it takes bytes from the node.
  static constexpr int64_t kAsideBytes = int64_t{1} << 20;

  enum class Pushed { kQueued, kStopped, kNoRoom };
  // Queues one batch for the reader; kStopped when the reader stopped or another stream
  // failed. With `until`: kNoRoom when there is still no room for the batch at that time
  // (without: the room is waited for as long as it takes).
  Pushed Push(const std::shared_ptr<arrow::RecordBatch>& batch, std::string& failure, const std::string& node,
              const std::chrono::steady_clock::time_point* until = nullptr) {
    const int64_t bytes = ClusterStages::Bytes(batch);
    std::unique_lock lock(mutex_);
    const auto room = [&] {
      return stop_ || !error_.empty() || queue_.empty() || (queue_.size() < kAhead && queued_bytes_ + bytes <= kAheadBytes);
    };
    for (;;) {
      if (until == nullptr) {
        changed_.wait(lock, room);
      } else if (!changed_.wait_until(lock, *until, room)) {
        return Pushed::kNoRoom;
      }
      if (stop_ || !error_.empty()) return Pushed::kStopped;
      if (!batch->schema()->Equals(*schema_, false)) {
        failure = id_ + ": node " + node + " returned another schema than the first node's";
        return Pushed::kStopped;
      }
      int64_t reserved = 0;
      if (memory_ != nullptr) {
        if (memory_->TryReserve(bytes)) {
          reserved = bytes;
        } else if (!queue_.empty()) {
          // No room on this node: wait for the reader to take what is queued (or for
          // another reader to let go) and ask again. With nothing queued the batch goes
          // on unreserved, so the statement always advances.
          if (until != nullptr && std::chrono::steady_clock::now() >= *until) return Pushed::kNoRoom;
          changed_.wait_for(lock, std::chrono::milliseconds(20));
          continue;
        }
      }
      queued_bytes_ += bytes;
      queue_.push_back(Queued{batch, bytes, reserved});
      lock.unlock();
      changed_.notify_all();
      return Pushed::kQueued;
    }
  }

  void Pump(std::size_t index) {
    NodeStream& stream = streams_[index];
    std::string failure;
    int64_t rows = 0, bytes = 0;
    std::chrono::steady_clock::duration reading{};
    // Read from the stream and not yet queued for the reader, oldest first: the first batch
    // of a stream that may still be read again from another node, and what was taken of the
    // stream while the reader had no room.
    std::deque<std::shared_ptr<arrow::RecordBatch>> aside;
    int64_t in_flight = 0;    // reserved for what the stream's client holds; -1: there was no room
    bool released = !retry_;  // rows already handed to the reader: no retry from here
    bool kept_reading = false;
    // A stream's reader and lease are let go outside the lock: closing a session is a call
    // to its node.
    const auto let_go = [&](std::unique_lock<std::mutex>& lock) {
      auto reader = std::move(stream.reader);
      auto hold = std::move(stream.hold);
      stream.reader.reset();
      stream.hold.reset();
      stream.abandon.reset();
      lock.unlock();
      reader.reset();
      hold.reset();
      lock.lock();
    };
    for (int attempt = 0;; ++attempt) {
      std::string lost;  // the transport failure of this attempt, when it may be retried
      bool open = true;   // false: the reader stopped, or another stream failed
      bool ended = false;    // the share was read to its end, and all of it queued
      bool drained = false;  // the stream was read to its end
      // The stream's next batch, set aside: its bytes, or -1 at the stream's end.
      const auto take = [&]() -> int64_t {
        auto start = std::chrono::steady_clock::now();
        auto batch = stream.reader->Next();
        reading += std::chrono::steady_clock::now() - start;
        if (!batch) {
          drained = true;
          return -1;
        }
        const std::size_t size = ClusterStages::Bytes(batch);
        bytes += static_cast<int64_t>(size);
        rows += batch->num_rows();
        if (memory_ != nullptr && in_flight == 0 && size > 0) {
          const int64_t want = static_cast<int64_t>(size) * kInFlight * stream_partitions_;
          in_flight = memory_->TryReserve(want) ? want : -1;
        }
        aside.push_back(std::move(batch));
        return static_cast<int64_t>(size);
      };
      try {
        while (open && !ended) {
          // A stream that may be read again is not handed on before its second batch (or its end).
          if (!drained && (aside.empty() || (!released && aside.size() < 2))) {
            take();
            continue;
          }
          if (aside.empty()) {
            ended = true;
            break;
          }
          released = true;
          const auto until = std::chrono::steady_clock::now() + keep_reading_after_;
          switch (Push(aside.front(), failure, stream.node_name, drained || keep_reading_after_.count() <= 0 ? nullptr : &until)) {
            case Pushed::kQueued:
              aside.pop_front();
              break;
            case Pushed::kStopped:
              open = false;
              break;
            case Pushed::kNoRoom:
              // The reader has had no room for this long: a little more of the stream, so its
              // node does not take the reader for gone.
              if (!kept_reading) {
                kept_reading = true;
                Log(LogLevel::kInfo, "a stream's reader has no room: its rows are taken slowly until it has",
                    {{"what", id_}, {"node", stream.node_name}, {"after_ms", std::to_string(keep_reading_after_.count())}});
              }
              for (int64_t taken = 0; !drained && taken < kAsideBytes;) {
                const int64_t size = take();
                if (size > 0) taken += size;
              }
              break;
          }
        }
      } catch (const chargewire::client::Error& e) {
        failure = id_ + ": reading node " + stream.node_name + "'s rows failed: " + e.code() + ": " + e.detail();
        lost = std::string(e.code()) + ": " + e.detail();
      } catch (const std::exception& e) {
        failure = id_ + ": reading node " + stream.node_name + "'s rows failed: " + e.what();
      }
      if (lost.empty() || released || attempt >= kRetries || !NodeUnreachable(lost)) break;
      {
        std::lock_guard lock(mutex_);
        if (stop_ || !error_.empty()) break;
      }
      NodeStream again;
      try {
        stream.error = lost;  // why, for the retry's log
        again = retry_(stream);
      } catch (const std::exception& e) {
        again.error = e.what();
      }
      if (!again.reader) {
        if (!again.error.empty()) failure += "; running its share again failed: " + again.error;
        break;
      }
      Log(LogLevel::kWarning, "fragment stream lost in the middle, its share read again",
          {{"what", id_}, {"lost", stream.node_name}, {"on", again.retried_on}, {"dropped_rows", std::to_string(rows)},
           {"error", lost}});
      const std::string node_name = stream.node_name;
      std::unique_lock lock(mutex_);
      let_go(lock);
      if (stop_) break;
      stream = std::move(again);
      stream.node_name = node_name;
      aside.clear();
      rows = 0;
      bytes = 0;
      failure.clear();
      outcomes_[index].retried_on = stream.retried_on;
      outcomes_[index].statement_id = stream.statement_id;
      if (!stream.sql.empty()) {
        outcomes_[index].retry_original_sql = outcomes_[index].sql;
        outcomes_[index].retry_original_parameters = outcomes_[index].parameters;
        outcomes_[index].sql = stream.sql;
        outcomes_[index].parameters = stream.parameters;
      }
    }
    if (in_flight > 0) memory_->Release(in_flight);
    std::lock_guard lock(mutex_);
    outcomes_[index].finished = true;
    outcomes_[index].rows = rows;
    outcomes_[index].bytes = bytes;
    outcomes_[index].read_ms = std::chrono::duration_cast<std::chrono::milliseconds>(reading).count();
    outcomes_[index].error = failure;
    outcomes_[index].duration_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began_).count();
    if (!failure.empty() && error_.empty()) error_ = failure;
    --live_;
    if (live_ == 0) Done();
    else if (finished_) { try { finished_(outcomes_); } catch (...) {} }
    changed_.notify_all();
  }
  // Under the lock (or before any pump runs): tells whoever asked that every stream ended.
  void Done() {
    if (!finished_ || told_) return;
    told_ = true;
    try {
      finished_(outcomes_);
    } catch (...) {
    }
  }

  std::shared_ptr<arrow::Schema> schema_;
  std::vector<NodeStream> streams_;
  std::string id_;
  Finished finished_;
  Retry retry_;
  StreamMemory* memory_ = nullptr;
  int stream_partitions_ = 1;
  std::chrono::milliseconds keep_reading_after_{0};  // 0: a pump with no room only waits
  std::chrono::steady_clock::time_point began_;
  std::vector<Outcome> outcomes_;
  bool told_ = false;
  std::mutex mutex_;
  std::condition_variable changed_;
  std::deque<Queued> queue_;
  int64_t queued_bytes_ = 0;
  std::string error_;
  int live_ = 0;
  bool stop_ = false;
  std::vector<std::thread> pumps_;
};

// A table as a reader (its batches hold the table's data).
std::shared_ptr<arrow::RecordBatchReader> TableReader(const std::shared_ptr<arrow::Table>& table) {
  std::vector<std::shared_ptr<arrow::RecordBatch>> batches;
  arrow::TableBatchReader reader(*table);
  std::shared_ptr<arrow::RecordBatch> batch;
  while (true) {
    auto status = reader.ReadNext(&batch);
    if (!status.ok()) throw Error(ErrorCode::kInternalError, status.ToString());
    if (!batch) break;
    batches.push_back(batch);
  }
  return arrow::RecordBatchReader::Make(std::move(batches), table->schema()).ValueOrDie();
}

// The nodes of an exchange, as the planner lists them: "node-a,node-b".
std::vector<std::string> NodeList(const std::string& text) {
  std::vector<std::string> nodes;
  std::stringstream stream(text);
  std::string node;
  while (std::getline(stream, node, ',')) {
    if (!node.empty()) nodes.push_back(node);
  }
  return nodes;
}

// hardcharger_cluster_fragments(sql): `sql` run on every live node of the cluster, this one
// too, as the session's own principal (a token of theirs every node accepts), and the rows
// of every node as one table: what the planner's merge reads (cluster_planner.hpp). Any
// session may call it: a fragment can do nothing its caller couldn't do on each node. A
// node that fails fails the statement, naming the node: a merge over a missing share is
// a wrong answer.
std::shared_ptr<arrow::RecordBatchReader> ClusterFragmentsStream(Runtime& runtime, const Session& caller, const std::string& sql,
                                                                 const std::string& nodes_list, const std::string& stage,
                                                                 const std::string& retry_nodes, const boost::json::value& admission) {
  if (runtime.cluster == nullptr || !runtime.mint_token) {
    throw Error(ErrorCode::kSqlError, "this server is in no cluster: cluster-wide functions need cluster_port", "42501");
  }
  if (sql.empty()) throw Error(ErrorCode::kSqlError, "hardcharger_cluster_fragments() needs the SQL to run on every node", "42601");
  // A fragment is one query: its rows are what is merged, and a lost node's share runs again
  // elsewhere, which only a statement that changes nothing may.
  {
    bool one_query = false;
    try {
      duckdb::Parser parser = duckdb::Parser::GetBuiltinParser();
      parser.ParseQuery(sql);
      one_query = parser.statements.size() == 1 && parser.statements[0]->type == duckdb::StatementType::SELECT_STATEMENT;
    } catch (const std::exception&) {
      one_query = false;
    }
    if (!one_query) throw Error(ErrorCode::kSqlError, "hardcharger_cluster_fragments() runs one query (a SELECT) on the nodes", "42601");
  }
  // A stage of the caller's running statement that reads an exchange between the nodes: its
  // sessions are opened with the claim this node signed for it (kept here by the stage's
  // id while the statement runs; never an argument of the SQL).
  chargewire::Principal as = caller.NodePrincipal(&admission);
  bool reads_exchange = false;
  if (runtime.exchange != nullptr && !stage.empty()) {
    if (auto claim = runtime.exchange->ClaimOf(stage, as.name, caller.OriginSessionId())) {
      as.claims[kExchangeStageClaim] = std::move(*claim);
      reads_exchange = true;
    }
  }
  const std::string token = runtime.mint_token(as);
  // The Monitor sees live worker status; stream completion adds final rows and timings.
  const auto started_at = std::chrono::system_clock::now();
  auto describe = [&caller, stage, started_at](const std::vector<MergedStreams::Outcome>& outcomes, bool finished) {
    boost::json::array fragments;
    for (const auto& outcome : outcomes) {
      boost::json::object fragment{{"node", outcome.node_name}, {"url", outcome.url}};
      if (!outcome.statement_id.empty()) fragment["statement_id"] = outcome.statement_id;
      if (!outcome.sql.empty()) fragment["sql"] = outcome.sql;
      if (!outcome.parameters.empty()) fragment["parameters"] = outcome.parameters;
      if (!outcome.retry_original_parameters.empty()) fragment["retry_original_parameters"] = outcome.retry_original_parameters;
      if (!outcome.retry_original_sql.empty()) fragment["retry_original_sql"] = outcome.retry_original_sql;
      if (!outcome.retried_on.empty()) fragment["retried_on"] = outcome.retried_on;
      if (!outcome.finished) {
        fragment["state"] = "running";
      } else {
        fragment["state"] = outcome.error.empty() ? "succeeded" : "failed";
        fragment["rows"] = outcome.rows;
        fragment["arrow_bytes"] = outcome.bytes;
        fragment["read_ms"] = outcome.read_ms;
        fragment["duration_ms"] = static_cast<int64_t>(outcome.duration_ms);
        if (!outcome.error.empty()) fragment["error"] = outcome.error;
        if (!outcome.retried_on.empty()) fragment["retried_on"] = outcome.retried_on;
      }
      fragments.push_back(std::move(fragment));
    }
    boost::json::object document{{"plan", "fragments"}, {"nodes", static_cast<int64_t>(outcomes.size())},
                                 {"state", finished ? "merging" : "running"},
                                 {"started_at", IsoTime(started_at)}, {"fragments", std::move(fragments)}};
    if (finished) document["finished_at"] = IsoTime(std::chrono::system_clock::now());
    caller.NoteFragments(stage, std::move(document));
  };
  const auto nodes = NodeList(nodes_list);
  auto allowed = NodeList(retry_nodes);
  // Placed gathers reserve their replacement slots on the coordinator. A node that
  // joined later, or a peer that happened to answer first, owns none of them.
  bool reserved_replacement = true;
  std::vector<std::string> unavailable;
  if (admission.is_object()) {
    const std::string owner(admission.as_object().at("node").as_string());
    if (auto* missing = admission.as_object().if_contains("unavailable")) unavailable = boost::json::value_to<std::vector<std::string>>(*missing);
    if (allowed.empty() || std::find(allowed.begin(), allowed.end(), owner) != allowed.end()) allowed = {owner};
    else reserved_replacement = false;
    // The plan fit the part limit only without replacement slots (RefuseTooManyParts).
    if (const auto* held = admission.as_object().if_contains("replacements");
        held && held->is_bool() && !held->as_bool()) {
      reserved_replacement = false;
    }
  }
  // Every node's rows as a stream, started at once, read as they arrive.
  const auto bound = caller.BindInternal(sql);
  auto progress = caller.TrackFragments(stage, nodes, bound);
  std::vector<NodeStream> streams = runtime.cluster->AskAsStreams(token, bound, nodes, 1, progress, stage, unavailable);
  // A node that could not be reached (gone between the plan and the run, or on the way):
  // its share runs once more on a live node, as that node (the fragment keys its share by
  // HARDCHARGER_CLUSTER_NODE(), which the retry pins to the lost node's name). A node that
  // answered with an error keeps it: the statement is wrong, not the node.
  const bool keyed_by_name = HasNodeNameCall(sql);
  // A retry pins the bound statement's text to the lost node's name (string work only: it
  // may run on a pump's thread, where the session's connection is busy with the statement
  // that reads these rows).
  // A stage that reads an exchange reads rows that were sent to its node: no other node has
  // them, so a lost node costs the statement a retry (RunPlaced), not the stage one.
  const bool retryable = keyed_by_name && !reads_exchange && reserved_replacement;
  // The lost node's share on a live node (this one first: it is surely up), or why not.
  auto rerun = [&runtime, token, bound, allowed = std::move(allowed), session_id = caller.id(), user = caller.principal().name](const NodeStream& lost) {
    NodeStream out;
    InternalStatement pinned = bound;
    pinned.sql = PinNodeName(bound.sql, lost.node_name);
    std::string replacement;
    for (const auto& member : runtime.cluster->Members()) {
      if (!allowed.empty() && std::find(allowed.begin(), allowed.end(), member.node_name) == allowed.end()) continue;
      if (member.node_name == lost.node_name || member.node_name == lost.retried_on || member.node_name.empty()) continue;
      if (member.source == "self" || runtime.cluster->Alive(member)) {
        replacement = member.node_name;
        if (member.source == "self") break;
      }
    }
    if (replacement.empty()) {
      out.error = "no live node to run it on";
      return out;
    }
    Log(LogLevel::kWarning, "fragment retried on another node",
        {{"session_id", session_id}, {"user", user}, {"lost", lost.node_name}, {"on", replacement}, {"error", lost.error}});
    std::vector<NodeStream> again = runtime.cluster->AskAsStreams(token, pinned, {replacement});
    if (again.empty()) {
      out.error = "node " + replacement + " did not answer";
      return out;
    }
    out = std::move(again.front());
    if (!out.error.empty()) {
      out.reader.reset();
      return out;
    }
    out.node_name = lost.node_name;
    out.retried_on = replacement;
    out.retry_original_sql = lost.sql;
    out.retry_original_parameters = lost.parameters;
    return out;
  };
  // A node that could not be reached (gone between the plan and the run, or on the way):
  // its share runs once more on a live node, as that node (the fragment keys its share by
  // HARDCHARGER_CLUSTER_NODE(), which the retry pins to the lost node's name). A node that
  // answered with an error keeps it: the statement is wrong, not the node. A node lost in
  // the middle of its rows is retried the same way by the merged reader (MergedStreams).
  for (NodeStream& stream : streams) {
    if (stream.error.empty()) continue;
    if (!NodeUnreachable(stream.error)) continue;
    if (reads_exchange || !reserved_replacement) continue;
    if (!keyed_by_name) {
      // A share keyed by HARDCHARGER_CLUSTER_RANK()/SIZE() (the files could not be listed)
      // cannot be run as the lost node by another: the replacement's rank is its own, so
      // rows would be counted twice and the lost node's never. The statement fails instead.
      stream.error = "node " + stream.node_name + " could not be reached, and its share (split by hash of the live nodes) cannot be run elsewhere: " + stream.error;
      continue;
    }
    NodeStream again = rerun(stream);
    if (again.reader) stream = std::move(again);
  }
  std::shared_ptr<arrow::Schema> schema;
  for (const NodeStream& stream : streams) {
    if (!stream.error.empty()) {
      // A node refusing the user's share for want of a privilege is a permission error
      // here too, as the same statement on one node would be.
      static constexpr std::string_view kDenied = "permission_denied: ";
      if (stream.error.starts_with(kDenied)) {
        throw Error(ErrorCode::kPermissionDenied,
                    "on node " + stream.node_name + ": " + stream.error.substr(kDenied.size()), "42501");
      }
      throw Error(ErrorCode::kExecutionError, "fragment on node " + stream.node_name + " failed: " + stream.error);
    }
    if (!stream.reader) continue;  // no stream from this node
    if (!schema) {
      schema = stream.reader->schema();
    } else if (!stream.reader->schema()->Equals(*schema, false)) {
      throw Error(ErrorCode::kExecutionError, "fragment on node " + stream.node_name + " returned another schema than " + streams.front().node_name + "'s");
    }
  }
  if (!schema) throw Error(ErrorCode::kExecutionError, "no node ran the fragment");
  return std::make_shared<MergedStreams>(std::move(schema), std::move(streams), "fragment",
                                         [describe, progress](const std::vector<MergedStreams::Outcome>& outcomes) {
                                           for (const auto& o : outcomes) if (o.finished) progress(o.node_name, {{"state", o.error.empty() ? "succeeded" : "failed"}});
                                           if (std::all_of(outcomes.begin(), outcomes.end(), [](const auto& o) { return o.finished; })) describe(outcomes, true);
                                         },
                                         retryable ? MergedStreams::Retry(rerun) : MergedStreams::Retry(),
                                         &runtime.stream_memory, 1,
                                         // A quarter of what a node waits before it drops a stream nobody takes anything of.
                                         std::chrono::milliseconds(runtime.config.cluster_stream_idle_seconds * 250));
}

// A bulk pull between nodes (a stage's rows) is read as several streams at once: one stream
// of the client is slower than the server (and the network).
constexpr int kBulkPartitions = 8;

// A stage id names a registry entry and, spilled, a file: letters, digits, '-' and '_' only.
void RequireStageId(const std::string& id, const char* function) {
  const bool plain = !id.empty() && id.size() <= 128 &&
                     std::all_of(id.begin(), id.end(), [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_'; });
  if (!plain) throw Error(ErrorCode::kSqlError, std::string(function) + "(): a stage id is letters, digits, '-' and '_' (at most 128), not " + SqlLiteral(id), "22023");
}

// hardcharger_cluster_stage(id, node): the rows a stage of a distributed statement left on
// `node` (cluster_stages.hpp), for the fragments and the merge after it. On the node that
// holds them, read here; elsewhere, pulled from that node over the cluster port as the
// session's own principal (a stage is its principal's: nobody else's id names it).
std::shared_ptr<arrow::RecordBatchReader> ClusterStageStream(Runtime& runtime, const Session& caller, const std::string& id,
                                                             const std::string& node, std::optional<int64_t>* cardinality,
                                                             const boost::json::value& admission) {
  if (runtime.cluster == nullptr || !runtime.mint_token) {
    throw Error(ErrorCode::kSqlError, "this server is in no cluster: cluster-wide functions need cluster_port", "42501");
  }
  RequireStageId(id, "hardcharger_cluster_stage");
  if (node.empty() || node == runtime.cluster->options().node_name) {
    // A stage in the engine's buffer pool is read block by block, never pinned whole.
    const std::string owner = StageOwnerOf(caller.NodePrincipal());
    if (auto stored = runtime.stages.Read(id, owner, cardinality)) return stored;
    auto table = runtime.stages.Get(id, owner, cardinality);
    if (!table) throw Error(ErrorCode::kSqlError, "no stage " + id + " on this node (it ran, or never did)", "42P01");
    return TableReader(table);
  }
  const std::string token = runtime.mint_token(caller.NodePrincipal(&admission));
  const std::string sql = "SELECT * FROM hardcharger_cluster_stage(" + SqlLiteral(id) + ", NULL)";
  std::vector<NodeStream> streams = runtime.cluster->AskAsStreams(token, caller.BindInternal(sql), {node}, kBulkPartitions);
  if (streams.empty()) throw Error(ErrorCode::kExecutionError, "stage " + id + ": no answer from node " + node);
  NodeStream& stream = streams.front();
  if (!stream.error.empty()) throw Error(ErrorCode::kExecutionError, "stage " + id + " could not be read from node " + node + ": " + stream.error);
  if (!stream.reader) throw Error(ErrorCode::kExecutionError, "stage " + id + ": node " + node + " gave no rows");
  return std::make_shared<HeldStream>(std::move(stream), "stage " + id);
}

// hardcharger_cluster_stages(): the stages this node holds now (administrators).
std::shared_ptr<arrow::RecordBatch> ClusterStagesTable(Runtime& runtime, const Session& viewer) {
  RequireFullAdmin(viewer);
  arrow::StringBuilder id, principal;
  arrow::Int64Builder rows, bytes;
  arrow::BooleanBuilder declared_only, spilled;
  arrow::TimestampBuilder created_at(arrow::timestamp(arrow::TimeUnit::MICRO, "UTC"), arrow::default_memory_pool());
  for (const ClusterStageInfo& stage : runtime.stages.List()) {
    (void)id.Append(stage.id);
    (void)principal.Append(stage.principal.substr(0, stage.principal.find('\n')));  // the user's name (StageOwnerOf)
    (void)rows.Append(stage.rows);
    (void)bytes.Append(stage.bytes);
    (void)declared_only.Append(stage.declared_only);
    (void)spilled.Append(stage.spilled);
    (void)created_at.Append(std::chrono::duration_cast<std::chrono::microseconds>(stage.created_at.time_since_epoch()).count());
  }
  auto schema = arrow::schema({arrow::field("id", arrow::utf8()), arrow::field("principal", arrow::utf8()),
                               arrow::field("rows", arrow::int64()), arrow::field("bytes", arrow::int64()),
                               arrow::field("declared_only", arrow::boolean()), arrow::field("spilled", arrow::boolean()),
                               arrow::field("created_at", arrow::timestamp(arrow::TimeUnit::MICRO, "UTC"))});
  std::vector<std::shared_ptr<arrow::Array>> columns{id.Finish().ValueOrDie(), principal.Finish().ValueOrDie(),
                                                     rows.Finish().ValueOrDie(), bytes.Finish().ValueOrDie(),
                                                     declared_only.Finish().ValueOrDie(), spilled.Finish().ValueOrDie(),
                                                     created_at.Finish().ValueOrDie()};
  return arrow::RecordBatch::Make(schema, columns[0]->length(), columns);
}

// hardcharger_cluster_objects(): the cluster objects log (cluster_objects.hpp) as this
// node has read it: what was made where and by whom, and whether this node applied it.
// Never the statement itself (a secret's or an ATTACH's credentials are in it).
std::shared_ptr<arrow::RecordBatch> ClusterObjectsTable(Runtime& runtime, const Session& viewer) {
  RequireFullAdmin(viewer);
  if (runtime.cluster == nullptr) {
    throw Error(ErrorCode::kSqlError, "this server is in no cluster: cluster-wide functions need cluster_port", "42501");
  }
  arrow::Int64Builder seq;
  arrow::StringBuilder kind, name, created_by, origin_node, origin_instance, error;
  arrow::TimestampBuilder created_at(Timestamptz(), arrow::default_memory_pool());
  arrow::BooleanBuilder applied;
  for (const auto& r : runtime.cluster->Objects()) {
    (void)seq.Append(r.seq); (void)kind.Append(r.kind); (void)name.Append(r.name); (void)created_by.Append(r.created_by);
    (void)origin_node.Append(r.origin_node); (void)origin_instance.Append(r.origin_instance);
    (void)created_at.Append(ToMicros(r.created_at)); (void)applied.Append(r.applied);
    (void)(r.error.empty() ? error.AppendNull() : error.Append(r.error));
  }
  auto finish = [](auto& builder) { return builder.Finish().ValueOrDie(); };
  auto seqs = finish(seq);
  return arrow::RecordBatch::Make(
      arrow::schema({arrow::field("seq", arrow::int64()), arrow::field("kind", arrow::utf8()),
                     arrow::field("name", arrow::utf8()), arrow::field("created_by", arrow::utf8()),
                     arrow::field("origin_node", arrow::utf8()), arrow::field("origin_instance", arrow::utf8()),
                     arrow::field("created_at", Timestamptz()), arrow::field("applied", arrow::boolean()),
                     arrow::field("error", arrow::utf8())}),
      seqs->length(),
      {seqs, finish(kind), finish(name), finish(created_by), finish(origin_node), finish(origin_instance),
       finish(created_at), finish(applied), finish(error)});
}

std::shared_ptr<arrow::RecordBatch> LiveQueriesTable(Runtime& runtime, const Session& viewer) {
  RequireFullAdmin(viewer);
  if (!runtime.instrumentation)
    throw Error(ErrorCode::kSqlError, "SQL Monitor requires instrumentation: start the server with --enable-instrumentation");
  arrow::StringBuilder id, statement, session, user, sql, status, error, reason, tag, distribution;
  arrow::Int64Builder rows;
  arrow::TimestampBuilder start(Timestamptz(), arrow::default_memory_pool()), end(Timestamptz(), arrow::default_memory_pool()),
      enqueue(Timestamptz(), arrow::default_memory_pool()), fetch_start(Timestamptz(), arrow::default_memory_pool()),
      fetch_end(Timestamptz(), arrow::default_memory_pool()), close(Timestamptz(), arrow::default_memory_pool());
  auto time = [](auto& builder, const std::optional<WallTime>& value) { (void)(value ? builder.Append(ToMicros(*value)) : builder.AppendNull()); };
  for (const auto& r : runtime.instrumentation->MonitorRecords()) {
    (void)id.Append(r.execution_id); (void)statement.Append(r.statement_id);
    (void)session.Append(r.session_id); (void)user.Append(r.username); (void)sql.Append(r.sql); (void)tag.Append(r.query_tag);
    const bool timed_out = r.cancel_reason == "timeout" || r.cancel_reason == "queue_timeout";
    (void)status.Append(timed_out ? "timeout" : r.fetch_start && !r.fetch_end && !r.cursor_close ? "fetching" : r.status);
    (void)error.Append(r.error); (void)reason.Append(r.cancel_reason); (void)rows.Append(r.rows);
    (void)(r.distribution.empty() ? distribution.AppendNull() : distribution.Append(r.distribution));
    (void)start.Append(ToMicros(r.start)); time(end, r.end); time(enqueue, r.enqueue_time);
    time(fetch_start, r.fetch_start); time(fetch_end, r.fetch_end); time(close, r.cursor_close);
  }
  std::vector<std::shared_ptr<arrow::Array>> arrays;
  std::vector<std::shared_ptr<arrow::Field>> fields;
  auto finish = [&](std::string name, auto& builder) {
    auto array = builder.Finish().ValueOrDie();
    fields.push_back(arrow::field(std::move(name), array->type())); arrays.push_back(std::move(array));
  };
  finish("execution_id", id); finish("statement_id", statement); finish("session_id", session); finish("username", user);
  finish("query_tag", tag);
  finish("sql_text", sql); finish("status", status); finish("error_message", error); finish("cancel_reason", reason);
  finish("rows_fetched", rows); finish("execution_start_time", start); finish("execution_end_time", end);
  finish("enqueue_time", enqueue); finish("fetch_start_time", fetch_start); finish("fetch_end_time", fetch_end); finish("cursor_close_time", close);
  finish("distribution", distribution);
  const auto count = arrays.front()->length();
  return arrow::RecordBatch::Make(arrow::schema(fields), count, arrays);
}

// Read a target's settings without running SQL inside its transaction or waiting on
// its statement queue. The registry lock pins its lifetime; settings have their own lock.
std::shared_ptr<arrow::RecordBatch> SessionSettingsTable(Runtime& runtime, const Session& viewer,
                                                         const std::string& id) {
  RequireFullAdmin(viewer);
  std::shared_ptr<arrow::RecordBatch> result;
  runtime.sessions.ForEach([&](Session& target) {
    if (target.id() == id && !target.killed()) result = SettingsTable(target);
  });
  if (!result) throw Error(ErrorCode::kSqlError, "Session '" + id + "' not found", "42704");
  return result;
}

// ---- hardcharger_cancel(session_id) ----

struct CancelBinding {
  Runtime* runtime;
  Session* session;  // the caller
};

void CancelBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_scalar_function_bind_info_handle result,
                duckdb_v2_context_handle, duckdb_v2_error_info_handle* err) {
  Guarded(err, [&] {
    void* user = nullptr;
    Call([&](auto* e) { return duckdb_v2_function_bind_get_user_data(info, &user, e); });
    Session* caller = CurrentSession();
    if (caller == nullptr) {
      throw Error(ErrorCode::kSqlError, "hardcharger_cancel() is only available in a client session");
    }
    caller->RequireWritableSqlFunction();
    duckdb_v2_opaque data{new CancelBinding{static_cast<Runtime*>(user), caller},
                          [](void* p) { delete static_cast<CancelBinding*>(p); }, nullptr};
    Call([&](auto* e) { return duckdb_v2_scalar_function_bind_set_bind_data(result, &data, e); });
  });
}

// Cancels what session `id` runs for `caller`; returns whether there was anything.
bool CancelFor(Runtime& runtime, Session& caller, std::string id) {
  caller.RequireWritableSqlFunction();
  std::transform(id.begin(), id.end(), id.begin(), [](unsigned char ch) { return std::tolower(ch); });
  switch (runtime.sessions.Find(id, caller)) {
    case SessionRegistry::Lookup::kOwnSession:
      throw Error(ErrorCode::kSqlError,
                  "hardcharger_cancel() can't cancel the session that calls it: call it from another session",
                  "55000");
    case SessionRegistry::Lookup::kNotFound:
    case SessionRegistry::Lookup::kHidden:
      if (!caller.full_admin()) {
        // The same answer whether or not the session exists: it isn't the caller's.
        throw Error(ErrorCode::kPermissionDenied,
                    "Session '" + id + "' is not one of your sessions: only an administrator without "
                    "catalog_access rules may cancel another user's session",
                    "42501");
      }
      // Not here: perhaps on another node of the cluster, which runs the same call (a
      // node's own token says it is one, so that call is not forwarded again).
      if (runtime.cluster != nullptr && !caller.principal().claims.contains("cluster_node")) {
        for (const auto& answer : runtime.cluster->Ask("SELECT hardcharger_cancel(" + SqlLiteral(id) + ") AS cancelled", false)) {
          if (!answer.table || answer.table->num_rows() != 1) continue;  // the node has no such session
          const auto scalar = answer.table->column(0)->GetScalar(0);
          const bool cancelled = scalar.ok() && (*scalar)->is_valid &&
                                 (*scalar)->type->id() == arrow::Type::BOOL &&
                                 std::static_pointer_cast<arrow::BooleanScalar>(*scalar)->value;
          Log(LogLevel::kInfo, "hardcharger_cancel() forwarded",
              {{"target", id}, {"node", answer.node_name}, {"user", caller.principal().name},
               {"session_id", caller.id()}, {"cancelled", cancelled ? "true" : "false"}});
          return cancelled;
        }
      }
      throw Error(ErrorCode::kSqlError, "Session '" + id + "' not found", "42704");
    case SessionRegistry::Lookup::kVisible:
      break;
  }
  const auto stopped = CancelSessionWork(runtime, id, chargewire::SessionCancelReason::kCancelled);
  if (!stopped) throw Error(ErrorCode::kSqlError, "Session '" + id + "' not found", "42704");
  Log(LogLevel::kInfo, "hardcharger_cancel()",
      {{"target", id}, {"user", caller.principal().name}, {"session_id", caller.id()},
       {"cancelled", std::to_string(*stopped)}});
  return *stopped > 0;
}

void CancelExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                duckdb_v2_error_info_handle* err) {
  Guarded(err, [&] {
    void* data = nullptr;
    Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_bind_data(info, &data, e); });
    const auto& binding = *static_cast<const CancelBinding*>(data);
    duckdb_v2_factory_handle factory = nullptr;
    Call([&](auto* e) { return duckdb_v2_context_get_factory(context, &factory, e); });
    idx_t rows = 0;
    Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_row_count(info, &rows, e); });
    duckdb_v2_vector_handle input = nullptr;
    Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_arg(info, 0, &input, e); });
    duckdb_v2_vector_handle output = nullptr;
    Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_result(info, &output, e); });
    auto boolean = Type(factory, "BOOLEAN");
    Call([&](auto* e) { return duckdb_v2_vector_set_size(output, rows, e); });  // written row by row
    for (idx_t row = 0; row < rows; row++) {
      chargewire_duckdb::Value in;
      Call([&](auto* e) { return duckdb_v2_vector_get_value(input, row, in.out(), e); });
      bool null = true;
      Call([&](auto* e) { return duckdb_v2_value_is_null(in.get(), &null, e); });
      chargewire_duckdb::Value out;
      if (null) {
        Call([&](auto* e) { return duckdb_v2_value_create_null(factory, boolean.get(), out.out(), e); });
      } else {
        duckdb_v2_str id{};
        Call([&](auto* e) { return duckdb_v2_value_get_varchar(in.get(), &id, e); });
        const bool cancelled = CancelFor(*binding.runtime, *binding.session, std::string(id.ptr, id.len));
        Call([&](auto* e) { return duckdb_v2_value_create_bool(factory, cancelled, out.out(), e); });
      }
      Call([&](auto* e) { return duckdb_v2_vector_set_value(output, row, out.get(), e); });
    }
  });
}

// ---- Sign-in locks: hardcharger_login_locks(), hardcharger_clear_login_lock() ----

void RequireLockAdmin(const Session& session) {
  if (!session.full_admin()) {
    throw Error(ErrorCode::kPermissionDenied,
                "only an administrator without catalog_access rules can see or clear sign-in locks", "42501");
  }
}

LoginGuard& RequireLoginGuard(Runtime& runtime) {
  if (!runtime.login_guard) throw Error(ErrorCode::kSqlError, "this process has no sign-in limits");
  return *runtime.login_guard;
}

std::shared_ptr<arrow::RecordBatch> LoginLocksTable(Runtime& runtime, const Session& viewer) {
  RequireLockAdmin(viewer);
  arrow::StringBuilder scope, user, address;
  arrow::Int64Builder failures, retry;
  arrow::BooleanBuilder locked;
  arrow::TimestampBuilder last_failure(Timestamptz(), arrow::default_memory_pool()),
      locked_until(Timestamptz(), arrow::default_memory_pool()),
      blocked_until(Timestamptz(), arrow::default_memory_pool());
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
  auto time = [](arrow::TimestampBuilder& builder, int64_t ms) {
    (void)(ms > 0 ? builder.Append(ms * 1000) : builder.AppendNull());
  };
  for (const auto& entry : RequireLoginGuard(runtime).List()) {
    (void)scope.Append(entry.scope);
    (void)(entry.user_name.empty() && entry.scope == "address" ? user.AppendNull() : user.Append(entry.user_name));
    (void)(entry.client_address.empty() ? address.AppendNull() : address.Append(entry.client_address));
    (void)failures.Append(entry.failures);
    time(last_failure, entry.last_failure_ms);
    (void)locked.Append(entry.locked_until_ms > 0);
    time(locked_until, entry.locked_until_ms);
    time(blocked_until, entry.blocked_until_ms);
    (void)retry.Append(entry.blocked_until_ms > now ? (entry.blocked_until_ms - now + 999) / 1000 : 0);
  }
  std::vector<std::shared_ptr<arrow::Array>> arrays;
  std::vector<std::shared_ptr<arrow::Field>> fields;
  auto finish = [&](std::string name, auto& builder) {
    auto array = builder.Finish().ValueOrDie();
    fields.push_back(arrow::field(std::move(name), array->type()));
    arrays.push_back(std::move(array));
  };
  finish("scope", scope);
  finish("user_name", user);
  finish("client_address", address);
  finish("failures", failures);
  finish("last_failure_at", last_failure);
  finish("locked", locked);
  finish("locked_until", locked_until);
  finish("blocked_until", blocked_until);
  finish("retry_after_seconds", retry);
  const int64_t length = arrays.empty() ? 0 : arrays.front()->length();
  return arrow::RecordBatch::Make(arrow::schema(fields), length, arrays);
}

void ClearLockBind(duckdb_v2_function_bind_info_handle info, duckdb_v2_scalar_function_bind_info_handle result,
                   duckdb_v2_context_handle, duckdb_v2_error_info_handle* err) {
  Guarded(err, [&] {
    void* user = nullptr;
    Call([&](auto* e) { return duckdb_v2_function_bind_get_user_data(info, &user, e); });
    Session* caller = CurrentSession();
    if (caller == nullptr) {
      throw Error(ErrorCode::kSqlError, "hardcharger_clear_login_lock() is only available in a client session");
    }
    RequireLockAdmin(*caller);
    caller->RequireWritableSqlFunction();
    duckdb_v2_opaque data{new CancelBinding{static_cast<Runtime*>(user), caller},
                          [](void* p) { delete static_cast<CancelBinding*>(p); }, nullptr};
    Call([&](auto* e) { return duckdb_v2_scalar_function_bind_set_bind_data(result, &data, e); });
  });
}

void ClearLockExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                   duckdb_v2_error_info_handle* err) {
  Guarded(err, [&] {
    void* data = nullptr;
    Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_bind_data(info, &data, e); });
    const auto& binding = *static_cast<const CancelBinding*>(data);
    RequireLockAdmin(*binding.session);
    binding.session->RequireWritableSqlFunction();
    LoginGuard& guard = RequireLoginGuard(*binding.runtime);
    duckdb_v2_factory_handle factory = nullptr;
    Call([&](auto* e) { return duckdb_v2_context_get_factory(context, &factory, e); });
    idx_t rows = 0;
    Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_row_count(info, &rows, e); });
    duckdb_v2_vector_handle inputs[2] = {nullptr, nullptr};
    for (idx_t i = 0; i < 2; i++) {
      Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_arg(info, i, &inputs[i], e); });
    }
    duckdb_v2_vector_handle output = nullptr;
    Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_result(info, &output, e); });
    Call([&](auto* e) { return duckdb_v2_vector_set_size(output, rows, e); });  // written row by row
    for (idx_t row = 0; row < rows; row++) {
      std::optional<std::string> args[2];
      for (idx_t i = 0; i < 2; i++) {
        chargewire_duckdb::Value in;
        Call([&](auto* e) { return duckdb_v2_vector_get_value(inputs[i], row, in.out(), e); });
        bool null = true;
        Call([&](auto* e) { return duckdb_v2_value_is_null(in.get(), &null, e); });
        if (null) continue;
        duckdb_v2_str text{};
        Call([&](auto* e) { return duckdb_v2_value_get_varchar(in.get(), &text, e); });
        args[i] = std::string(text.ptr, text.len);
      }
      const int64_t cleared = guard.Clear(args[0], args[1], binding.session->principal().name);
      chargewire_duckdb::Value out;
      Call([&](auto* e) { return duckdb_v2_value_create_bigint(factory, cleared, out.out(), e); });
      Call([&](auto* e) { return duckdb_v2_vector_set_value(output, row, out.get(), e); });
    }
  });
}

void RegisterClearLoginLock(duckdb_v2_connection_handle connection, duckdb_v2_factory_handle factory,
                            Runtime& runtime) {
  ScalarFunction function;
  Call([&](auto* e) { return duckdb_v2_scalar_function_create(factory, function.out(), e); });
  const duckdb_v2_str function_name = Str("hardcharger_clear_login_lock");
  Call([&](auto* e) { return duckdb_v2_scalar_function_set_name(function.get(), &function_name, e); });
  duckdb_v2_function_signature_handle signature = nullptr;
  Call([&](auto* e) { return duckdb_v2_scalar_function_get_signature(function.get(), &signature, e); });
  auto varchar = Type(factory, "VARCHAR");
  for (const auto parameter : {"user_name", "client_address"}) {
    const auto field = Str(parameter);
    Call([&](auto* e) {
      return duckdb_v2_function_signature_add_parameter(signature, &field, varchar.get(), nullptr,
                                                        DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY, e);
    });
  }
  auto bigint = Type(factory, "BIGINT");
  Call([&](auto* e) { return duckdb_v2_function_signature_set_return_type(signature, bigint.get(), e); });
  // It acts: never folded at planning, never shared between rows or statements; NULL
  // arguments mean "every user" / "every address", so it must see them.
  Call([&](auto* e) {
    return duckdb_v2_scalar_function_set_property(function.get(), DUCKDB_V2_FUNCTION_PROPERTY_STABILITY,
                                                  DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_VOLATILE, e);
  });
  Call([&](auto* e) {
    return duckdb_v2_scalar_function_set_property(function.get(), DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING,
                                                  DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING_SPECIAL, e);
  });
  duckdb_v2_opaque user{&runtime, nullptr, nullptr};
  Call([&](auto* e) { return duckdb_v2_scalar_function_set_user_data(function.get(), &user, e); });
  Call([&](auto* e) { return duckdb_v2_scalar_function_set_bind_callback(function.get(), ClearLockBind, e); });
  Call([&](auto* e) { return duckdb_v2_scalar_function_set_exec_callback(function.get(), ClearLockExec, e); });
  Call([&](auto* e) { return duckdb_v2_connection_register_scalar_function(connection, function.get(), e); });
}

// Session setting mutations are volatile and run only during execution, never while
// describing/preparing the statement. ApplySetting remains the type/scope validator.
void SessionSettingExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                        duckdb_v2_error_info_handle* err, bool reset) {
  Guarded(err, [&] {
    void* data = nullptr;
    Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_bind_data(info, &data, e); });
    const auto& binding = *static_cast<const CancelBinding*>(data);
    RequireFullAdmin(*binding.session);
    binding.session->RequireWritableSqlFunction();
    duckdb_v2_factory_handle factory = nullptr;
    Call([&](auto* e) { return duckdb_v2_context_get_factory(context, &factory, e); });
    idx_t rows = 0;
    Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_row_count(info, &rows, e); });
    duckdb_v2_vector_handle output = nullptr;
    Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_result(info, &output, e); });
    Call([&](auto* e) { return duckdb_v2_vector_set_size(output, rows, e); });
    for (idx_t row = 0; row < rows; ++row) {
      std::vector<std::string> args;
      for (idx_t i = 0; i < (reset ? 2u : 3u); ++i) {
        duckdb_v2_vector_handle input = nullptr;
        Call([&](auto* e) { return duckdb_v2_scalar_function_exec_get_arg(info, i, &input, e); });
        chargewire_duckdb::Value value;
        Call([&](auto* e) { return duckdb_v2_vector_get_value(input, row, value.out(), e); });
        bool null = false;
        Call([&](auto* e) { return duckdb_v2_value_is_null(value.get(), &null, e); });
        if (null) throw Error(ErrorCode::kSqlError, "Session setting arguments must not be NULL", "22004");
        duckdb_v2_str text{};
        Call([&](auto* e) { return duckdb_v2_value_get_varchar(value.get(), &text, e); });
        args.emplace_back(text.ptr, text.len);
      }
      std::string name = args[1];
      if (name.starts_with("hardcharger.")) name.erase(0, 12);
      bool found = false;
      binding.runtime->sessions.ForEach([&](Session& target) {
        if (target.id() != args[0] || target.killed()) return;
        found = true;
        ApplySetting(target, {.scope = SettingCommand::Scope::kSession,
                              .reset = reset,
                              .name = name,
                              .value = reset ? "" : args[2]});
      });
      if (!found) throw Error(ErrorCode::kSqlError, "Session '" + args[0] + "' not found", "42704");
      Log(LogLevel::kInfo, "administrator changed session setting",
          {{"user", binding.session->principal().name},
           {"session_id", binding.session->id()},
           {"target", args[0]},
           {"setting", name},
           {"reset", reset ? "true" : "false"}});
      chargewire_duckdb::Value out;
      Call([&](auto* e) { return duckdb_v2_value_create_bool(factory, true, out.out(), e); });
      Call([&](auto* e) { return duckdb_v2_vector_set_value(output, row, out.get(), e); });
    }
  });
}
void SetSessionSettingExec(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context,
                           duckdb_v2_error_info_handle* err) {
  SessionSettingExec(info, context, err, false);
}
void ResetSessionSettingExec(duckdb_v2_scalar_function_exec_info_handle info,
                             duckdb_v2_context_handle context, duckdb_v2_error_info_handle* err) {
  SessionSettingExec(info, context, err, true);
}

void RegisterSessionSetting(duckdb_v2_connection_handle connection, duckdb_v2_factory_handle factory,
                            Runtime& runtime, bool reset) {
  ScalarFunction function;
  Call([&](auto* e) { return duckdb_v2_scalar_function_create(factory, function.out(), e); });
  const auto name = Str(reset ? "hardcharger_reset_session_setting" : "hardcharger_set_session_setting");
  Call([&](auto* e) { return duckdb_v2_scalar_function_set_name(function.get(), &name, e); });
  duckdb_v2_function_signature_handle signature = nullptr;
  Call([&](auto* e) { return duckdb_v2_scalar_function_get_signature(function.get(), &signature, e); });
  auto varchar = Type(factory, "VARCHAR");
  for (const auto parameter : {"session_id", "name", "value"}) {
    if (reset && std::string_view(parameter) == "value") break;
    const auto field = Str(parameter);
    Call([&](auto* e) {
      return duckdb_v2_function_signature_add_parameter(signature, &field, varchar.get(), nullptr,
                                                        DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY, e);
    });
  }
  auto boolean = Type(factory, "BOOLEAN");
  Call([&](auto* e) { return duckdb_v2_function_signature_set_return_type(signature, boolean.get(), e); });
  Call([&](auto* e) {
    return duckdb_v2_scalar_function_set_property(function.get(), DUCKDB_V2_FUNCTION_PROPERTY_STABILITY,
                                                  DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_VOLATILE, e);
  });
  duckdb_v2_opaque user{&runtime, nullptr, nullptr};
  Call([&](auto* e) { return duckdb_v2_scalar_function_set_user_data(function.get(), &user, e); });
  Call([&](auto* e) { return duckdb_v2_scalar_function_set_bind_callback(function.get(), CancelBind, e); });
  Call([&](auto* e) {
    return duckdb_v2_scalar_function_set_exec_callback(
        function.get(), reset ? ResetSessionSettingExec : SetSessionSettingExec, e);
  });
  Call([&](auto* e) { return duckdb_v2_connection_register_scalar_function(connection, function.get(), e); });
}

void RegisterCancel(duckdb_v2_connection_handle connection, duckdb_v2_factory_handle factory, Runtime& runtime) {
  ScalarFunction function;
  Call([&](auto* e) { return duckdb_v2_scalar_function_create(factory, function.out(), e); });
  const duckdb_v2_str function_name = Str("hardcharger_cancel");
  Call([&](auto* e) { return duckdb_v2_scalar_function_set_name(function.get(), &function_name, e); });
  duckdb_v2_function_signature_handle signature = nullptr;
  Call([&](auto* e) { return duckdb_v2_scalar_function_get_signature(function.get(), &signature, e); });
  auto varchar = Type(factory, "VARCHAR");
  const duckdb_v2_identifier_t parameter = Str("session_id");
  Call([&](auto* e) {
    return duckdb_v2_function_signature_add_parameter(signature, &parameter, varchar.get(), nullptr,
                                                      DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY, e);
  });
  auto boolean = Type(factory, "BOOLEAN");
  Call([&](auto* e) { return duckdb_v2_function_signature_set_return_type(signature, boolean.get(), e); });
  // It acts: never folded at planning, never shared between rows or statements.
  Call([&](auto* e) {
    return duckdb_v2_scalar_function_set_property(function.get(), DUCKDB_V2_FUNCTION_PROPERTY_STABILITY,
                                                  DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_VOLATILE, e);
  });
  duckdb_v2_opaque user{&runtime, nullptr, nullptr};
  Call([&](auto* e) { return duckdb_v2_scalar_function_set_user_data(function.get(), &user, e); });
  Call([&](auto* e) { return duckdb_v2_scalar_function_set_bind_callback(function.get(), CancelBind, e); });
  Call([&](auto* e) { return duckdb_v2_scalar_function_set_exec_callback(function.get(), CancelExec, e); });
  Call([&](auto* e) { return duckdb_v2_connection_register_scalar_function(connection, function.get(), e); });
}

}  // namespace

bool ClusterNodeUnreachable(const std::string& error) { return NodeUnreachable(error); }

// The cluster node an error says was lost, among `nodes`, without `self`: the last one it
// names. A node that passes on what it heard puts its own name in front ("reading node
// node-b's rows failed: ... node node-c was lost ..."), so the node named last is where the
// error began; the ones before it only relayed it and are alive. (On Linux the relay was
// usually this node, never counted; a node killed on Windows reached a peer first, and both
// were counted lost, leaving too few to plan again.) Another node lost at once is found by
// the next attempt. A plain scan: the text is server-made, but it carries SQL and paths, so
// no regular expression runs over it.
std::vector<std::string> ClusterLostNodeNamedIn(const std::string& error, const std::vector<std::string>& nodes,
                                                const std::string& self) {
  std::string last;
  for (std::size_t at = error.find("node "); at != std::string::npos; at = error.find("node ", at + 5)) {
    const std::size_t from = at + 5;
    for (const auto& node : nodes) {
      if (node == self || error.compare(from, node.size(), node) != 0) continue;
      const std::size_t end = from + node.size();
      const char next = end < error.size() ? error[end] : ' ';
      if (next != ' ' && next != '\'' && next != ':' && next != ',' && next != ';') continue;  // a longer name
      last = node;
    }
  }
  if (last.empty()) return {};
  return {last};
}

void RegisterSqlFunctions(duckdb_v2_connection_handle connection, Runtime& runtime) {
  duckdb_v2_factory_handle factory = nullptr;
  Call([&](auto* e) { return duckdb_v2_connection_get_factory(connection, &factory, e); });

  using Fn = std::function<ContextValue(Runtime&, const Session*)>;
  auto text = [](auto get) -> Fn {
    return [get](Runtime& r, const Session* s) { return ContextValue{get(r, s), std::nullopt, std::nullopt}; };
  };
  const std::vector<std::tuple<std::string, std::string_view, Fn>> scalars = {
      {"USER", "VARCHAR", text([](Runtime&, const Session* s) -> std::optional<std::string> {
         return s ? std::optional(s->principal().name) : std::nullopt;
       })},
      {"ROLE", "VARCHAR", text([](Runtime&, const Session* s) -> std::optional<std::string> {
         return s ? std::optional(s->principal().role) : std::nullopt;
       })},
      {"IS_FULL_ADMIN", "BOOLEAN", [](Runtime&, const Session* s) { return ContextValue{std::nullopt, s && s->full_admin(), std::nullopt}; }},
      // A store user's session acting as System Admin right now (SET ROLE SYSTEM ADMIN).
      {"IS_SYSTEM_ADMIN", "BOOLEAN",
       [](Runtime&, const Session* s) { return ContextValue{std::nullopt, s && s->system_admin(), std::nullopt}; }},
      // What SET ROLE made active: a role, 'SYSTEM ADMIN', or NULL for all of the user's roles.
      {"ACTIVE_ROLE", "VARCHAR", text([](Runtime&, const Session* s) -> std::optional<std::string> {
         const std::string role = s ? s->active_role() : std::string();
         return role.empty() ? std::nullopt : std::optional(role);
       })},
      {"VERSION", "VARCHAR",
       text([](Runtime&, const Session*) -> std::optional<std::string> { return std::string(kVersion); })},
      {"CURRENT_SESSION", "VARCHAR", text([](Runtime&, const Session* s) -> std::optional<std::string> {
         return s ? std::optional(s->id()) : std::nullopt;
       })},
      {"CURRENT_INSTANCE", "VARCHAR",
       text([](Runtime& r, const Session*) -> std::optional<std::string> { return r.instance_id; })},
      {"CURRENT_CLUSTER", "VARCHAR", text([](Runtime& r, const Session*) -> std::optional<std::string> {
         return r.config.cluster_id.empty() ? std::nullopt : std::optional(r.config.cluster_id);
       })},
      {"INSTRUMENTATION_ENABLED", "BOOLEAN",
       [](Runtime& r, const Session*) { return ContextValue{std::nullopt, r.instrumentation != nullptr, std::nullopt}; }},
      // This node's place among the cluster's live nodes (0-based, by node name) and how
      // many there are: the same SQL on every node then takes its own share of a scan
      // (WHERE hash(filename) % HARDCHARGER_CLUSTER_SIZE() = HARDCHARGER_CLUSTER_RANK()).
      // Outside a cluster: 0 of 1.
      {"CLUSTER_RANK", "BIGINT", [](Runtime& r, const Session*) {
         return ContextValue{std::nullopt, std::nullopt, r.cluster ? r.cluster->RankAmongLive().first : int64_t{0}};
       }},
      {"CLUSTER_SIZE", "BIGINT", [](Runtime& r, const Session*) {
         return ContextValue{std::nullopt, std::nullopt, r.cluster ? r.cluster->RankAmongLive().second : int64_t{1}};
       }},
      // This node's name (cluster_node_name): what a planned fragment's file list is keyed by.
      // While the plan-based planner optimizes a statement for the nodes, a call the statement
      // makes is left for each node to answer (ContextValue::elsewhere).
      {"CLUSTER_NODE", "VARCHAR", [](Runtime& r, const Session*) {
         if (PlanningForTheNodes()) return ContextValue{std::nullopt, std::nullopt, std::nullopt, true};
         return ContextValue{r.cluster ? std::optional(r.cluster->options().node_name) : std::nullopt, std::nullopt,
                             std::nullopt, false};
       }},
      {"INSTRUMENTATION_CATALOG", "VARCHAR", text([](Runtime& r, const Session*) -> std::optional<std::string> {
         return r.instrumentation ? std::optional(r.instrumentation->catalog()) : std::nullopt;
       })},
      {"INSTRUMENTATION_SCHEMA", "VARCHAR", text([](Runtime& r, const Session*) -> std::optional<std::string> {
         return r.instrumentation ? std::optional(r.instrumentation->schema()) : std::nullopt;
       })},
  };
  for (const auto& [suffix, type, value] : scalars) {
    RegisterScalar(connection, factory, runtime, "HARDCHARGER_" + std::string(suffix), type, value);
  }

  RegisterTable(connection, factory, runtime, "hardcharger_settings", [](Runtime&, const Session* s, const TableArgs&) {
    return SettingsTable(RequireSession(s, "hardcharger_settings"));
  });
  RegisterTable(connection, factory, runtime, "hardcharger_sessions", [](Runtime& r, const Session* s, const TableArgs&) {
    return SessionsTable(r, RequireSession(s, "hardcharger_sessions"));
  });
  RegisterTable(connection, factory, runtime, "hardcharger_metrics",
                [](Runtime& r, const Session*, const TableArgs&) { return MetricsTable(r); });
  RegisterTable(connection, factory, runtime, "hardcharger_active_connections",
                [](Runtime& r, const Session* s, const TableArgs&) {
                  return ActiveConnectionsTable(r, RequireSession(s, "hardcharger_active_connections"));
                });
  RegisterTable(connection, factory, runtime, "hardcharger_server_info",
                [](Runtime& r, const Session* s, const TableArgs&) {
                  return ServerInfoTable(r, RequireSession(s, "hardcharger_server_info"));
                });
  RegisterTable(connection, factory, runtime, "hardcharger_monitor_info", [](Runtime& r, const Session* s, const TableArgs&) {
    return MonitorInfoTable(r, RequireSession(s, "hardcharger_monitor_info"));
  });
  RegisterTable(connection, factory, runtime, "hardcharger_live_queries", [](Runtime& r, const Session* s, const TableArgs&) {
    return LiveQueriesTable(r, RequireSession(s, "hardcharger_live_queries"));
  });
  RegisterTable(connection, factory, runtime, "hardcharger_cluster_members", [](Runtime& r, const Session* s, const TableArgs&) {
    return ClusterMembersTable(r, RequireSession(s, "hardcharger_cluster_members"));
  });
  RegisterTable(connection, factory, runtime, "hardcharger_cluster_query",
                [](Runtime& r, const Session* s, const TableArgs& args) {
                  return ClusterQueryTable(r, RequireSession(s, "hardcharger_cluster_query"),
                                           !args.empty() && args[0] ? *args[0] : std::string());
                },
                {"sql"});
  RegisterTable(connection, factory, runtime, "hardcharger_local_cluster", [](Runtime& r, const Session* s, const TableArgs&) {
    return LocalClusterTable(RequireLocalCluster(r, RequireSession(s, "hardcharger_local_cluster"), "hardcharger_local_cluster").Nodes());
  });
  RegisterTable(connection, factory, runtime, "hardcharger_local_cluster_stop",
                [](Runtime& r, const Session* s, const TableArgs& args) {
                  return LocalClusterAction(r, RequireSession(s, "hardcharger_local_cluster_stop"),
                                            "hardcharger_local_cluster_stop", args, false);
                },
                {"node", "how"});
  RegisterTable(connection, factory, runtime, "hardcharger_local_cluster_start",
                [](Runtime& r, const Session* s, const TableArgs& args) {
                  return LocalClusterAction(r, RequireSession(s, "hardcharger_local_cluster_start"),
                                            "hardcharger_local_cluster_start", args, true);
                },
                {"node"});
  RegisterTable(connection, factory, runtime, "hardcharger_local_cluster_sample",
                [](Runtime& r, const Session* s, const TableArgs& args) {
                  return LocalClusterSampleRows(r, RequireSession(s, "hardcharger_local_cluster_sample"), args);
                },
                {"scale"});
  RegisterTable(connection, factory, runtime, "hardcharger_cluster_sessions", [](Runtime& r, const Session* s, const TableArgs&) {
    return ClusterQueryTable(r, RequireSession(s, "hardcharger_cluster_sessions"), "SELECT * FROM hardcharger_sessions()");
  });
  RegisterStreamingTable(connection, factory, runtime, "hardcharger_cluster_fragments",
                [](Runtime& r, const Session* s, const TableArgs& args, std::optional<int64_t>* cardinality, const boost::json::value& admission) {
                  // `rows`: the planner's estimate of what the fragments give together, for
                  // the optimizer of the statement that reads them (it has no other).
                  if (cardinality && args.size() > 4 && args[4]) {
                    int64_t rows = 0;
                    const auto parsed = std::from_chars(args[4]->data(), args[4]->data() + args[4]->size(), rows);
                    if (parsed.ec == std::errc() && parsed.ptr == args[4]->data() + args[4]->size() && rows >= 0) *cardinality = rows;
                  }
                  if (PlannedShapes::Active()) {
                    // Bound by the planner for a stage's columns: the columns it declared for the
                    // stage this reads, and nothing started on any node.
                    auto shape = PlannedShapes::Of(args.size() > 2 && args[2] ? *args[2] : std::string());
                    if (!shape) {
                      throw Error(ErrorCode::kSqlError, "hardcharger_cluster_fragments: the planner reads a stage it declared no columns for", "0A000");
                    }
                    auto none = arrow::RecordBatchReader::Make({}, shape);
                    if (!none.ok()) throw Error(ErrorCode::kInternalError, none.status().message());
                    return std::shared_ptr<arrow::RecordBatchReader>(*none);
                  }
                  return ClusterFragmentsStream(r, RequireSession(s, "hardcharger_cluster_fragments"),
                                               !args.empty() && args[0] ? *args[0] : std::string(),
                                               args.size() > 1 && args[1] ? *args[1] : std::string(),
                                               args.size() > 2 && args[2] ? *args[2] : std::string(),
                                               args.size() > 3 && args[3] ? *args[3] : std::string(), admission);
                },
                {"sql", "nodes", "stage", "retry_nodes", "rows"}, /*parallel=*/true);
  RegisterStreamingTable(connection, factory, runtime, "hardcharger_cluster_stage",
                [](Runtime& r, const Session* s, const TableArgs& args, std::optional<int64_t>* cardinality, const boost::json::value& admission) {
                  return ClusterStageStream(r, RequireSession(s, "hardcharger_cluster_stage"),
                                           !args.empty() && args[0] ? *args[0] : std::string(),
                                           args.size() > 1 && args[1] ? *args[1] : std::string(), cardinality, admission);
                },
                {"id", "node"});
  RegisterTable(connection, factory, runtime, "hardcharger_cluster_exchange_run",
                [](Runtime& r, const Session* s, const TableArgs& args) {
                  return ClusterExchangeRunTable(r, RequireSession(s, "hardcharger_cluster_exchange_run"),
                                                 !args.empty() && args[0] ? *args[0] : std::string(),
                                                 args.size() > 1 && args[1] ? *args[1] : std::string(),
                                                 args.size() > 2 && args[2] ? *args[2] : std::string());
                },
                {"producer", "keys", "consumer"});
  RegisterTable(connection, factory, runtime, "hardcharger_cluster_exchange_endpoint",
                [](Runtime& r, const Session*, const TableArgs&) { return ClusterExchangeEndpointTable(r); });
  RegisterTable(connection, factory, runtime, "hardcharger_exchange_stage_spec",
                [](Runtime& r, const Session* s, const TableArgs& args) {
                  return ExchangeStageSpecTable(r, RequireSession(s, "hardcharger_exchange_stage_spec"),
                                                !args.empty() && args[0] ? *args[0] : std::string());
                },
                {"hash"});
  RegisterTable(connection, factory, runtime, "hardcharger_cluster_stages", [](Runtime& r, const Session* s, const TableArgs&) {
    return ClusterStagesTable(r, RequireSession(s, "hardcharger_cluster_stages"));
  });
  RegisterTable(connection, factory, runtime, "hardcharger_cluster_objects", [](Runtime& r, const Session* s, const TableArgs&) {
    return ClusterObjectsTable(r, RequireSession(s, "hardcharger_cluster_objects"));
  });
  RegisterTable(connection, factory, runtime, "hardcharger_cluster_check", [](Runtime& r, const Session* s, const TableArgs&) {
    return ClusterCheckTable(r, RequireSession(s, "hardcharger_cluster_check"));
  });
  RegisterTable(connection, factory, runtime, "hardcharger_cluster_live_queries", [](Runtime& r, const Session* s, const TableArgs&) {
    return ClusterQueryTable(r, RequireSession(s, "hardcharger_cluster_live_queries"),
                             "SELECT * FROM hardcharger_live_queries()");
  });
  RegisterTable(connection, factory, runtime, "hardcharger_server_settings", [](Runtime&, const Session* s, const TableArgs&) {
    const auto& viewer = RequireSession(s, "hardcharger_server_settings");
    RequireFullAdmin(viewer);
    return SettingsTable(viewer);
  });
  RegisterTable(connection, factory, runtime, "hardcharger_session_settings",
                [](Runtime& r, const Session* s, const TableArgs& args) {
                  const auto& viewer = RequireSession(s, "hardcharger_session_settings");
                  return SessionSettingsTable(r, viewer, !args.empty() && args[0] ? *args[0] : viewer.id());
                },
                {"session_id"});
  RegisterSessionSetting(connection, factory, runtime, false);
  RegisterSessionSetting(connection, factory, runtime, true);
  RegisterCancel(connection, factory, runtime);
  RegisterPolicyContextFunction(connection, factory, PolicyContextFunction::kIsRoleActive);
  RegisterPolicyContextFunction(connection, factory, PolicyContextFunction::kSessionAttribute);
  RegisterTable(connection, factory, runtime, "hardcharger_login_locks", [](Runtime& r, const Session* s, const TableArgs&) {
    return LoginLocksTable(r, RequireSession(s, "hardcharger_login_locks"));
  });
  RegisterClearLoginLock(connection, factory, runtime);
  // The plan-based planner's runtime filters (cluster_runtime_filter.hpp): pure functions of
  // their arguments, the filter a probe reads comes in as a value.
  RegisterRuntimeFilterFunctions(connection);
  // Distinct-count sketches for the plan-based planner's estimates (cluster_ndv.hpp): pure
  // functions of the hashes the caller's own SELECT feeds them.
  RegisterNdvFunctions(connection);
  // Access-control introspection: what the session may see of the store's grants, roles,
  // users and policies. Outside a client session (the system catalog's views are created
  // with them), no rows.
  using authz::AccessTable;
  for (const auto table : {AccessTable::kGrants, AccessTable::kRoleMembers, AccessTable::kRoles, AccessTable::kUsers,
                           AccessTable::kPolicies, AccessTable::kEffectivePrivileges}) {
    const bool takes_user = table == AccessTable::kEffectivePrivileges;
    RegisterTable(
        connection, factory, runtime, authz::AccessTableName(table),
        [table](Runtime&, const Session* s, const TableArgs& args) {
          if (s == nullptr) return authz::EmptyAccessTable(table);
          return s->AccessTableRows(table, args.empty() ? std::nullopt : args[0]);
        },
        takes_user ? std::vector<std::string>{"user_name"} : std::vector<std::string>{});
  }
}

}  // namespace hardcharger
