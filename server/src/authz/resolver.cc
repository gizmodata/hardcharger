#include "authz/resolver.hpp"
#include "authz/triggers.hpp"

#include <openssl/evp.h>

#include <algorithm>

#include <duckdb.hpp>
#include <duckdb/catalog/catalog.hpp>
#include <duckdb/catalog/catalog_entry/macro_catalog_entry.hpp>
#include <duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp>
#include <duckdb/catalog/catalog_entry/schema_catalog_entry.hpp>
#include <duckdb/catalog/catalog_entry_retriever.hpp>
#include <duckdb/catalog/catalog_entry/table_catalog_entry.hpp>
#include <duckdb/catalog/catalog_entry/view_catalog_entry.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/main/database_manager.hpp>
#include <duckdb/parser/expression/cast_expression.hpp>
#include <duckdb/parser/expression/function_expression.hpp>
#include <duckdb/parser/expression/star_expression.hpp>
#include <duckdb/parser/expression/type_expression.hpp>
#include <duckdb/parser/parsed_expression_iterator.hpp>
#include <duckdb/parser/query_node/select_node.hpp>
#include <duckdb/parser/statement/select_statement.hpp>
#include <duckdb/parser/tableref/basetableref.hpp>
#include <duckdb/parser/tableref/table_function_ref.hpp>
#include <duckdb/planner/binder.hpp>
#include <duckdb/planner/expression/bound_function_expression.hpp>
#include <duckdb/planner/expression_iterator.hpp>

#include <duckdb/main/extension_entries.hpp>

#include "authz/duckdb_internal.hpp"
#include "authz/enforcement.hpp"
#include "authz/policies.hpp"

