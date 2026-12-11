// DuckDB side of access control: resolving the names in GRANT / REVOKE the way
// the caller's session resolves them in a query.

#pragma once

#include <memory>
#include <vector>

#include "authz/engine.hpp"

namespace duckdb {
class Connection;
class CatalogEntry;
class MacroFunction;
class SelectStatement;
class ViewCatalogEntry;
}  // namespace duckdb

namespace hardcharger::authz {

// Resolves names through DuckDB's own catalog lookup on one session's
// connection: its search path, its default catalog, and DuckDB's rule for
// whether the first part of a dotted name is a catalog.
class SessionObjectResolver : public ObjectResolver {
 public:
  explicit SessionObjectResolver(duckdb::Connection& connection) : connection_(connection) {}
  std::optional<bool> ObjectExists(const ObjectPath& object, ObjectType type) override;
  arrow::Result<ResolvedObject> ResolveObject(const QualifiedName& name) override;
  arrow::Result<ObjectPath> ResolveSequence(const QualifiedName& name) override;
  arrow::Result<ObjectPath> ResolveSchema(const QualifiedName& name) override;
  arrow::Result<ObjectPath> ResolveTableFunction(const QualifiedName& name, bool granting) override;
  arrow::Result<std::string> ResolveCatalog(const std::string& name) override;
  arrow::Status CheckRowPredicate(const ResolvedObject& table,
                                  const std::string& predicate) override;
  arrow::Status CheckMaskingPolicy(const MaskingPolicyRecord& policy) override;
  arrow::Status CheckMaskBinding(const ResolvedObject& table, const std::string& column,
                                 const MaskingPolicyRecord& policy) override;

  // A regular view over one source, with row-preserving projections and the
  // same catalog bindings it has under DuckDB's view binder.
  struct ScanView {
    std::string sql;
    std::vector<std::string> columns;
  };
  std::optional<ScanView> ResolveScanView(const QualifiedName& name);

  // Does `name` (as a FROM clause names it) find a table macro, as DuckDB would?
  bool IsTableMacro(const QualifiedName& name);
  // Copies of the definitions (one per overload) of the user macro `name` finds: a table
  // macro when `table`, else a scalar one. None for anything else, and for DuckDB's own
  // (internal) macros.
  std::vector<std::shared_ptr<duckdb::MacroFunction>> MacroDefinitions(const QualifiedName& name, bool table);
  // The DuckLake catalog whose own macro `name` (as a FROM clause or CALL names a table
  // function) finds, as DuckDB would: lake.snapshots(), or snapshots() in a session whose
  // current catalog is lake. Nullopt when it finds anything else, or nothing.
  std::optional<std::string> DuckLakeMacroCatalog(const QualifiedName& name);

 private:
  duckdb::Connection& connection_;
};

// catalog, schema path and name of a catalog entry (a table, view or schema).
ObjectPath PathOfEntry(duckdb::CatalogEntry& entry);

// SHA-256 (hex) of a view's query as DuckDB prints it back: the same for the
// CREATE VIEW that made it and for the view DuckDB reads from any catalog.
std::string ViewDefinitionHash(const duckdb::SelectStatement& query);
// SHA-256 (hex) of any definition text (a trigger's CREATE statement as DuckDB prints it).
std::string DefinitionTextHash(const std::string& text);

// A bound view's output column names, as grants on the view name them (the
// view's own column aliases, else the names its query gives them). Empty when
// the view has not been bound.
std::vector<std::string> ViewColumnNames(const duckdb::ViewCatalogEntry& view);

}  // namespace hardcharger::authz
