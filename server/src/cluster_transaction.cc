#include "cluster_transaction.hpp"

#include <duckdb.hpp>
#include <duckdb/main/attached_database.hpp>
#include <duckdb/main/capi_v2/capi_v2_internal.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/main/client_context_state.hpp>

#include <duckdb/execution/operator/helper/physical_execute.hpp>
#include <duckdb/execution/operator/schema/physical_attach.hpp>
#include <duckdb/execution/operator/schema/physical_detach.hpp>
#include <duckdb/execution/physical_plan_generator.hpp>
#include <duckdb/main/database_path_and_type.hpp>
#include <duckdb/main/database_manager.hpp>
#include <duckdb/main/config.hpp>
#include <duckdb/main/prepared_statement_data.hpp>

#include <optional>
#include <utility>

namespace hardcharger {

namespace dd = duckdb;

namespace {

constexpr const char* kStateName = "hardcharger_cluster_objects";

dd::ClientContext& ContextOf(duckdb_v2_connection_handle connection) {
  return *dd::capiv2::Convert(connection)->context;
}

class TransactionHooks : public dd::ClientContextState {
 public:
  TransactionHooks(std::shared_ptr<ClusterObjectTransaction> owner, BeginCatalogChange begin)
      : owner_(std::move(owner)), begin_(std::move(begin)) {}
  bool CanRequestRebind() override { return true; }
  dd::RebindQueryInfo OnRebindPreparedStatement(dd::ClientContext&, dd::BindPreparedStatementCallbackInfo& info,
                                                dd::RebindQueryInfo current) override {
    const auto type = info.prepared_statement.statement_type;
    if (type == dd::StatementType::ATTACH_STATEMENT || type == dd::StatementType::DETACH_STATEMENT) {
      return dd::RebindQueryInfo::ATTEMPT_TO_REBIND;
    }
    return current;
  }
  dd::RebindQueryInfo OnFinalizePrepare(dd::ClientContext& context, dd::PreparedStatementData& prepared,
                                        dd::PreparedStatementMode mode) override {
    if (mode == dd::PreparedStatementMode::PREPARE_ONLY || !prepared.physical_plan) return dd::RebindQueryInfo::DO_NOT_REBIND;
    // Native prepared execution wraps the bound operator (and its evaluated arguments) in EXECUTE.
    const auto* root = &prepared.physical_plan->Root();
    while (root->type == dd::PhysicalOperatorType::EXECUTE) root = &root->Cast<dd::PhysicalExecute>().plan;
    if (root->type == dd::PhysicalOperatorType::ATTACH) {
      const auto& bound = *root->Cast<dd::PhysicalAttach>().info;
      auto info = bound.Copy();
      if (info->name.empty()) {
        // Use the same default alias as PhysicalAttach, also in the durable replay record.
        auto path = info->path;
        dd::AttachOptions options(info->options, dd::DBConfig::GetConfig(context).options.access_mode);
        if (options.db_type.empty()) dd::DBPathAndType::ExtractExtensionPrefix(path, options.db_type);
        info->name = dd::AttachedDatabase::ExtractDatabaseName(path, dd::FileSystem::GetFileSystem(context));
      }
      if (info->on_conflict == dd::OnCreateConflict::IGNORE_ON_CONFLICT && dd::DatabaseManager::Get(context).GetDatabase(context, info->name)) {
        return dd::RebindQueryInfo::DO_NOT_REBIND;
      }
      current_ = begin_(DUCKDB_V2_STATEMENT_TYPE_ATTACH, info->ToString(), info->name.GetIdentifierName(), context, &bound);
    } else if (root->type == dd::PhysicalOperatorType::DETACH) {
      const auto& info = *root->Cast<dd::PhysicalDetach>().info;
      current_ = begin_(DUCKDB_V2_STATEMENT_TYPE_DETACH, info.ToString(), info.name.GetIdentifierName(), context, nullptr);
    }
    return dd::RebindQueryInfo::DO_NOT_REBIND;
  }
  void QueryEnd(dd::ClientContext&, dd::optional_ptr<dd::ErrorData> error) override {
    auto action = std::exchange(current_, std::nullopt);
    if (action && (!error || !error->HasError())) owner_->Completed(std::move(*action));
  }
  void TransactionBegin(dd::MetaTransaction&, dd::ClientContext&) override { owner_->TransactionBegan(); }
  void TransactionCommit(dd::MetaTransaction&, dd::ClientContext&) override { owner_->Committed(); }
  void TransactionRollback(dd::MetaTransaction&, dd::ClientContext&) override { owner_->RolledBack(); }