namespace hardcharger::authz {

namespace {

namespace dd = duckdb;
namespace compat = hardcharger::authz::ddb;

// Run `fn` inside a transaction on the session's context (catalog lookups need
// one), turning DuckDB exceptions into a Hardcharger error.
template <typename Fn>
arrow::Status InTransaction(dd::Connection& connection, Fn&& fn) {
  arrow::Status status;
  try {
    connection.context->RunFunctionInTransaction([&] { status = fn(); });
  } catch (const std::exception& e) {
    return AccessControlError(dd::ErrorData(e).Message());
  }
  return status;
}

std::vector<std::string> SchemaPathOf(dd::SchemaCatalogEntry& schema) {
  const auto names = compat::Strs(schema.GetSchemaPath());
  return std::vector<std::string>(names.begin(), names.end());
}

dd::optional_ptr<dd::Catalog> CatalogNamed(dd::ClientContext& context, const std::string& name) {
  return dd::Catalog::GetCatalogEntry(context, dd::Identifier(name));
}

dd::optional_ptr<dd::CatalogEntry> LookUpEntry(dd::ClientContext& context, dd::CatalogType type,
                                               const dd::QualifiedName& name) {
  try {
    return dd::Catalog::GetEntry(context, dd::EntryLookupInfo(type, name), dd::OnEntryNotFound::RETURN_NULL);
  } catch (const std::exception&) {
    return nullptr;  // a catalog without that schema, say: nothing by that name
  }
}

// The entry `name` means, found the way DuckDB binds a name in a statement: its first
// part is a catalog when one by that name is attached (`cat.sch.obj`), else the whole
// qualifier is a schema path in the session's catalog (`sales.payroll.obj`, DuckDB 2.0's
// nested schemas). Nullptr when nothing has that name. A name that reads both ways is
// refused rather than guessed: DuckDB takes the catalog, and a grant that landed on the
// other object would be wrong without anyone noticing.
arrow::Result<dd::optional_ptr<dd::CatalogEntry>> FindEntry(dd::ClientContext& context, dd::CatalogType type,
                                                            const QualifiedName& name) {
  dd::vector<dd::Identifier> path;
  for (const auto& part : name.parts) path.emplace_back(part);
  if (path.empty()) return nullptr;
  dd::optional_ptr<dd::CatalogEntry> entry;
  try {
    dd::CatalogEntryRetriever retriever(context);
    entry = LookUpEntry(context, type, dd::Binder::BindTableName(retriever, dd::QualifiedName::FromPath(path)));
  } catch (const std::exception&) {
    entry = nullptr;
  }
  if (name.parts.size() >= 3 && CatalogNamed(context, name.parts[0])) {
    dd::vector<dd::Identifier> schema_path(path.begin(), path.end() - 1);
    auto other = LookUpEntry(
        context, type,
        dd::QualifiedName::FromCatalogSchema(dd::DatabaseManager::GetDefaultDatabase(context), std::move(schema_path),
                                             path.back()));
    if (other && entry && other.get() != entry.get()) {
      return AccessControlError(name.ToString() + " is ambiguous: it names " + PathOfEntry(*entry).ToString() +
                                " (" + name.parts[0] + " is a catalog) and " + PathOfEntry(*other).ToString() +
                                " (a schema path of the session's catalog); write the nested one with its catalog");
    }
  }
  return entry;
}

// Pin built-in calls before sending a view's SELECT to another session. A
// view-local macro, volatile scalar, or row-expanding expression stays local.
bool QualifyViewExpression(dd::ParsedExpression& expr, dd::CatalogEntryRetriever& lookup, bool& check_overloads) {
  using Kind = dd::ExpressionClass;
  switch (expr.GetExpressionClass()) {
    case Kind::COLUMN_REF:
    case Kind::CONSTANT:
      return true;
    case Kind::STAR: {
      auto& star = expr.Cast<dd::StarExpression>();
      if (star.IsColumns() || star.Expression()) return false;
      for (auto& [name, replacement] : star.ReplaceListMutable()) {
        if (!QualifyViewExpression(*replacement, lookup, check_overloads)) return false;
      }
      return true;
    }
    case Kind::FUNCTION: {
      auto& call = expr.Cast<dd::FunctionExpression>();
      const auto name = dd::Binder::BindTableName(lookup, call.GetQualifiedName());
      auto entry = lookup.GetEntry(dd::EntryLookupInfo(dd::CatalogType::SCALAR_FUNCTION_ENTRY, name),
                                   dd::OnEntryNotFound::RETURN_NULL);
      if (!entry || entry->type != dd::CatalogType::SCALAR_FUNCTION_ENTRY || !entry->ParentCatalog().IsSystemCatalog()) return false;
      const auto& overloads = entry->Cast<dd::ScalarFunctionCatalogEntry>().functions.functions;
      const auto consistent = std::count_if(overloads.begin(), overloads.end(), [](const auto& overload) {
        return overload->GetStability() == dd::FunctionStability::CONSISTENT;
      });
      if (!consistent) return false;
      if (static_cast<std::size_t>(consistent) < overloads.size()) check_overloads = true;
      call.SetQualifiedName(entry->ParentSchema().GetQualifiedName(entry->name));
      call.IsOperatorMutable() = false;  // print the qualified call even for infix operators
      break;
    }
    case Kind::CAST: {
      auto& cast = expr.Cast<dd::CastExpression>();
      auto& target = cast.TargetTypeMutable();
      if (!target.GetChildren().empty()) return false;
      auto type = lookup.GetType(dd::Binder::BindTableName(lookup, target.GetQualifiedName()), dd::OnEntryNotFound::RETURN_NULL);
      const dd::QualifiedName builtin(dd::Identifier("system"), dd::Identifier("main"), target.GetTypeName());
      if (type.id() == dd::LogicalTypeId::INVALID || type != lookup.GetType(builtin, dd::OnEntryNotFound::RETURN_NULL)) return false;
      target.SetQualifiedName(builtin);
      return QualifyViewExpression(*cast.ChildMutable(), lookup, check_overloads);
    }
    case Kind::COMPARISON:
    case Kind::CONJUNCTION:
    case Kind::CASE:
      break;
    default:
      return false;
  }
  bool safe = true;
  dd::ParsedExpressionIterator::EnumerateChildren(expr, [&](dd::ParsedExpression& child) {
    safe = safe && QualifyViewExpression(child, lookup, check_overloads);
  });
  return safe;
}

}  // namespace

ObjectPath PathOfEntry(dd::CatalogEntry& entry) {
  ObjectPath path;
  path.catalog = compat::Str(entry.ParentCatalog().GetName());
  if (entry.type == dd::CatalogType::SCHEMA_ENTRY) {
    path.schema_path = SchemaPathOf(entry.Cast<dd::SchemaCatalogEntry>());
    return path;
  }
  path.schema_path = SchemaPathOf(entry.ParentSchema());
  path.object_name = compat::Str(entry.name);
  return path;
}

std::optional<bool> SessionObjectResolver::ObjectExists(const ObjectPath& object, ObjectType type) {
  std::optional<bool> exists;
  auto status = InTransaction(connection_, [&]() -> arrow::Status {
    auto& context = *connection_.context;
    if (!CatalogNamed(context, object.catalog)) return arrow::Status::OK();
    auto schema = object.schema_path;
    std::string name = object.object_name;
    if (type == ObjectType::kTrigger) {
      if (schema.empty()) return arrow::Status::OK();
      name = schema.back();
      schema.pop_back();
    }
    dd::vector<dd::Identifier> path;
    for (const auto& part : schema) path.emplace_back(part);
    auto entry = dd::Catalog::GetSchema(context, dd::Identifier(object.catalog), path,
                                        dd::OnEntryNotFound::RETURN_NULL);
    if (!entry) {
      exists = false;
    } else if (type == ObjectType::kSchema) {
      exists = true;
    } else {
      auto table = dd::Catalog::GetEntry(context,
          dd::EntryLookupInfo(dd::CatalogType::TABLE_ENTRY,
                             dd::QualifiedName::FromCatalogSchema(dd::Identifier(object.catalog),
                                                                  std::move(path), dd::Identifier(name))),
          dd::OnEntryNotFound::RETURN_NULL);
      // A trigger whose table vanished is stale too; an existing table alone
      // does not prove the trigger still exists, so leave that case untouched.
      if (type != ObjectType::kTrigger || !table) exists = bool(table);
    }
    return arrow::Status::OK();
  });
  return status.ok() ? exists : std::nullopt;
}

arrow::Result<ResolvedObject> SessionObjectResolver::ResolveObject(const QualifiedName& name) {
  ResolvedObject resolved;
  bool found = false;
  ARROW_RETURN_NOT_OK(InTransaction(connection_, [&]() -> arrow::Status {
    auto& context = *connection_.context;
    ARROW_ASSIGN_OR_RAISE(auto entry, FindEntry(context, dd::CatalogType::TABLE_ENTRY, name));
    if (!entry) return arrow::Status::OK();
    if (entry->type != dd::CatalogType::TABLE_ENTRY && entry->type != dd::CatalogType::VIEW_ENTRY) {
      return AccessControlError(name.ToString() + " is not a table or view");
    }
    found = true;
    resolved.path.catalog = compat::Str(entry->ParentCatalog().GetName());
    resolved.path.schema_path = SchemaPathOf(entry->ParentSchema());
    resolved.path.object_name = compat::Str(entry->name);
    if (entry->type == dd::CatalogType::VIEW_ENTRY) {
      resolved.type = ObjectType::kView;
      auto& view = entry->Cast<dd::ViewCatalogEntry>();
      view.BindView(context);  // DuckDB 1.4 keeps a view's names from when it was made
      resolved.columns = ViewColumnNames(view);
      resolved.definition_hash = ViewDefinitionHash(view.GetQuery());
    } else {
      resolved.type = ObjectType::kTable;
      auto& table = entry->Cast<dd::TableCatalogEntry>();
      for (const auto& n : table.GetColumns().GetColumnNames()) resolved.columns.push_back(n);
    }
    return arrow::Status::OK();
  }));
  if (!found) {
    return AccessControlError("table or view " + name.ToString() + " does not exist");
  }
  return resolved;
}

arrow::Result<ObjectPath> SessionObjectResolver::ResolveSequence(const QualifiedName& name) {
  ObjectPath resolved;
  bool found = false;
  ARROW_RETURN_NOT_OK(InTransaction(connection_, [&]() -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(auto entry, FindEntry(*connection_.context, dd::CatalogType::SEQUENCE_ENTRY, name));
    if (!entry || entry->type != dd::CatalogType::SEQUENCE_ENTRY) return arrow::Status::OK();
    found = true;
    resolved = PathOfEntry(*entry);
    return arrow::Status::OK();
  }));
  if (!found) return AccessControlError("sequence " + name.ToString() + " does not exist");
  return resolved;
}

