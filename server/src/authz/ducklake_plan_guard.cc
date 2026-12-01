// Keeps a prepared statement from running a plan that points into freed DuckLake catalog
// entries (issue #93; upstream duckdb/duckdb#28326, duckdb/ducklake#1911).
//
// A client's prepared statement is planned in one transaction (DuckDBSession::Prepare) and
// run in a later one (ExecutePrepared). DuckDB reuses the plan as long as every catalog it
// touches reports the catalog version it had when the plan was bound. DuckLake reports the
// schema version of the transaction's snapshot, but the catalog entries a plan points to
// belong to one *load* of that schema version: DuckLake keeps them in DuckDB's object cache,
// pinned only while the transaction that looked them up is open. The cached load is dropped
// by any session's schema-changing commit (CREATE/DROP TABLE, ALTER TABLE ...), and also
// with no schema change at all: by ducklake_expire_snapshots(), by the cleanup after
// flushing inlined data, and by the buffer pool under memory pressure. The version DuckDB
// compares does not change with any of those (a transaction that took its snapshot just
// before a schema change still sees the old number, and a commit can land while the plan
// runs), so DuckDB hands the statement its old plan, whose table entries are freed: the
// server dies with SIGSEGV or SIGBUS, or the statement fails in odd ways.
//
// Whether the load a plan was bound to is still alive cannot be told from outside the
// extension, so the rule here does not depend on it. DuckDB asks every registered
// ClientContextState whether a prepared statement must be bound again before it runs; this
// one answers yes for a statement that touches a DuckLake catalog, unless it was bound in
// the transaction that is still open (DuckLake's own pin covers that one). DuckDB then
// binds and plans the statement again from its parse tree (no parsing) inside the
// transaction that runs it, which pins the schema it resolves until that transaction ends.
// The re-bind looks the tables up in DuckLake's cached schema: no extra metadata query.
// Statements on other catalogs keep their plan.
//
// A re-bind resolves unqualified names against the session's catalog and search path as
// they are now. A DuckLake statement whose plan DuckDB would otherwise reuse may, when it is
// bound again (by this guard, or by DuckDB itself after a catalog or parameter-type change,
// EXPLAIN ANALYZE included), only touch the catalogs it touched when it was prepared;
// otherwise it is refused and has to be prepared again, so a USE of another catalog between
// prepare and run never sends it there. Within the same catalog an unqualified name follows
// the session's schema (USE <catalog>.<schema>) at each run. Statements DuckDB re-binds on
// every run anyway (any that reads data) resolve their names at each run, as before.
//
// Sessions whose every prepared run is re-planned anyway (access-control store users, the
// RbacSessionState) are left to that path, which checks each re-planned statement against
// the session's grants; they are not refused here.
#include <duckdb.hpp>
#include <duckdb/catalog/catalog.hpp>
#include <duckdb/common/exception/binder_exception.hpp>
#include <duckdb/execution/operator/helper/physical_prepare.hpp>
#include <duckdb/execution/physical_plan_generator.hpp>
#include <duckdb/main/attached_database.hpp>
#include <duckdb/main/capi_v2/capi_v2_internal.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/main/client_context_state.hpp>
#include <duckdb/main/database_manager.hpp>
#include <duckdb/main/prepared_statement_data.hpp>

#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>

#include "authz/authz.hpp"
#include "authz/duckdb_internal.hpp"
#include "authz/enforcement.hpp"

namespace hardcharger::authz {

namespace {

namespace dd = duckdb;
using ddb::Str;

constexpr const char* kDuckLakePlanGuardName = "hardcharger_ducklake_plan_guard";

class DuckLakePlanGuard : public dd::ClientContextState {
 public:
  // DuckDB calls OnFinalizePrepare only when a registered state may ask for a rebind.
  bool CanRequestRebind() override { return true; }

  // Called as DuckDB finishes planning a statement on the connection: a PREPARE (a client
  // statement being prepared), or the EXECUTE that runs one (also under EXPLAIN [ANALYZE]),
  // which carries the properties of the statement as it was bound again.
  dd::RebindQueryInfo OnFinalizePrepare(dd::ClientContext&, dd::PreparedStatementData& planned,
                                        dd::PreparedStatementMode) override {
    std::lock_guard<std::mutex> guard(mutex_);
    if (planned.statement_type == dd::StatementType::EXECUTE_STATEMENT ||
        planned.statement_type == dd::StatementType::EXPLAIN_STATEMENT) {
      if (!rebind_to_check_) return dd::RebindQueryInfo::DO_NOT_REBIND;
      const auto checked = std::move(*rebind_to_check_);
      rebind_to_check_.reset();
      for (const auto& entry : planned.properties.read_databases) {
        RequirePreparedCatalog(checked.read, Str(entry.first));
      }
      for (const auto& entry : planned.properties.modified_databases) {
        RequirePreparedCatalog(checked.modified, Str(entry.first));
      }
    } else if (planned.statement_type == dd::StatementType::PREPARE_STATEMENT && planned.physical_plan) {
      auto& root = planned.physical_plan->Root();
      if (root.type == dd::PhysicalOperatorType::PREPARE) {
        // Bound in the transaction that is open now.
        bound_in_transaction_.insert(root.Cast<dd::PhysicalPrepare>().prepared.get());
      }
    }
    return dd::RebindQueryInfo::DO_NOT_REBIND;
  }

