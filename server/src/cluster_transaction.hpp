// A session's cluster-object records (Session::RecordClusterObject) follow its transaction:
// a CREATE or DROP of a view, macro or type that runs inside an open transaction (BEGIN, or
// autocommit off) is held here and recorded for the other nodes only once that transaction
// commits; a rollback drops it, as it drops the object on this node.
#pragma once

#include <duckdb_v2.h>

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace duckdb {
class ClientContext;
struct AttachInfo;
}

namespace hardcharger {

namespace authz { class CatalogAdoption; }

struct ExecutedCatalogChange {
  DUCKDB_V2_STATEMENT_TYPE type;
  std::string sql;  // DuckDB's fully bound catalog DDL, held only until this execution is recorded
  std::shared_ptr<authz::CatalogAdoption> adoption;
};
using BeginCatalogChange = std::function<ExecutedCatalogChange(DUCKDB_V2_STATEMENT_TYPE, std::string, const std::string&,
                                                            duckdb::ClientContext&, const duckdb::AttachInfo*)>;

struct HeldClusterObject {
  std::string kind;
  std::string name;
  std::string record;
  std::string created_by;
};

class ClusterObjectTransaction {
 public:
  // Follows the transactions of `connection` from now on (one per session).
  static std::shared_ptr<ClusterObjectTransaction> Attach(duckdb_v2_connection_handle connection, BeginCatalogChange begin);

  // Whether `connection` is inside a transaction now (after its statement ran): an object it
  // made is not committed yet.
  static bool InTransaction(duckdb_v2_connection_handle connection);

  // Held until the open transaction ends.
  void Hold(HeldClusterObject object);
  // Catalog visibility follows the same connection transaction, including rollback on close.
  void ArmCatalogChange(std::shared_ptr<void> change, bool in_transaction);
  void TransactionBegan();
  void Completed(ExecutedCatalogChange change);
  std::vector<ExecutedCatalogChange> TakeCompleted();
  void HoldDetachedCatalog(std::shared_ptr<authz::CatalogAdoption> guard);
  void AdoptOnCommit(std::shared_ptr<authz::CatalogAdoption> adoption);
  std::vector<std::shared_ptr<authz::CatalogAdoption>> TakeCommittedAttaches();
  // What committed transactions made since the last call, in order.
  std::vector<HeldClusterObject> TakeCommitted();

  // The transaction hooks (called by DuckDB on the session's thread).
  void Committed();
  void RolledBack();

 private:
  std::mutex mutex_;
  std::weak_ptr<void> executing_change_;
  std::shared_ptr<void> catalog_change_;
  std::vector<ExecutedCatalogChange> completed_;
  std::vector<std::shared_ptr<authz::CatalogAdoption>> adoptions_, committed_adoptions_, detached_catalogs_;
  std::vector<HeldClusterObject> held_;
  std::vector<HeldClusterObject> committed_;
};

}  // namespace hardcharger