std::optional<SessionObjectResolver::ScanView> SessionObjectResolver::ResolveScanView(const QualifiedName& name) {
  std::optional<ScanView> result;
  const auto status = InTransaction(connection_, [&]() -> arrow::Status {
    auto& context = *connection_.context;
    ARROW_ASSIGN_OR_RAISE(auto entry, FindEntry(context, dd::CatalogType::TABLE_ENTRY, name));
    if (!entry || entry->internal || entry->type != dd::CatalogType::VIEW_ENTRY) return arrow::Status::OK();
    auto& view = entry->Cast<dd::ViewCatalogEntry>();
    if (view.security_type != dd::ViewSecurityType::REGULAR_VIEW) return arrow::Status::OK();
    auto query = view.GetQuery().Copy();
    auto& node = *query->Cast<dd::SelectStatement>().node;
    if (node.type != dd::QueryNodeType::SELECT_NODE) return arrow::Status::OK();
    auto& select = node.Cast<dd::SelectNode>();
    if (!select.from_table || !select.modifiers.empty() || !select.cte_map.map.empty() || select.where_clause ||
        select.having || select.qualify || select.sample || select.from_table->sample ||
        !select.groups.grouping_sets.empty() || !select.groups.group_expressions.empty() ||
        select.aggregate_handling != dd::AggregateHandling::STANDARD_HANDLING) return arrow::Status::OK();

    // DuckDB's view binder prefers the view's schema, then its catalog even for
    // a schema-qualified lookup. The Hardcharger scope also applies to functions.
    auto& schema = view.ParentSchema();
    auto& catalog = view.ParentCatalog();
    dd::CatalogEntryRetriever lookup(context);
    lookup.SetSearchPath({dd::CatalogSearchEntry::FromSchemaPath(catalog.GetName(), schema.GetSchemaPath()),
                          dd::CatalogSearchEntry(catalog.GetName(), dd::Identifier(), true)});
    lookup.SetNameScope(dd::HardchargerNameScope::Of(view, "view"));
    bool check_overloads = false;
    auto& from = *select.from_table;
    if (from.type == dd::TableReferenceType::BASE_TABLE) {
      auto& base = from.Cast<dd::BaseTableRef>();
      auto source = lookup.GetEntry(dd::EntryLookupInfo(dd::CatalogType::TABLE_ENTRY,
                                        dd::Binder::BindTableName(lookup, base.GetQualifiedName())), dd::OnEntryNotFound::RETURN_NULL);
      if (!source || source->type != dd::CatalogType::TABLE_ENTRY) return arrow::Status::OK();
      base.SetQualifiedName(source->ParentSchema().GetQualifiedName(source->name));
    } else if (from.type == dd::TableReferenceType::TABLE_FUNCTION) {
      auto& reader = from.Cast<dd::TableFunctionRef>();
      if (reader.subquery || !reader.function || reader.function->GetExpressionClass() != dd::ExpressionClass::FUNCTION ||
          reader.with_ordinality != dd::OrdinalityType::WITHOUT_ORDINALITY) return arrow::Status::OK();
      auto& call = reader.function->Cast<dd::FunctionExpression>();
      auto source = lookup.GetEntry(dd::EntryLookupInfo(dd::CatalogType::TABLE_FUNCTION_ENTRY,
                                        dd::Binder::BindTableName(lookup, call.GetQualifiedName())), dd::OnEntryNotFound::RETURN_NULL);
      if (!source || source->type != dd::CatalogType::TABLE_FUNCTION_ENTRY || !source->ParentCatalog().IsSystemCatalog()) return arrow::Status::OK();
      call.SetQualifiedName(source->ParentSchema().GetQualifiedName(source->name));
      for (auto& arg : call.GetArgumentsMutable()) {
        if (!QualifyViewExpression(*arg.GetExpressionMutable(), lookup, check_overloads) || check_overloads) {
          return arrow::Status::OK();  // reader arguments are evaluated during binding
        }
      }
    } else {
      return arrow::Status::OK();
    }
    for (auto& column : select.select_list) {
      if (!QualifyViewExpression(*column, lookup, check_overloads)) return arrow::Status::OK();
    }
    if (check_overloads) {
      // Some overloads of an operator depend on the session (e.g. timestamp
      // arithmetic). Check the actual overloads before optimization can fold them.
      auto copy = query->Copy();
      auto bound = dd::Binder::CreateBinder(context)->Bind(*copy);
      if (bound.plan->type != dd::LogicalOperatorType::LOGICAL_PROJECTION) return arrow::Status::OK();
      bool safe = true;
      for (auto& expr : bound.plan->expressions) {
        dd::ExpressionIterator::EnumerateExpression(expr, [&](dd::Expression& child) {
          if (child.GetExpressionClass() == dd::ExpressionClass::BOUND_FUNCTION &&
              child.Cast<dd::BoundFunctionExpression>().Function().GetStability() != dd::FunctionStability::CONSISTENT) safe = false;
        });
      }
      if (!safe) return arrow::Status::OK();
    }
    view.BindView(context);
    result = ScanView{query->ToString(), ViewColumnNames(view)};
    return arrow::Status::OK();
  });
  return status.ok() ? result : std::nullopt;
}