  // Called each time a prepared statement is about to run, before its plan is used, inside
  // the transaction that will run it.
  dd::RebindQueryInfo OnRebindPreparedStatement(dd::ClientContext& context, dd::BindPreparedStatementCallbackInfo& info,
                                                dd::RebindQueryInfo current_rebind) override {
    std::lock_guard<std::mutex> guard(mutex_);
    rebind_to_check_.reset();
    auto& prepared = info.prepared_statement;
    const bool duckdb_rebinds = current_rebind == dd::RebindQueryInfo::ATTEMPT_TO_REBIND;
    // A plan DuckDB never reuses (one that reads data, or whose parameter types stay open) is
    // bound again on every run, as before: its names follow the session's catalog, as they
    // always have. A reusable plan DuckDB re-binds by itself (a catalog version or a
    // parameter's type changed) is checked below like one this guard re-binds.
    const bool reusable = prepared.properties.bound_all_parameters && !prepared.properties.always_require_rebind;
    if (duckdb_rebinds && !reusable) return current_rebind;
    if (!duckdb_rebinds && bound_in_transaction_.contains(&prepared)) return dd::RebindQueryInfo::DO_NOT_REBIND;
    // Access control re-plans (and checks against the session's grants) every run of this
    // session's statements: left to it, unchanged.
    auto rbac = context.registered_state->Get<RbacSessionState>(kRbacSessionStateName);
    if (rbac && rbac->RebindsEveryRun()) return current_rebind;
    bool touches_ducklake = false;
    PreparedCatalogs prepared_catalogs;
    for (const auto& entry : prepared.properties.read_databases) {
      touches_ducklake = touches_ducklake || IsDuckLake(context, entry.first);
      prepared_catalogs.read.insert(Str(entry.first));
    }
    for (const auto& entry : prepared.properties.modified_databases) {
      touches_ducklake = touches_ducklake || IsDuckLake(context, entry.first);
      prepared_catalogs.modified.insert(Str(entry.first));
    }
    if (!touches_ducklake) return current_rebind;
    rebind_to_check_ = std::move(prepared_catalogs);
    return dd::RebindQueryInfo::ATTEMPT_TO_REBIND;
  }

  // A requested re-bind belongs to the query that asked for it, also when that query failed
  // before the re-bind was checked.
  void QueryEnd(dd::ClientContext&) override {
    std::lock_guard<std::mutex> guard(mutex_);
    rebind_to_check_.reset();
  }

  void TransactionBegin(dd::MetaTransaction&, dd::ClientContext&) override { ForgetTransaction(); }
  void TransactionCommit(dd::MetaTransaction&, dd::ClientContext&) override { ForgetTransaction(); }
  void TransactionRollback(dd::MetaTransaction&, dd::ClientContext&) override { ForgetTransaction(); }

 private:
  // The catalogs a prepared statement read and modified when it was prepared.
  struct PreparedCatalogs {
    std::unordered_set<std::string> read;
    std::unordered_set<std::string> modified;
  };

  static bool IsDuckLake(dd::ClientContext& context, const dd::Identifier& name) {
    auto database = dd::DatabaseManager::Get(context).GetDatabase(context, name);
    // A detached database is DuckDB's error to report.
    return database && Str(database->GetCatalog().GetCatalogType()) == "ducklake";
  }

  static void RequirePreparedCatalog(const std::unordered_set<std::string>& prepared, const std::string& name) {
    if (!prepared.contains(name)) {
      throw dd::BinderException(
          "This prepared statement now resolves to catalog \"%s\", which it did not use when it was "
          "prepared (the session's catalog or search path changed, or an object it names was "
          "replaced). Prepare the statement again.",
          name);
    }
  }

  void ForgetTransaction() {
    std::lock_guard<std::mutex> guard(mutex_);
    bound_in_transaction_.clear();
  }

  // DuckDB calls these hooks under the connection's context lock; the mutex only makes that
  // assumption harmless.
  std::mutex mutex_;
  // Prepared statements bound since the open transaction began. Only compared by address,
  // never dereferenced; cleared at every transaction boundary, so an address can only match
  // a statement prepared in the open transaction.
  std::unordered_set<const dd::PreparedStatementData*> bound_in_transaction_;
  // Set while DuckDB re-binds a reusable DuckLake statement (because this guard asked, or by
  // itself): the catalogs the re-bound statement may touch.
  std::optional<PreparedCatalogs> rebind_to_check_;
};

}  // namespace

void BindDuckLakePlanGuard(duckdb_v2_connection_handle connection) {
  auto& context = *dd::capiv2::Convert(connection)->context;
  context.registered_state->Insert(kDuckLakePlanGuardName, dd::make_shared_ptr<DuckLakePlanGuard>());
}

}  // namespace hardcharger::authz