 private:
  std::shared_ptr<ClusterObjectTransaction> owner_;
  BeginCatalogChange begin_;
  std::optional<ExecutedCatalogChange> current_;
};

}  // namespace

std::shared_ptr<ClusterObjectTransaction> ClusterObjectTransaction::Attach(duckdb_v2_connection_handle connection, BeginCatalogChange begin) {
  auto owner = std::make_shared<ClusterObjectTransaction>();
  ContextOf(connection).registered_state->Insert(kStateName, dd::make_shared_ptr<TransactionHooks>(owner, std::move(begin)));
  return owner;
}

bool ClusterObjectTransaction::InTransaction(duckdb_v2_connection_handle connection) {
  return ContextOf(connection).transaction.HasActiveTransaction();
}

void ClusterObjectTransaction::ArmCatalogChange(std::shared_ptr<void> change, bool in_transaction) {
  std::lock_guard lock(mutex_);
  executing_change_ = change;
  if (in_transaction) catalog_change_ = std::move(change);
}

void ClusterObjectTransaction::TransactionBegan() {
  std::lock_guard lock(mutex_);
  if (auto change = executing_change_.lock()) catalog_change_ = std::move(change);
}

void ClusterObjectTransaction::Completed(ExecutedCatalogChange change) {
  std::lock_guard lock(mutex_);
  completed_.push_back(std::move(change));
}

std::vector<ExecutedCatalogChange> ClusterObjectTransaction::TakeCompleted() {
  std::lock_guard lock(mutex_);
  return std::exchange(completed_, {});
}

void ClusterObjectTransaction::HoldDetachedCatalog(std::shared_ptr<authz::CatalogAdoption> guard) {
  std::lock_guard lock(mutex_);
  detached_catalogs_.push_back(std::move(guard));
}

void ClusterObjectTransaction::AdoptOnCommit(std::shared_ptr<authz::CatalogAdoption> adoption) {
  std::lock_guard lock(mutex_);
  adoptions_.push_back(std::move(adoption));
}

std::vector<std::shared_ptr<authz::CatalogAdoption>> ClusterObjectTransaction::TakeCommittedAttaches() {
  std::lock_guard lock(mutex_);
  return std::exchange(committed_adoptions_, {});
}

void ClusterObjectTransaction::Hold(HeldClusterObject object) {
  std::lock_guard lock(mutex_);
  held_.push_back(std::move(object));
}

std::vector<HeldClusterObject> ClusterObjectTransaction::TakeCommitted() {
  std::lock_guard lock(mutex_);
  std::vector<HeldClusterObject> taken;
  taken.swap(committed_);
  return taken;
}

void ClusterObjectTransaction::Committed() {
  std::lock_guard lock(mutex_);
  catalog_change_.reset();
  detached_catalogs_.clear();
  for (auto& adoption : adoptions_) committed_adoptions_.push_back(std::move(adoption));
  adoptions_.clear();
  for (auto& object : held_) committed_.push_back(std::move(object));
  held_.clear();
}

void ClusterObjectTransaction::RolledBack() {
  std::lock_guard lock(mutex_);
  catalog_change_.reset();
  detached_catalogs_.clear();
  adoptions_.clear();
  held_.clear();
}

}  // namespace hardcharger