bool SessionObjectResolver::IsTableMacro(const QualifiedName& name) {
  bool found = false;
  auto status = InTransaction(connection_, [&]() -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(auto entry, FindEntry(*connection_.context, dd::CatalogType::TABLE_MACRO_ENTRY, name));
    found = entry && entry->type == dd::CatalogType::TABLE_MACRO_ENTRY;
    return arrow::Status::OK();
  });
  return status.ok() && found;
}

std::vector<std::shared_ptr<dd::MacroFunction>> SessionObjectResolver::MacroDefinitions(const QualifiedName& name,
                                                                                       bool table) {
  std::vector<std::shared_ptr<dd::MacroFunction>> definitions;
  const auto wanted = table ? dd::CatalogType::TABLE_MACRO_ENTRY : dd::CatalogType::MACRO_ENTRY;
  auto status = InTransaction(connection_, [&]() -> arrow::Status {
    // FROM f(...) is looked up as a table function, as DuckDB's binder looks it up: that finds what the
    // call binds to (DuckLake answers that lookup with its own catalog macro first, so its snapshots()
    // wins over a user's macro stored in the lake under the same name).
    ARROW_ASSIGN_OR_RAISE(auto entry, FindEntry(*connection_.context,
                                                table ? dd::CatalogType::TABLE_FUNCTION_ENTRY : wanted, name));
    // DuckDB's and its extensions' own macros (lake.snapshots() and DuckLake's other catalog
    // macros, which DuckLake generates on lookup, as DuckDB does its defaults) are made internal;
    // CREATE MACRO never makes one. So what is not internal is a user's macro, wherever it is
    // stored and whatever its name, and is walked. DuckLake's own are DuckLake calls, which the
    // gate's ducklake_call decides by the catalog they act on.
    if (!entry || entry->type != wanted || entry->internal) return arrow::Status::OK();
    for (const auto& macro : entry->Cast<dd::MacroCatalogEntry>().macros) {
      if (macro) definitions.push_back(std::shared_ptr<dd::MacroFunction>(macro->Copy().release()));
    }
    return arrow::Status::OK();
  });
  if (!status.ok()) definitions.clear();
  return definitions;
}

std::optional<std::string> SessionObjectResolver::DuckLakeMacroCatalog(const QualifiedName& name) {
  std::optional<std::string> catalog;
  // A table function is looked up as one; DuckLake answers with its macro (it loads its
  // built-in macros only for that lookup).
  auto status = InTransaction(connection_, [&]() -> arrow::Status {
    ARROW_ASSIGN_OR_RAISE(auto entry, FindEntry(*connection_.context, dd::CatalogType::TABLE_FUNCTION_ENTRY, name));
    if (entry && entry->type == dd::CatalogType::TABLE_MACRO_ENTRY &&
        compat::Str(entry->ParentCatalog().GetCatalogType()) == "ducklake") {
      catalog = compat::Str(entry->ParentCatalog().GetName());
    }
    return arrow::Status::OK();
  });
  return status.ok() ? catalog : std::nullopt;
}

arrow::Result<ObjectPath> SessionObjectResolver::ResolveSchema(const QualifiedName& name) {
  ObjectPath resolved;
  bool found = false;
  ARROW_RETURN_NOT_OK(InTransaction(connection_, [&]() -> arrow::Status {
    auto& context = *connection_.context;
    // The first part is a catalog when one by that name is attached. An
    // unqualified schema is the session's current database's, never the
    // session-local temp catalog that heads the search path.
    std::string catalog;
    std::vector<std::string> schema_path = name.parts;
    if (name.parts.size() > 1 && CatalogNamed(context, name.parts[0])) {
      catalog = name.parts[0];
      schema_path.erase(schema_path.begin());
    } else {
      catalog = compat::Str(dd::DatabaseManager::GetDefaultDatabase(context));
    }
    dd::optional_ptr<dd::SchemaCatalogEntry> schema;
    dd::vector<dd::Identifier> path;
    for (const auto& part : schema_path) path.emplace_back(part);
    // An unqualified schema lives in the session's default catalog; DuckDB 2.x
    // spells "no catalog given" as InvalidCatalog(), not an empty identifier.
    schema = dd::Catalog::GetSchema(context, dd::Identifier(catalog), path,
                                    dd::OnEntryNotFound::RETURN_NULL);
    if (!schema) return arrow::Status::OK();
    if (schema_path.size() < name.parts.size()) {
      // The first part was taken as a catalog; the whole name may also be a schema path
      // of the session's catalog (nested schemas). Refuse the name rather than guess.
      dd::vector<dd::Identifier> whole;
      for (const auto& part : name.parts) whole.emplace_back(part);
      dd::optional_ptr<dd::SchemaCatalogEntry> nested;
      try {
        nested = dd::Catalog::GetSchema(context, dd::DatabaseManager::GetDefaultDatabase(context), whole,
                                        dd::OnEntryNotFound::RETURN_NULL);
      } catch (const std::exception&) {
        nested = nullptr;
      }
      if (nested && nested.get() != schema.get()) {
        return AccessControlError(name.ToString() + " is ambiguous: it names schema " +
                                  PathOfEntry(*schema).ToString() + " (" + name.parts[0] +
                                  " is a catalog) and schema " + PathOfEntry(*nested).ToString() +
                                  " (a schema path of the session's catalog); write the nested one with its catalog");
      }
    }
    found = true;
    resolved.catalog = compat::Str(schema->ParentCatalog().GetName());
    resolved.schema_path = SchemaPathOf(*schema);
    return arrow::Status::OK();
  }));
  if (!found) return AccessControlError("schema " + name.ToString() + " does not exist");
  return resolved;
}

arrow::Result<ObjectPath> SessionObjectResolver::ResolveTableFunction(const QualifiedName& name, bool granting) {
  if (name.parts.size() != 1 || name.parts[0].empty()) {
    return AccessControlError("a table function is named by its name alone (" + name.ToString() +
                              "): table functions live in no catalog or schema");
  }
  ObjectPath function;
  function.object_name = FoldIdentifier(name.parts[0]);
  if (!granting) return function;
  if (auto refusal = UngrantableTableFunction(function.object_name)) return AccessControlError(*refusal);
  bool found = false;
  ARROW_RETURN_NOT_OK(InTransaction(connection_, [&]() -> arrow::Status {
    dd::vector<dd::Identifier> lookup{dd::Identifier("system"), dd::Identifier(DEFAULT_SCHEMA),
                                      dd::Identifier(function.object_name)};
    try {
      found = dd::Catalog::GetEntry(*connection_.context,
                                    dd::EntryLookupInfo(dd::CatalogType::TABLE_FUNCTION_ENTRY,
                                                        dd::QualifiedName::FromPath(lookup)),
                                    dd::OnEntryNotFound::RETURN_NULL) != nullptr;
    } catch (const std::exception&) {
      found = false;
    }
    return arrow::Status::OK();
  }));
  if (!found) {
    // One an extension would autoload when it is first called counts as present.
    for (const auto& entry : dd::EXTENSION_FUNCTIONS) {
      if (entry.type == dd::CatalogType::TABLE_FUNCTION_ENTRY && IdentifiersEqual(entry.name, function.object_name)) {
        found = true;
        break;
      }
    }
  }
  if (!found) {
    return AccessControlError("table function " + function.object_name +
                              " does not exist: load the extension that provides it first");
  }
  return function;
}

arrow::Result<std::string> SessionObjectResolver::ResolveCatalog(const std::string& name) {
  std::string resolved;
  ARROW_RETURN_NOT_OK(InTransaction(connection_, [&]() -> arrow::Status {
    auto catalog = CatalogNamed(*connection_.context, name);
    if (catalog) resolved = compat::Str(catalog->GetName());
    return arrow::Status::OK();
  }));
  if (resolved.empty()) return AccessControlError("catalog " + name + " does not exist");
  return resolved;
}

namespace {

// A sample session for trying policy SQL: no roles, no attributes.
PolicyContext TrialContext() {
  PolicyContext context;
  context.user_name = "hardcharger_policy_check";
  return context;
}

// Prepare `sql` on the session's connection; the error, if any, as a refusal.
arrow::Status TryPrepare(dd::Connection& connection, const std::string& sql,
                         const std::string& what) {
  auto prepared = connection.Prepare(sql);
  if (prepared->HasError()) {
    return arrow::Status::Invalid("Hardcharger access control: " + what + ": " +
                                  prepared->GetError());
  }
  return arrow::Status::OK();
}

// A policy on `table` is bound under its name scope, schema main of the table's catalog
// (name_scope.hpp): refuse one whose functions and types are, in this session, something that
// scope will not find, saying what to write.
arrow::Status PolicyNames(dd::Connection& connection, const ObjectPath& table, const std::string& what,
                          const dd::ParsedExpression& expression) {
  std::string problem;
  try {
    connection.context->RunFunctionInTransaction([&] {
      problem = StoredNamesProblem(*connection.context, table.catalog, {DEFAULT_SCHEMA}, what, nullptr, {&expression});
    });
  } catch (const std::exception&) {
    return arrow::Status::OK();  // not checked here: the binder holds it where the policy is applied
  }
  if (problem.empty()) return arrow::Status::OK();
  return arrow::Status::Invalid("Hardcharger access control: " + problem);
}

arrow::Result<dd::unique_ptr<dd::ParsedExpression>> ParseSql(const std::string& sql) {
  try {
    auto parser = compat::StandaloneParser();
    auto list = parser.ParseExpressionList(sql);
    if (list.size() == 1) return std::move(list[0]);
  } catch (const std::exception& e) {
    return arrow::Status::Invalid("Hardcharger access control: " + std::string(e.what()));
  }
  return arrow::Status::Invalid("Hardcharger access control: not one expression: " + sql);
}

}  // namespace

arrow::Status SessionObjectResolver::CheckRowPredicate(const ResolvedObject& table,
                                                       const std::string& predicate) {
  ARROW_ASSIGN_OR_RAISE(auto parsed, PreparePolicyExpression(predicate, TrialContext()));
  ARROW_RETURN_NOT_OK(PolicyNames(connection_, table.path, "the row policy on table " + table.path.ToString(), *parsed));
  return TryPrepare(connection_,
                    "SELECT count(*) FROM " + table.path.ToString() + " WHERE (" +
                        compat::Str(parsed->ToString()) + ")",
                    "the policy does not fit " + table.path.ToString());
}

arrow::Status SessionObjectResolver::CheckMaskingPolicy(const MaskingPolicyRecord& policy) {
  ARROW_ASSIGN_OR_RAISE(auto value, ParseSql("CAST(NULL AS " + policy.parameter_type + ")"));
  ARROW_ASSIGN_OR_RAISE(auto parsed, PreparePolicyExpression(policy.body, TrialContext(),
                                                             policy.parameter, value.get()));
  return TryPrepare(
      connection_,
      "SELECT CAST((" + compat::Str(parsed->ToString()) + ") AS " + policy.return_type + ")",
      "the masking policy " + policy.name + " is not valid");
}

arrow::Status SessionObjectResolver::CheckMaskBinding(const ResolvedObject& table,
                                                      const std::string& column,
                                                      const MaskingPolicyRecord& policy) {
  const std::string quoted = "\"" + column + "\"";
  auto probe =
      connection_.Prepare("SELECT " + quoted + " FROM " + table.path.ToString() + " LIMIT 0");
  if (probe->HasError()) {
    return arrow::Status::Invalid("Hardcharger access control: " + probe->GetError());
  }
  const std::string column_type = probe->GetTypes()[0].ToString();
  ARROW_ASSIGN_OR_RAISE(auto value,
                        ParseSql("CAST(" + quoted + " AS " + policy.parameter_type + ")"));
  ARROW_ASSIGN_OR_RAISE(auto parsed, PreparePolicyExpression(policy.body, TrialContext(),
                                                             policy.parameter, value.get()));
  ARROW_RETURN_NOT_OK(PolicyNames(connection_, table.path,
                                  "masking policy " + policy.name + " on table " + table.path.ToString(), *parsed));
  return TryPrepare(
      connection_,
      "SELECT CAST(CAST((" + compat::Str(parsed->ToString()) + ") AS " + policy.return_type +
          ") AS " + column_type + ") FROM " + table.path.ToString() + " LIMIT 0",
      "masking policy " + policy.name + " does not fit " + table.path.ToString() + "." + column);
}

std::string ViewDefinitionHash(const dd::SelectStatement& query) {
  return DefinitionTextHash(compat::Str(query.ToString()));
}

std::string DefinitionTextHash(const std::string& text) {
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int length = 0;
  if (EVP_Digest(text.data(), text.size(), digest, &length, EVP_sha256(), nullptr) != 1) {
    return "";  // no hash: the view reads with the caller's rights
  }
  static const char* kHex = "0123456789abcdef";
  std::string hex;
  for (unsigned int i = 0; i < length; ++i) {
    hex.push_back(kHex[digest[i] >> 4]);
    hex.push_back(kHex[digest[i] & 0xf]);
  }
  return hex;
}

std::vector<std::string> ViewColumnNames(const dd::ViewCatalogEntry& view) {
  std::vector<std::string> names;
  auto info = view.GetColumnInfo();
  if (!info) return names;
  const auto& bound = info->names;
  for (size_t i = 0; i < bound.size(); ++i) {
    names.push_back(i < view.aliases.size() ? compat::Str(view.aliases[i]) : compat::Str(bound[i]));
  }
  return names;
}

}  // namespace hardcharger::authz
