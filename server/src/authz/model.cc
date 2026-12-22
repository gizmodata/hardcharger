#include "authz/model.hpp"

#include "authz/password.hpp"
#include "authz/ranger/evaluator.hpp"

#include <algorithm>
#include <chrono>
#include <deque>
#include <string_view>

namespace hardcharger::authz {

namespace {

bool PathEquals(const std::vector<std::string>& a, const std::vector<std::string>& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (!IdentifiersEqual(a[i], b[i])) return false;
  }
  return true;
}

// A schema grant covers the schema and every schema nested under it (DuckDB
// 2.x), so reorganizing objects into sub-schemas never silently drops access.
bool PathHasPrefix(const std::vector<std::string>& path, const std::vector<std::string>& prefix) {
  if (prefix.size() > path.size()) return false;
  for (size_t i = 0; i < prefix.size(); ++i) {
    if (!IdentifiersEqual(path[i], prefix[i])) return false;
  }
  return true;
}

bool IsTableLevel(Privilege p) {
  return p == Privilege::kSelect || p == Privilege::kInsert || p == Privilege::kUpdate ||
         p == Privilege::kDelete;
}

}  // namespace

std::string ObjectKey(const ObjectPath& path) {
  // \x1f cannot appear in an identifier, so distinct paths never collide.
  std::string key = FoldIdentifier(path.catalog);
  for (const auto& part : path.schema_path) key += "\x1f" + FoldIdentifier(part);
  key += "\x1e" + FoldIdentifier(path.object_name);
  return key;
}

std::string OwnerKey(ObjectType type, const ObjectPath& path) {
  // \x1d never starts an ObjectKey (a catalog name has no control characters).
  if (type == ObjectType::kTrigger) return "\x1dtrigger\x1d" + ObjectKey(path);
  return ObjectKey(path);
}

Snapshot::Snapshot(int64_t version, std::vector<UserRecord> users, std::vector<RoleRecord> roles,
                   std::vector<MembershipRecord> memberships, std::vector<ObjectGrantRecord> grants,
                   std::vector<OwnerRecord> owners, std::vector<SystemPrivilegeRecord> system_privileges,
                   std::vector<RowPolicyRecord> row_policies, std::vector<MaskingPolicyRecord> masking_policies,
                   std::vector<MaskBindingRecord> mask_bindings, std::vector<TenantRecord> tenants,
                   std::vector<PrincipalTenantRecord> principal_tenants,
                   std::vector<CatalogTenantRecord> catalog_tenants, std::vector<GroupMappingRecord> group_mappings,
                   std::vector<ScopedTokenRecord> scoped_tokens, std::vector<SystemAdminRecord> system_admins,
                   std::vector<PasswordResetRecord> password_resets)
    : version_(version) {
  records_->users = std::move(users);
  records_->roles = std::move(roles);
  records_->memberships = std::move(memberships);
  records_->grants = std::move(grants);
  SetOwners(std::move(owners));
  records_->system_privileges = std::move(system_privileges);
  records_->row_policies = std::move(row_policies);
  records_->masking_policies = std::move(masking_policies);
  records_->mask_bindings = std::move(mask_bindings);
  records_->tenants = std::move(tenants);
  records_->principal_tenants = std::move(principal_tenants);
  records_->catalog_tenants = std::move(catalog_tenants);
  records_->group_mappings = std::move(group_mappings);
  records_->scoped_tokens = std::move(scoped_tokens);
  records_->password_resets = std::move(password_resets);
  for (size_t i = 0; i < records_->users.size(); ++i) {
    records_->user_by_key[FoldIdentifier(records_->users[i].name)] = i;
    records_->user_by_id[records_->users[i].id] = i;
    if (records_->users[i].sso_identity) records_->user_by_identity[*records_->users[i].sso_identity] = i;
  }
  for (size_t i = 0; i < records_->roles.size(); ++i) {
    records_->role_by_key[FoldIdentifier(records_->roles[i].name)] = i;
    records_->role_by_id[records_->roles[i].id] = i;
  }
  for (const auto& grant : records_->grants) records_->grants_by_role[grant.role_id].push_back(&grant);
  // SYSTEM ADMIN is held by system-scope users and roles only, never by a built-in role
  // (PUBLIC is everyone): a record that says otherwise (a store edited by hand, a
  // principal an older replica dropped) counts for nothing, here and in every listing.
  std::set<std::pair<PrincipalKind, std::string>> seen;
  for (auto& record : system_admins) {
    if (!TenantOf(record.kind, record.principal_id).empty()) continue;
    if (record.kind == PrincipalKind::kUser) {
      if (!FindUserById(record.principal_id)) continue;
    } else {
      const RoleRecord* role = FindRoleById(record.principal_id);
      if (!role || role->builtin || role->id == kPublicRoleId || role->id == kSystemAdminRoleId) continue;
    }
    if (!seen.insert({record.kind, record.principal_id}).second) continue;
    records_->system_admins.push_back(std::move(record));
  }
  // The account privileges are held everywhere, with no admin option, by system-scope roles
  // that are not built in: a record that says otherwise (a store edited by hand) is read as
  // that or left out.
  records_->system_privileges.erase(
      std::remove_if(records_->system_privileges.begin(), records_->system_privileges.end(),
                     [&](const SystemPrivilegeRecord& r) {
                       if (!IsAccountPrivilege(r.privilege)) return false;
                       const RoleRecord* role = FindRoleById(r.role_id);
                       return !r.location.empty() || !role || role->builtin || role->id == kPublicRoleId ||
                              !TenantOf(PrincipalKind::kRole, r.role_id).empty();
                     }),
      records_->system_privileges.end());
  for (auto& r : records_->system_privileges) {
    if (IsAccountPrivilege(r.privilege)) r.admin_option = false;
  }
  for (const auto& r : records_->system_privileges) {
    const auto storage = StorageOf(r.privilege);
    if (storage && storage->first == StorageKind::kFilesystem) NoteLocalFileGrant();
  }
}

const UserRecord* Snapshot::FindUserByName(const std::string& name) const {
  auto it = records_->user_by_key.find(FoldIdentifier(name));
  return it == records_->user_by_key.end() ? nullptr : &records_->users[it->second];
}
const UserRecord* Snapshot::FindUserByIdentity(const ProviderIdentity& identity) const {
  auto it = records_->user_by_identity.find(identity);
  return it == records_->user_by_identity.end() ? nullptr : &records_->users[it->second];
}

const UserRecord* Snapshot::FindUserById(const std::string& id) const {
  auto it = records_->user_by_id.find(id);
  return it == records_->user_by_id.end() ? nullptr : &records_->users[it->second];
}
const RoleRecord* Snapshot::FindRoleByName(const std::string& name) const {
  auto it = records_->role_by_key.find(FoldIdentifier(name));
  return it == records_->role_by_key.end() ? nullptr : &records_->roles[it->second];
}
const RoleRecord* Snapshot::FindRoleById(const std::string& id) const {
  auto it = records_->role_by_id.find(id);
  return it == records_->role_by_id.end() ? nullptr : &records_->roles[it->second];
}

std::set<std::string> Snapshot::RoleClosure(const std::string& role_id) const {
  std::set<std::string> seen{role_id};
  std::deque<std::string> queue{role_id};
  while (!queue.empty()) {
    const std::string current = queue.front();
    queue.pop_front();
    for (const auto& m : records_->memberships) {
      if (m.member_kind == PrincipalKind::kRole && m.member_id == current &&
          seen.insert(m.role_id).second) {
        queue.push_back(m.role_id);
      }
    }
  }
  return seen;
}

std::set<std::string> Snapshot::EffectiveRoleIds(const std::string& user_id) const {
  // A tenant's users hold that tenant's PUBLIC, not the server-wide one.
  const std::string tenant = TenantOf(PrincipalKind::kUser, user_id);
  const RoleRecord* tenant_public =
      tenant.empty() ? nullptr : TenantRole(tenant, kTenantPublicSuffix);
  std::set<std::string> roles = RoleClosure(tenant_public ? tenant_public->id : kPublicRoleId);
  for (const auto& m : records_->memberships) {
    if (m.member_kind == PrincipalKind::kUser && m.member_id == user_id) {
      for (const auto& r : RoleClosure(m.role_id)) roles.insert(r);
    }
  }
  return roles;
}

bool Snapshot::WouldCreateCycle(const std::string& role_id,
                                const std::string& member_role_id) const {
  // Granting role_id to member_role_id makes member inherit role_id. That is a
  // cycle if role_id already (transitively) holds member_role_id.
  return RoleClosure(role_id).count(member_role_id) > 0;
}

std::shared_ptr<const Snapshot> Snapshot::WithOwner(int64_t version, const ObjectPath& object, ObjectType type,
                                                    const OwnerRecord* owner) const {
  const std::string key = OwnerKey(type, object);
  std::vector<OwnerRecord> owners;
  owners.reserve(names_->owners.size() + 1);
  for (const auto& o : names_->owners) {
    if (OwnerKey(o.type, o.object) != key) owners.push_back(o);
  }
  if (owner) owners.push_back(*owner);
  auto next = WithVersion(version);
  next->SetOwners(std::move(owners));
  return next;
}

std::shared_ptr<Snapshot> Snapshot::WithVersion(int64_t version) const {
  auto next = std::make_shared<Snapshot>(*this);
  next->version_ = version;
  return next;
}

std::shared_ptr<const Snapshot> Snapshot::WithRanger(std::shared_ptr<const RangerMode> mode) const {
  auto next = std::make_shared<Snapshot>(*this);
  next->ranger_ = std::move(mode);
  return next;
}

void Snapshot::SetOwners(std::vector<OwnerRecord> owners) {
  auto names = std::make_shared<Names>();
  names->owners = std::move(owners);
  names->index.reserve(names->owners.size());
  for (size_t i = 0; i < names->owners.size(); ++i) {
    const auto& owner = names->owners[i];
    names->index.emplace(OwnerKey(owner.type, owner.object), i);
  }
  names_ = std::move(names);
}

void Snapshot::ReuseNames(const Snapshot& base) {
  names_ = base.names_;
  holders_ = base.holders_;
}

std::shared_ptr<const Snapshot> Snapshot::WithServerState(std::shared_ptr<const ServerState> state) const {
  auto next = WithVersion(version_);
  next->SetServerState(std::move(state));
  return next;
}

std::shared_ptr<const Snapshot> Snapshot::WithConflicts(std::shared_ptr<const std::set<std::string>> conflicts) const {
  auto next = WithVersion(version_);
  next->SetConflicts(std::move(conflicts));
  return next;
}

std::shared_ptr<const Snapshot> Snapshot::WithNameChanges(std::shared_ptr<const NameChanges> changes) const {
  auto next = WithVersion(version_);
  next->name_changes_ = std::move(changes);
  return next;
}

std::shared_ptr<const Snapshot> Snapshot::ForTransaction(uint64_t session, uint64_t begin) const {
  auto next = WithVersion(version_);
  next->reader_session_ = session;
  next->reader_begin_ = begin;
  return next;
}

std::string NameLine(const ObjectPath& path) {
  // \x1f cannot appear in an identifier (ObjectKey), so a part never runs into the next.
  std::string line = FoldIdentifier(path.catalog) + "\x1f";
  for (const auto& part : path.schema_path) line += FoldIdentifier(part) + "\x1f";
  if (!path.object_name.empty()) line += FoldIdentifier(path.object_name) + "\x1f";
  return line;
}

bool NameRecordsOnlyNarrow(const std::vector<NameRecord>& before, const std::vector<NameRecord>& now) {
  const auto in = [](const std::vector<NameRecord>& records, const NameRecord& record) {
    return std::binary_search(records.begin(), records.end(), record);
  };
  for (const auto& record : now) {
    // A mask more only hides more. A row policy more could let more rows through (a
    // permissive one beside another), so the policies must be the same.
    if (record.kind != NameRecord::Kind::kMask && !in(before, record)) return false;
  }
  for (const auto& record : before) {
    if (record.kind != NameRecord::Kind::kAllows && !in(now, record)) return false;
  }
  return true;
}

namespace {

std::string Joined(std::vector<std::string> parts) {
  std::sort(parts.begin(), parts.end());
  std::string text;
  for (const auto& part : parts) text += part + "\x1f";
  return text;
}

// Whether `line` (a NameLine) starts with the catalog `name`, without folding a copy of it.
bool LineInCatalog(std::string_view line, const std::string& name) {
  if (line.size() <= name.size() || line[name.size()] != '\x1f') return false;
  for (size_t i = 0; i < name.size(); ++i) {
    const char c = name[i] >= 'A' && name[i] <= 'Z' ? static_cast<char>(name[i] - 'A' + 'a') : name[i];
    if (c != line[i]) return false;
  }
  return true;
}

}  // namespace

std::vector<NameRecord> Snapshot::NameRecordsWhere(std::string_view line,
                                                   const std::function<bool(std::string_view)>& keep) const {
  using Kind = NameRecord::Kind;
  std::vector<NameRecord> records;
  const auto add = [&](Kind kind, const ObjectPath& path, const auto& text, std::string who = {}) {
    if (!LineInCatalog(line, path.catalog)) return;
    std::string of = NameLine(path);
    if (keep(of)) records.push_back({kind, std::move(of), text(), std::move(who)});
  };
  for (const auto& owner : names_->owners) {
    // Whose it is; not which kind of object, nor a view's definition (a view reads with its
    // owner's rights only while its definition is the recorded one).
    const bool others_act = owner.type == ObjectType::kTrigger || owner.type == ObjectType::kView;
    add(
        Kind::kAllows, owner.object,
        [&] {
          return std::string(owner.type == ObjectType::kTrigger ? "trigger owner" : "owner") + "\x1e" +
                 std::to_string(static_cast<int>(owner.owner_kind)) + "\x1e" + owner.owner_id;
        },
        others_act                               ? ""
        : owner.owner_kind == OwnerKind::kSystem ? "s"
                                                 : (owner.owner_kind == OwnerKind::kRole ? "r" : "u") + owner.owner_id);
  }
  for (const auto& grant : records_->grants) {
    add(
        Kind::kAllows, grant.target,
        [&] {
          std::vector<std::string> columns;
          for (const auto& column : grant.columns) columns.push_back(FoldIdentifier(column));
          return "grant\x1e" + std::to_string(static_cast<int>(grant.scope)) + "\x1e" + grant.role_id + "\x1e" +
                 std::to_string(static_cast<int>(grant.privilege)) + "\x1e" + (grant.grant_option ? "1" : "0") +
                 "\x1e" + Joined(std::move(columns));
        },
        "r" + grant.role_id);
  }
  for (const auto& policy : records_->row_policies) {
    add(Kind::kRowPolicy, policy.table, [&] {
      return policy.name + "\x1e" + (policy.permissive ? "1" : "0") + "\x1e" + Joined(policy.role_ids) + "\x1e" +
             policy.predicate;
    });
  }
  for (const auto& mask : records_->mask_bindings) {
    add(Kind::kMask, mask.table,
        [&] { return FoldIdentifier(mask.column) + "\x1e" + mask.policy_id + "\x1e" + Joined(mask.exempt_role_ids); });
  }
  std::sort(records.begin(), records.end());
  return records;
}

std::vector<NameRecord> Snapshot::NameRecordsUnder(std::string_view line) const {
  return NameRecordsWhere(line, [&](std::string_view of) { return of.starts_with(line); });
}

std::vector<NameRecord> Snapshot::NameRecordsAlong(std::string_view line) const {
  return NameRecordsWhere(line, [&](std::string_view of) { return of.starts_with(line) || line.starts_with(of); });
}

bool Snapshot::Superseded(const ObjectPath& object, const Principal* principal) const {
  if (!name_changes_ || object.catalog.empty()) return false;
  const std::string line = NameLine(object);
  std::optional<std::vector<NameRecord>> now;
  std::set<std::string> roles;
  // Ranger's policies may ask who owns the object: every record counts.
  if (ranger_) principal = nullptr;
  if (principal != nullptr) {
    for (const auto& role : RolesOf(*principal)) roles.insert("r" + role);
  }
  const auto counts = [&](const NameRecord& record) {
    if (principal == nullptr || record.kind != NameRecord::Kind::kAllows || record.who.empty()) return true;
    return roles.count(record.who) > 0 || (!principal->is_role() && record.who == "u" + principal->user_id);
  };
  // The object's own name and each one it is in, from its schema down (a catalog has none).
  for (size_t end = line.find('\x1f', line.find('\x1f') + 1); end != std::string::npos;
       end = line.find('\x1f', end + 1)) {
    const std::string_view name(line.data(), end + 1);
    const auto changes = name_changes_->names.find(name);
    if (changes == name_changes_->names.end()) continue;
    // The first change this transaction does not see: the object it sees had the records of
    // before it.
    const auto unseen = std::find_if(changes->second.begin(), changes->second.end(), [&](const NameChange& change) {
      return change.committed == 0 ? change.session != reader_session_ : change.committed > reader_begin_;
    });
    if (unseen == changes->second.end()) continue;
    if (!now) now = NameRecordsAlong(line);
    std::vector<NameRecord> before, after;
    for (const auto& record : *unseen->before) {
      if (record.line.starts_with(line) || line.starts_with(record.line)) before.push_back(record);
    }
    for (const auto& record : *now) {
      if (record.line.starts_with(name) && counts(record)) after.push_back(record);
    }
    if (!NameRecordsOnlyNarrow(before, after)) return true;
  }
  return false;
}

bool Snapshot::ChangedInTransaction(const ObjectPath& object) const {
  if (!name_changes_ || object.catalog.empty()) return false;
  const std::string line = NameLine(object);
  for (size_t end = line.find('\x1f', line.find('\x1f') + 1); end != std::string::npos;
       end = line.find('\x1f', end + 1)) {
    const auto changes = name_changes_->names.find(std::string_view(line.data(), end + 1));
    if (changes == name_changes_->names.end()) continue;
    if (std::any_of(changes->second.begin(), changes->second.end(), [&](const NameChange& change) {
          return change.committed == 0 && change.session == reader_session_;
        })) {
      return true;
    }
  }
  return false;
}

std::string CatalogConflictKey(const std::string& catalog) { return "\x1d" "catalog\x1d" + FoldIdentifier(catalog); }

bool HolderPersists(const std::string& holder) {
  return holder.rfind("db:", 0) == 0 || holder.rfind("dbx:", 0) == 0;
}

bool Snapshot::SharedMode() const {
  const ServerState* state = server_state_.get();
  if (state == nullptr || !state->shared_store) return false;
  if (state->cluster_mode || state->identity_lost) return true;
  for (const auto& [server, beat] : state->servers) {
    if (server == local_holder_ && beat.instance == state->local_instance) continue;
    if (beat.seen_ms > 0 && beat.seen_ms > state->loaded_at_ms - kHolderLeaseMs) return true;
  }
  return false;
}

const std::set<std::string>* Snapshot::HoldersOf(ObjectType type, const ObjectPath& object) const {
  const auto it = holders_->find(OwnerKey(type, object));
  return it == holders_->end() ? nullptr : &it->second.servers;
}

bool Snapshot::HolderLive(const std::string& server) const {
  if (server == local_holder_ || server == kHoldersUnknown || HolderPersists(server)) return true;
  if (server_state_ == nullptr) return true;
  const auto it = server_state_->servers.find(server);
  return it == server_state_->servers.end() || it->second.seen_ms > 0;
}

bool Snapshot::HolderRunning(const std::string& server) const {
  if (server == local_holder_) return true;
  if (server_state_ == nullptr) return false;
  const auto it = server_state_->servers.find(server);
  return it != server_state_->servers.end() && it->second.seen_ms > server_state_->loaded_at_ms - kHolderLeaseMs;
}

namespace {
std::string AttachmentScope(const std::string& catalog) {
  auto name = FoldIdentifier(catalog);
  constexpr std::string_view prefix = "__ducklake_metadata_";
  return name.starts_with(prefix) ? name.substr(prefix.size()) : name;
}
}

// Enter before taking the DuckDB client-context lock. Once the bound alias has
// been registered, inspections of other catalogs can proceed while the change runs.
void PendingAttachments::BeginPlanning() {
  std::unique_lock lock(mutex_);
  ++planning_;
  changed_.wait(lock, [&] { return inspecting_ == 0; });
}

void PendingAttachments::EndPlanning() {
  std::lock_guard lock(mutex_);
  --planning_;
  changed_.notify_all();
}

PendingAttachments::Inspection PendingAttachments::Inspect(const std::string& catalog, uint64_t token, InspectionKind kind) {
  std::unique_lock lock(mutex_);
  changed_.wait(lock, [&] { return planning_ == 0; });
  if (!EligibleLocked(AttachmentScope(catalog), token)) return Inspection(nullptr);
  if (kind == InspectionKind::kContents && !MayListLocked(catalog, token)) return Inspection(nullptr);
  ++inspecting_;
  return Inspection(this);
}

PendingAttachments::Inspection::~Inspection() {
  if (!owner_) return;
  std::lock_guard lock(owner_->mutex_);
  --owner_->inspecting_;
  owner_->changed_.notify_all();
}

void PendingAttachments::NoteMetadata(const std::string& catalog, const std::string& metadata) {
  std::lock_guard lock(mutex_);
  const auto name = AttachmentScope(catalog);
  if (metadata.empty()) metadata_.erase(name);
  else metadata_[name] = AttachmentScope(metadata);
}

uint64_t PendingAttachments::Begin(const std::string& catalog, const std::string& metadata) {
  std::lock_guard lock(mutex_);
  const auto token = ++next_token_;
  const auto name = AttachmentScope(catalog);
  auto& scopes = scopes_[token];
  scopes.insert(name);
  if (!metadata.empty()) scopes.insert(AttachmentScope(metadata));
  if (const auto old = metadata_.find(name); old != metadata_.end()) scopes.insert(old->second);
  // Also protect a dependency installed earlier in this or another open transaction.
  if (const auto earlier = aliases_.find(name); earlier != aliases_.end()) {
    for (const auto& [id, source] : earlier->second) {
      if (!source.primary) continue;  // a direct metadata change does not detach the lake
      const auto& other = scopes_.at(id);
      scopes.insert(other.begin(), other.end());
    }
  }
  for (const auto& scope : scopes) aliases_[scope][token].primary = scope == name;
  active_.store(true);
  return token;
}

void PendingAttachments::Classified(uint64_t token, const std::string& catalog, std::optional<std::string> holder) {
  std::lock_guard lock(mutex_);
  if (AttachmentScope(catalog) == FoldIdentifier(catalog)) {
    auto& source = aliases_.at(AttachmentScope(catalog)).at(token);
    source.identified = true;
    source.holder = std::move(holder);
  }
}

void PendingAttachments::End(uint64_t token) {
  std::lock_guard lock(mutex_);
  const auto scopes = scopes_.find(token);
  if (scopes == scopes_.end()) return;
  for (const auto& name : scopes->second) {
    const auto at = aliases_.find(name);
    at->second.erase(token);
    if (at->second.empty()) aliases_.erase(at);
  }
  scopes_.erase(scopes);
  active_.store(!aliases_.empty());
}

bool PendingAttachments::Conflicts(const Snapshot& snapshot, ObjectType type, const ObjectPath& object) const {
  std::lock_guard lock(mutex_);
  const auto name = AttachmentScope(object.catalog);
  const auto at = aliases_.find(name);
  if (const auto meta = metadata_.find(name); meta != metadata_.end()) {
    if (const auto active = aliases_.find(meta->second); active != aliases_.end()) {
      for (const auto& [id, _] : active->second) {
        if (at == aliases_.end() || !at->second.contains(id)) return true;
      }
    }
  }
  if (at == aliases_.end()) return false;
  for (const auto& [token, source] : at->second) {
    if (source.primary) {
      for (const auto& scope : scopes_.at(token)) {
        if (scope != name && !EligibleLocked(scope, token)) return true;
      }
    }
    if (!source.identified) return true;  // the newly visible catalog has yet to be identified
    const auto& holder = source.holder;
    if (!holder) continue;
    const auto* owner = snapshot.FindOwner(object);
    const auto* holders = snapshot.HoldersOf(type, object);
    if (owner && owner->owner_kind != OwnerKind::kSystem && holders && !holders->count(kHoldersUnknown) &&
        !holders->count(holder->empty() ? snapshot.local_holder() : *holder)) return true;
  }
  return false;
}

bool PendingAttachments::MayList(const std::string& catalog, uint64_t committing_token) const {
  std::lock_guard lock(mutex_);
  return MayListLocked(catalog, committing_token);
}

bool PendingAttachments::EligibleLocked(const std::string& scope, uint64_t token) const {
  const auto it = aliases_.find(scope);
  return it == aliases_.end() || (it->second.size() == 1 && it->second.contains(token));
}

bool PendingAttachments::MayListLocked(const std::string& catalog, uint64_t token) const {
  const auto name = AttachmentScope(catalog);
  if (!EligibleLocked(name, token)) return false;
  if (const auto meta = metadata_.find(name); meta != metadata_.end() && !EligibleLocked(meta->second, token)) return false;
  // A pending lake's new dependency has not yet become the committed one.
  if (const auto scopes = scopes_.find(token); scopes != scopes_.end() && scopes->second.contains(name)) {
    for (const auto& scope : scopes->second) if (!EligibleLocked(scope, token)) return false;
  }
  return true;
}

bool Snapshot::ConflictHere(ObjectType type, const ObjectPath& object) const {
  // A server alone on its store applies every record, as before holders existed.
  const bool pending = pending_ && pending_->active();
  if ((!pending && (!conflicts_ || conflicts_->empty())) || !SharedMode()) return false;
  if (pending && pending_->Conflicts(*this, type, object)) return true;
  if (conflicts_ == nullptr || conflicts_->empty()) return false;
  return conflicts_->count(OwnerKey(type, object)) > 0 || conflicts_->count(CatalogConflictKey(object.catalog)) > 0;
}

const OwnerRecord* Snapshot::FindOwner(const ObjectPath& object) const {
  const auto it = names_->index.find(ObjectKey(object));
  return it == names_->index.end() ? nullptr : &names_->owners[it->second];
}

const OwnerRecord* Snapshot::FindTriggerOwner(const ObjectPath& object) const {
  const auto it = names_->index.find(OwnerKey(ObjectType::kTrigger, object));
  return it == names_->index.end() ? nullptr : &names_->owners[it->second];
}

std::set<std::string> Snapshot::RolesOf(const Principal& principal) const {
  if (principal.is_role()) {
    if (!FindRoleById(principal.role_id)) return {};
    std::set<std::string> roles = RoleClosure(kPublicRoleId);
    for (const auto& r : RoleClosure(principal.role_id)) roles.insert(r);
    return roles;
  }
  const UserRecord* user = FindUserById(principal.user_id);
  if (!user || !user->enabled) return {};
  // SET ROLE SYSTEM ADMIN names no role: a principal that still carries it here is one
  // whose session lost SYSTEM ADMIN (one that holds it is the superuser, never looked up),
  // and acts with nothing until it says RESET ROLE.
  if (principal.asks_system_admin()) return {};
  auto roles = HeldRoleIds(principal);
  if (principal.active_role_id.empty()) return roles;
  // SET ROLE: PUBLIC (the tenant's) and the active role with what it inherits.
  if (!roles.count(principal.active_role_id)) return {};
  const std::string tenant = TenantOf(PrincipalKind::kUser, principal.user_id);
  const RoleRecord* tenant_public =
      tenant.empty() ? nullptr : TenantRole(tenant, kTenantPublicSuffix);
  std::set<std::string> active = RoleClosure(tenant_public ? tenant_public->id : kPublicRoleId);
  for (const auto& r : RoleClosure(principal.active_role_id)) active.insert(r);
  return active;
}

PasswordStanding Snapshot::PasswordStandingOf(const std::string& user_id, int64_t max_age_days,
                                               int64_t temporary_max_age_hours, int64_t now_ms) const {
  PasswordStanding standing;
  const UserRecord* user = FindUserById(user_id);
  if (!user || !user->password_hash || user->password_hash->empty()) return standing;
  if (const PasswordResetRecord* reset = PasswordMustChange(user_id)) {
    standing.temporary = true;
    standing.temporary_expired =
        temporary_max_age_hours > 0 && now_ms - reset->set_at_ms > temporary_max_age_hours * int64_t{3600000};
  }
  // A password set before 2.14 (or by an older server) has no date and never expires.
  standing.too_old = max_age_days > 0 && user->password_changed_at_ms &&
                     now_ms - *user->password_changed_at_ms > max_age_days * int64_t{86400000};
  return standing;
}

const PasswordResetRecord* Snapshot::PasswordMustChange(const std::string& user_id) const {
  const UserRecord* user = FindUserById(user_id);
  if (!user || !user->password_hash) return nullptr;
  const std::string fingerprint = PasswordFingerprint(user->password_hash);
  for (const auto& r : records_->password_resets) {
    if (r.user_id == user_id && r.password_fingerprint == fingerprint) return &r;
  }
  return nullptr;
}

const ScopedTokenRecord* Snapshot::FindScopedToken(const std::string& id) const {
  for (const auto& t : records_->scoped_tokens) {
    if (t.id == id) return &t;
  }
  return nullptr;
}

std::optional<std::string> Snapshot::ScopeRefusal(const std::string& token_id, const std::string& user_id,
                                                  int64_t now) const {
  const ScopedTokenRecord* token = FindScopedToken(token_id);
  if (!token || token->user_id != user_id) return "token_revoked";
  bool expired = token->expires_at <= now;
  // Every token it was minted under must still be there (a bounded walk).
  const ScopedTokenRecord* up = token;
  for (int depth = 0; !up->parent_id.empty(); ++depth) {
    up = FindScopedToken(up->parent_id);
    if (!up || depth > 64) return "token_revoked";
    expired = expired || up->expires_at <= now;
  }
  if (expired) return "token_expired";
  return std::nullopt;
}

std::optional<TokenScope> Snapshot::ValidScope(const std::string& token_id,
                                               const std::string& user_id, int64_t now) const {
  if (ScopeRefusal(token_id, user_id, now)) return std::nullopt;
  const ScopedTokenRecord* token = FindScopedToken(token_id);
  TokenScope scope{token->id, token->name, {}, token->catalogs, token->expires_at};
  scope.privileges.insert(token->privileges.begin(), token->privileges.end());
  return scope;
}

bool Snapshot::HoldsActiveRole(const Principal& principal) const {
  if (principal.active_role_id.empty() || principal.superuser || principal.is_role()) return true;
  if (principal.asks_system_admin()) return HoldsSystemAdmin(principal);
  return HeldRoleIds(principal).count(principal.active_role_id) > 0;
}

std::set<std::string> Snapshot::AdministratorGrantedClosure(const std::string& role_id) const {
  std::set<std::string> seen{role_id};
  std::deque<std::string> queue{role_id};
  while (!queue.empty()) {
    const std::string current = queue.front();
    queue.pop_front();
    for (const auto& m : records_->memberships) {
      if (m.member_kind == PrincipalKind::kRole && m.member_id == current && m.granted_by.empty() &&
          seen.insert(m.role_id).second) {
        queue.push_back(m.role_id);
      }
    }
  }
  return seen;
}

std::set<std::string> Snapshot::AdministratorGrantedRolesOf(const Principal& principal) const {
  // The roles the principal holds by the administrator's own hand (memberships it granted, or
  // a System Admin granted, recorded as the administrator's; and identity-provider group
  // mappings, which only it creates), with what those inherit the same way. A role principal
  // (a trigger's owner): the role, and what it inherits so. SYSTEM ADMIN, the account
  // privileges and the policy exemptions are all held only through these.
  if (principal.superuser) return {};
  if (principal.is_role()) {
    if (!FindRoleById(principal.role_id)) return {};
    return AdministratorGrantedClosure(principal.role_id);
  }
  const UserRecord* user = FindUserById(principal.user_id);
  if (!user || !user->enabled) return {};
  // A tenant's user stays inside its tenant, whatever the store says.
  if (!TenantOf(PrincipalKind::kUser, user->id).empty()) return {};
  std::set<std::string> roles = AdministratorGrantedRolesOfStoredUser(user->id);
  for (const auto& m : records_->group_mappings) {
    if (!m.issuer.empty() && m.issuer != principal.idp_issuer) continue;
    if (std::find(principal.idp_groups.begin(), principal.idp_groups.end(), m.group) == principal.idp_groups.end()) {
      continue;
    }
    if (!FindRoleById(m.role_id) || !TenantOf(PrincipalKind::kRole, m.role_id).empty()) continue;
    for (const auto& r : AdministratorGrantedClosure(m.role_id)) roles.insert(r);
  }
  return roles;
}

std::set<std::string> Snapshot::AdministratorGrantedRolesOfStoredUser(const std::string& user_id) const {
  // The store's memberships alone (no sign-in's groups), enabled or not.
  if (!TenantOf(PrincipalKind::kUser, user_id).empty()) return {};
  std::set<std::string> roles;
  for (const auto& m : records_->memberships) {
    if (m.member_kind == PrincipalKind::kUser && m.member_id == user_id && m.granted_by.empty()) {
      for (const auto& r : AdministratorGrantedClosure(m.role_id)) roles.insert(r);
    }
  }
  roles.erase(kPublicRoleId);
  return roles;
}

std::set<std::string> Snapshot::AdministratorGrantedActingRoles(const Principal& principal) const {
  // A session that uses no system privilege (a scoped or catalog_access token, catalog rules)
  // acts through none of them.
  if (principal.token_holds_no_system_privilege() || principal.catalog_rules) return {};
  // Of those, the ones the session acts with (SET ROLE narrows them); never PUBLIC (which
  // everyone holds) nor a tenant's role.
  const auto acting = RolesOf(principal);
  std::set<std::string> roles;
  for (const auto& r : AdministratorGrantedRolesOf(principal)) {
    if (r != kPublicRoleId && acting.count(r) && TenantOf(PrincipalKind::kRole, r).empty()) roles.insert(r);
  }
  return roles;
}

std::set<std::string> Snapshot::AccountPrivilegeRoles(const Principal& principal) const {
  // A role principal (a trigger's owner) never manages accounts.
  if (principal.is_role() || principal.user_id.empty()) return {};
  return AdministratorGrantedActingRoles(principal);
}

bool Snapshot::RoleCarriesAccountPrivilege(const std::string& role_id) const {
  const auto closure = RoleClosure(role_id);
  return std::any_of(
      records_->system_privileges.begin(), records_->system_privileges.end(),
      [&](const SystemPrivilegeRecord& r) { return IsAccountPrivilege(r.privilege) && closure.count(r.role_id) > 0; });
}

bool Snapshot::RoleCarriesPolicyExemption(const std::string& role_id) const {
  const auto closure = RoleClosure(role_id);
  return std::any_of(
      records_->system_privileges.begin(), records_->system_privileges.end(),
      [&](const SystemPrivilegeRecord& r) { return IsPolicyExemption(r.privilege) && closure.count(r.role_id) > 0; });
}

std::vector<std::string> Snapshot::SystemAdminSources(const Principal& principal) const {
  std::vector<std::string> sources;
  if (records_->system_admins.empty() || principal.superuser || principal.is_role() || principal.user_id.empty())
    return sources;
  const UserRecord* user = FindUserById(principal.user_id);
  if (!user || !user->enabled) return sources;
  // A tenant's user stays inside its tenant, whatever the store says.
  if (!TenantOf(PrincipalKind::kUser, user->id).empty()) return sources;
  const std::set<std::string> roles = AdministratorGrantedRolesOf(principal);
  for (const auto& record : records_->system_admins) {
    if (record.kind == PrincipalKind::kUser ? record.principal_id == user->id : roles.count(record.principal_id) > 0) {
      sources.push_back(record.kind == PrincipalKind::kUser ? std::string() : record.principal_id);
    }
  }
  return sources;
}

bool Snapshot::RoleCarriesSystemAdmin(const std::string& role_id) const {
  if (records_->system_admins.empty()) return false;
  const auto closure = RoleClosure(role_id);
  return std::any_of(records_->system_admins.begin(), records_->system_admins.end(),
                     [&](const SystemAdminRecord& record) {
                       return record.kind == PrincipalKind::kRole && closure.count(record.principal_id) > 0;
                     });
}

bool Snapshot::UserCarriesSystemAdmin(const std::string& user_id) const {
  if (records_->system_admins.empty()) return false;
  for (const auto& record : records_->system_admins) {
    if (record.kind == PrincipalKind::kUser && record.principal_id == user_id) return true;
  }
  for (const auto& m : records_->memberships) {
    if (m.member_kind == PrincipalKind::kUser && m.member_id == user_id && RoleCarriesSystemAdmin(m.role_id)) return true;
  }
  return false;
}

std::set<std::string> Snapshot::HeldRoleIds(const Principal& principal) const {
  auto roles = EffectiveRoleIds(principal.user_id);
  if (principal.idp_groups.empty() || records_->group_mappings.empty()) return roles;
  const std::string tenant = TenantOf(PrincipalKind::kUser, principal.user_id);
  for (const auto& m : records_->group_mappings) {
    if (!m.issuer.empty() && m.issuer != principal.idp_issuer) continue;
    if (std::find(principal.idp_groups.begin(), principal.idp_groups.end(), m.group) ==
        principal.idp_groups.end()) {
      continue;
    }
    // Roles never cross a tenant, mapped ones included.
    if (!FindRoleById(m.role_id) || TenantOf(PrincipalKind::kRole, m.role_id) != tenant) continue;
    for (const auto& r : RoleClosure(m.role_id)) roles.insert(r);
  }
  return roles;
}

bool Snapshot::IsOwner(const Principal& principal, const OwnerRecord& owner) const {
  if (principal.superuser) return owner.owner_kind == OwnerKind::kSystem;
  switch (owner.owner_kind) {
    case OwnerKind::kSystem:
      return false;
    case OwnerKind::kUser:
      return !principal.is_role() && owner.owner_id == principal.user_id;
    case OwnerKind::kRole:
      return RolesOf(principal).count(owner.owner_id) > 0;
  }
  return false;
}

bool Snapshot::GrantCovers(const ObjectGrantRecord& grant, const AccessRequest& request) const {
  // Privilege
  if (grant.privilege != request.privilege &&
      !(grant.privilege == Privilege::kAll && IsTableLevel(request.privilege))) {
    return false;
  }
  // Scope
  if (!IdentifiersEqual(grant.target.catalog, request.object.catalog)) return false;
  switch (grant.scope) {
    case GrantScope::kCatalog:
      return true;
    case GrantScope::kSchema:
      // Another server's schema of that name (ConflictHere): its grants aren't this one's.
      return PathHasPrefix(request.object.schema_path, grant.target.schema_path) &&
             !ConflictHere(ObjectType::kSchema, grant.target);
    case GrantScope::kObject:
      return PathEquals(request.object.schema_path, grant.target.schema_path) &&
             IdentifiersEqual(request.object.object_name, grant.target.object_name) &&
             !ConflictHere(request.type == ObjectType::kTrigger ? ObjectType::kTrigger : ObjectType::kTable,
                                grant.target);
  }
  return false;
}

namespace {

// The catalog pattern match: '*' any run (also empty), '?' one character.
bool GlobMatches(std::string_view pattern, std::string_view text) {
  std::size_t p = 0, t = 0, star = std::string_view::npos, mark = 0;
  while (t < text.size()) {
    if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
      ++p;
      ++t;
    } else if (p < pattern.size() && pattern[p] == '*') {
      star = p++;
      mark = t;
    } else if (star != std::string_view::npos) {
      p = star + 1;
      t = ++mark;
    } else {
      return false;
    }
  }
  while (p < pattern.size() && pattern[p] == '*') ++p;
  return p == pattern.size();
}

}  // namespace

CatalogAccessLevel CatalogRuleLevel(const std::vector<CatalogRule>& rules, const std::string& catalog) {
  if (IdentifiersEqual(catalog, "system") || IdentifiersEqual(catalog, kServerSystemCatalog)) {
    return CatalogAccessLevel::kRead;
  }
  for (const auto& rule : rules) {
    if (GlobMatches(rule.pattern, catalog)) return rule.level;
  }
  return CatalogAccessLevel::kNone;
}

bool IsRulesAdministratorPrivilege(SystemPrivilege privilege) {
  return privilege == SystemPrivilege::kCheckpoint;
}

std::string RulesAdministratorRefusal(const std::string& what, SystemPrivilege privilege) {
  return what + " needs the " + SystemPrivilegeName(privilege) +
         " privilege, which an administrator token with catalog_access rules does not hold (it could reach "
         "data its rules don't allow, or change the server for every other tenant)";
}

std::string CatalogAccessTokenRefusal(const std::string& what, SystemPrivilege privilege, const std::string& user) {
  return what + " needs the " + SystemPrivilegeName(privilege) +
         " system privilege, which this session does not use: it signed in with a token that carries "
         "catalog_access rules, and such a session (like a scoped token's) uses no system privilege, whatever user " +
         user + "'s roles hold. Sign in without catalog_access rules to use it";
}

std::string CatalogAccessDenied(const std::string& catalog, CatalogAccessLevel needed, const std::string& user) {
  return "Access denied: You do not have " + std::string(needed == CatalogAccessLevel::kWrite ? "write" : "read") +
         " access to catalog '" + catalog + "' (catalog_access of user " + user + ")";
}

bool Snapshot::HoldsOnCatalog(const Principal& principal, Privilege privilege, const std::string& catalog) const {
  // An object no schema- or object-scope grant can name, owned by no one (\x1f is never
  // part of an identifier), read on a column no column grant can name: only a grant on
  // the whole catalog covers it. Check() applies scoped tokens and disabled users as for
  // any request.
  AccessRequest request;
  request.object.catalog = catalog;
  request.object.schema_path = {"\x1f"};
  request.object.object_name = "\x1f";
  request.type = ObjectType::kTable;
  request.privilege = privilege;
  request.columns = {"\x1f"};
  return Check(principal, request).allowed;
}

namespace {

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// Who the principal is in Ranger's terms: a store user by its name, its identity provider's
// groups and Ranger's own groups for it; a role principal (a view its role owns) as that role.
ranger::Subject RangerSubjectOf(const Snapshot& snap, const RangerMode& mode, const Principal& principal) {
  std::set<std::string> native;
  if (mode.native_roles_as_ranger_roles || principal.is_role()) {
    for (const auto& id : snap.RolesOf(principal)) {
      if (const RoleRecord* role = snap.FindRoleById(id)) native.insert(role->name);
    }
  }
  if (principal.is_role()) return mode.evaluator->SubjectFor("", {}, native);
  return mode.evaluator->SubjectFor(principal.user_name, principal.idp_groups, native);
}

// The user owning what `mapped` is checked on, for {OWNER}: the table's owner, else the
// schema's. "" when no user owns it (a role, the system, nothing recorded).
std::string RangerOwnerOf(const Snapshot& snap, const ObjectPath& object, const ranger::MappedRequest& mapped) {
  ObjectPath path = object;
  bool table = false;
  for (const auto& [name, value] : mapped.resource.parts) table = table || name == "table";
  if (!table) path.object_name.clear();
  const OwnerRecord* owner = snap.FindOwner(path);
  if (owner == nullptr || owner->owner_kind != OwnerKind::kUser) return "";
  // A shared store can record the owner of another server's object of the same name.
  if (snap.ConflictHere(owner->type, owner->object)) return "";
  const UserRecord* user = snap.FindUserById(owner->owner_id);
  return user ? user->name : "";
}

std::string RangerFingerprint(const Snapshot& snap, const Principal& principal) {
  const RangerMode& mode = *snap.ranger();
  return mode.evaluator->Fingerprint(RangerSubjectOf(snap, mode, principal));
}

}  // namespace

Snapshot::RangerIdentity Snapshot::RangerIdentityOf(const Principal& principal) const {
  if (!ranger_) return {};
  auto subject = RangerSubjectOf(*this, *ranger_, principal);
  return {std::move(subject.user), std::move(subject.groups), std::move(subject.roles)};
}

AccessDecision Snapshot::RangerCheck(const Principal& principal, const AccessRequest& request) const {
  const ranger::MappedRequest mapped = ranger::MapRequest(request.object, request.type, request.privilege);
  const ranger::Subject subject = RangerSubjectOf(*this, *ranger_, principal);
  const std::string owner = RangerOwnerOf(*this, request.object, mapped);
  const int64_t now = NowMs();
  const ranger::Evaluator& evaluator = *ranger_->evaluator;
  const bool on_table = !mapped.resource.parts.empty() && mapped.resource.parts.back().first == "table";

  // SELECT of named columns: each column is a request of its own, as in Ranger's Hive plugin.
  if (request.privilege == Privilege::kSelect && on_table && !request.columns.empty()) {
    std::vector<std::string> missing;
    ranger::Decision first_allow, first_deny;
    for (const auto& column : request.columns) {
      ranger::Resource resource = mapped.resource;
      resource.parts.emplace_back("column", column);
      const ranger::Decision decision = evaluator.Access(resource, mapped.access_type, subject, owner, now);
      if (decision.allowed) {
        if (first_allow.policy_id < 0) first_allow = decision;
      } else {
        missing.push_back(column);
        if (first_deny.reason.empty()) first_deny = decision;
      }
    }
    if (missing.empty()) {
      return {true, first_allow.reason, "ranger", first_allow.policy_id, first_allow.policy_version};
    }
    std::string list;
    for (size_t i = 0; i < missing.size(); ++i) list += (i ? ", " : "") + missing[i];
    return {false, "no SELECT on column(s) " + list + ": " + first_deny.reason, "", first_deny.policy_id,
            first_deny.policy_version};
  }
  const ranger::Decision decision = evaluator.Access(mapped.resource, mapped.access_type, subject, owner, now);
  return {decision.allowed, decision.reason, decision.allowed ? "ranger" : "", decision.policy_id,
          decision.policy_version};
}

bool Snapshot::RangerListed(const Principal& principal, const AccessRequest& request) const {
  if (RolesOf(principal).empty()) return false;  // an unknown or disabled user, an unknown role
  if (name_changes_ && Superseded(request.object, &principal)) return false;  // as Check
  ranger::MappedRequest mapped = ranger::MapRequest(request.object, request.type, request.privilege);
  for (const auto& column : request.columns) mapped.resource.parts.emplace_back("column", column);
  const ranger::Subject subject = RangerSubjectOf(*this, *ranger_, principal);
  return ranger_->evaluator
      ->Access(mapped.resource, ranger::kAnyAccess, subject, RangerOwnerOf(*this, request.object, mapped), NowMs())
      .allowed;
}

AccessDecision Snapshot::Check(const Principal& principal, const AccessRequest& request) const {
  if (principal.superuser) return {true, "superuser", "superuser"};
  // The server's system catalog holds only read-only views, which read with the
  // reader's own rights (no owner): reading one needs no grant, and every table and
  // table function its query reads is checked as the reader's.
  if (request.privilege == Privilege::kSelect && IdentifiersEqual(request.object.catalog, kServerSystemCatalog)) {
    return {true, "the server's system catalog", ""};
  }
  if (principal.catalog_rules) {
    const auto level = CatalogRuleLevel(*principal.catalog_rules, request.object.catalog);
    const bool reading = request.privilege == Privilege::kSelect;
    if (level == CatalogAccessLevel::kWrite || (reading && level == CatalogAccessLevel::kRead)) {
      return {true, "catalog_access", "catalog_access"};
    }
    return {false,
            level == CatalogAccessLevel::kRead
                ? "catalog_access allows only reading catalog " + request.object.catalog
                : "catalog_access allows no access to catalog " + request.object.catalog,
            ""};
  }
  // A scoped token narrows everything below, the owner's rights included.
  if (principal.scope) {
    if (!principal.scope->privileges.count(request.privilege)) {
      return {false, "scoped token: privilege not allowed", ""};
    }
    if (!principal.scope->catalogs.empty() && !IdentifiersEqual(request.object.catalog, "temp") &&
        request.type != ObjectType::kTableFunction) {
      bool reachable = false;
      for (const auto& c : principal.scope->catalogs) {
        reachable = reachable || IdentifiersEqual(c, request.object.catalog);
      }
      if (!reachable) return {false, "scoped token: catalog not allowed", ""};
    }
  }
  const auto roles = RolesOf(principal);
  if (roles.empty()) {
    return {false, principal.is_role() ? "unknown role" : "unknown or disabled user", ""};
  }
  // The name's records are another object's than the one this transaction sees: they give it
  // nothing (in Ranger mode too: its policies ask who owns the object).
  if (name_changes_ && Superseded(request.object, &principal)) {
    AccessDecision refused{false, "the name's access-control records are not those of the object this transaction sees",
                           ""};
    refused.superseded = true;
    return refused;
  }
  // Ranger mode: its policies decide, in place of owners and grants.
  if (ranger_) return RangerCheck(principal, request);

  // The owner holds every privilege on the object (for a schema: on the schema
  // itself, which covers DROP SCHEMA).
  // (Sequences have no owner record: one at the same path is a table's or view's.)
  if (request.type != ObjectType::kSequence) {
    const OwnerRecord* owner =
        request.type == ObjectType::kTrigger ? FindTriggerOwner(request.object) : FindOwner(request.object);
    // Records of a name held on record only by other servers are their object's, not this
    // server's object of that name (Snapshot::holders): they grant nothing here.
    if (owner && IsOwner(principal, *owner) && !request.not_by_object_owner &&
        !ConflictHere(owner->type, owner->object)) {
      return {true, "owner", "owner"};
    }
  }
  // The owner of a schema may create objects in it and drop them, as in Postgres. A
  // child schema (DuckDB 2.0's nested schemas) is an object of its parent: the parent's
  // owner may create and drop it.
  switch (request.privilege) {
    case Privilege::kCreateTable:
    case Privilege::kCreateView:
    case Privilege::kDropTable:
    case Privilege::kDropView:
    case Privilege::kUsage: {
      ObjectPath schema = request.object;
      schema.object_name.clear();
      if (request.type != ObjectType::kSchema && !schema.schema_path.empty()) {
        if (const OwnerRecord* owner = FindOwner(schema)) {
          if (owner->type == ObjectType::kSchema && IsOwner(principal, *owner) &&
              !ConflictHere(ObjectType::kSchema, schema)) {
            return {true, "owner of the schema", "owner"};
          }
        }
      }
      break;
    }
    case Privilege::kCreateSchema:
    case Privilege::kDropSchema: {
      if (request.type == ObjectType::kSchema && request.object.schema_path.size() > 1) {
        ObjectPath parent = request.object;
        parent.object_name.clear();
        parent.schema_path.pop_back();
        if (const OwnerRecord* owner = FindOwner(parent)) {
          if (owner->type == ObjectType::kSchema && IsOwner(principal, *owner) &&
              !ConflictHere(ObjectType::kSchema, parent)) {
            return {true, "owner of the parent schema", "owner"};
          }
        }
      }
      break;
    }
    default:
      break;
  }

  std::set<std::string> covered_columns;
  bool all_columns = false;
  std::string satisfying_role;
  for (const auto& role_id : roles) {
    auto it = records_->grants_by_role.find(role_id);
    if (it == records_->grants_by_role.end()) continue;
    for (const ObjectGrantRecord* grant : it->second) {
      if (!GrantCovers(*grant, request)) continue;
      const RoleRecord* role = FindRoleById(role_id);
      if (request.privilege != Privilege::kSelect || grant->columns.empty()) {
        return {true, "granted " + PrivilegeName(grant->privilege), role ? role->name : role_id};
      }
      for (const auto& c : grant->columns) covered_columns.insert(FoldIdentifier(c));
      if (satisfying_role.empty() && role) satisfying_role = role->name;
    }
  }
  if (request.privilege == Privilege::kSelect && !covered_columns.empty() && !all_columns) {
    std::vector<std::string> missing;
    for (const auto& c : request.columns) {
      if (!covered_columns.count(FoldIdentifier(c))) missing.push_back(c);
    }
    if (missing.empty()) return {true, "granted SELECT on the columns read", satisfying_role};
    std::string list;
    for (size_t i = 0; i < missing.size(); ++i) list += (i ? ", " : "") + missing[i];
    return {false, "no SELECT on column(s) " + list, ""};
  }
  return {false, "no " + PrivilegeName(request.privilege) + " privilege", ""};
}

namespace {

// DuckDB's own views (catalog system), Hardcharger's (_hardcharger_system) and the
// session's temporary objects (temp).
bool EngineCatalog(const std::string& catalog) {
  return IdentifiersEqual(catalog, "system") || IdentifiersEqual(catalog, "temp") ||
         IdentifiersEqual(catalog, kServerSystemCatalog);
}

}  // namespace

bool Snapshot::ObjectListed(const Principal& principal, const ObjectPath& object) const {
  if (principal.superuser) return true;
  if (!CatalogVisible(principal, object.catalog)) return false;
  if (EngineCatalog(object.catalog)) return true;
  if (ranger_ && !principal.catalog_rules && !principal.scope) {
    return RangerListed(principal, AccessRequest{object, ObjectType::kTable, Privilege::kSelect, {}});
  }
  // SELECT with no columns named: any column grant is enough, as for count(*).
  for (const Privilege privilege : TableLevelPrivileges()) {
    if (Check(principal, AccessRequest{object, ObjectType::kTable, privilege, {}}).allowed) return true;
  }
  return false;
}

std::optional<std::vector<PathArgument>> Snapshot::TableFunctionPathArguments(const Principal& principal,
                                                                                const std::string& name) const {
  if (principal.superuser) return std::vector<PathArgument>{};
  if (principal.catalog_rules || principal.scope) return std::nullopt;
  bool granted = false;
  std::vector<PathArgument> arguments;
  // Ranger mode: Ranger decides who may call it; the path arguments it reads files through are
  // the ones GRANT EXECUTE ON TABLE FUNCTION declared here (to any role), so they still go
  // through the storage privileges.
  std::set<std::string> roles;
  if (ranger_) {
    if (RolesOf(principal).empty()) return std::nullopt;
    ObjectPath function;
    function.object_name = name;
    if (!RangerCheck(principal, AccessRequest{function, ObjectType::kTableFunction, Privilege::kExecute, {}}).allowed) {
      return std::nullopt;
    }
    granted = true;
    for (const auto& [role_id, unused] : records_->grants_by_role) roles.insert(role_id);
  } else {
    roles = RolesOf(principal);
  }
  for (const auto& role_id : roles) {
    auto it = records_->grants_by_role.find(role_id);
    if (it == records_->grants_by_role.end()) continue;
    for (const ObjectGrantRecord* grant : it->second) {
      if (grant->privilege != Privilege::kExecute || !grant->target.IsTableFunction() ||
          !IdentifiersEqual(grant->target.object_name, name)) {
        continue;
      }
      granted = true;
      for (const auto& stored : grant->columns) {
        auto argument = PathArgument::FromStored(stored);
        if (!argument) continue;
        const bool known = std::any_of(arguments.begin(), arguments.end(), [&](const PathArgument& a) {
          return a.position == argument->position && IdentifiersEqual(a.parameter, argument->parameter);
        });
        if (!known) arguments.push_back(*argument);
      }
    }
  }
  if (!granted) return std::nullopt;
  return arguments;
}

bool Snapshot::SequenceListed(const Principal& principal, const ObjectPath& sequence) const {
  if (principal.superuser) return true;
  if (!CatalogVisible(principal, sequence.catalog)) return false;
  if (EngineCatalog(sequence.catalog) || principal.catalog_rules) return true;
  if (Check(principal, AccessRequest{sequence, ObjectType::kSequence, Privilege::kUsage, {}}).allowed) return true;
  ObjectPath schema = sequence;
  schema.object_name.clear();
  return Check(principal, AccessRequest{schema, ObjectType::kSchema, Privilege::kDropSequence, {}}).allowed;
}

bool Snapshot::ColumnListed(const Principal& principal, const ObjectPath& table, const std::string& column) const {
  if (principal.superuser) return true;
  if (!CatalogVisible(principal, table.catalog)) return false;
  if (EngineCatalog(table.catalog)) return true;
  if (ranger_ && !principal.catalog_rules && !principal.scope) {
    return RangerListed(principal, AccessRequest{table, ObjectType::kTable, Privilege::kSelect, {column}});
  }
  for (const Privilege privilege : TableLevelPrivileges()) {
    std::vector<std::string> columns;
    if (privilege == Privilege::kSelect) columns.push_back(column);
    if (Check(principal, AccessRequest{table, ObjectType::kTable, privilege, columns}).allowed) return true;
  }
  return false;
}

bool Snapshot::SchemaListed(const Principal& principal, const ObjectPath& schema) const {
  if (principal.superuser) return true;
  if (!CatalogVisible(principal, schema.catalog)) return false;
  // catalog_access rules decide by catalog: a catalog they show, they let the principal read.
  if (EngineCatalog(schema.catalog) || principal.catalog_rules) return true;
  if (principal.scope && !principal.scope->catalogs.empty()) {
    bool reachable = false;
    for (const auto& c : principal.scope->catalogs) reachable = reachable || IdentifiersEqual(c, schema.catalog);
    if (!reachable) return false;
  }
  if (ranger_) {
    // A scoped token's catalogs narrowed it above; Ranger's policies decide the rest.
    ObjectPath path = schema;
    path.object_name.clear();
    return RangerListed(principal, AccessRequest{path, ObjectType::kSchema, Privilege::kDropSchema, {}});
  }
  const auto roles = RolesOf(principal);
  if (roles.empty()) return false;
  // On the schema or one it is in (it covers this one), on a schema in it, or on an object in it.
  auto related = [&](const ObjectPath& target, GrantScope scope) {
    if (!IdentifiersEqual(target.catalog, schema.catalog)) return false;
    switch (scope) {
      case GrantScope::kCatalog:
        return true;
      case GrantScope::kSchema:
        return PathHasPrefix(schema.schema_path, target.schema_path) ||
               PathHasPrefix(target.schema_path, schema.schema_path);
      case GrantScope::kObject:
        return PathHasPrefix(target.schema_path, schema.schema_path);
    }
    return false;
  };
  for (const auto& role_id : roles) {
    auto it = records_->grants_by_role.find(role_id);
    if (it == records_->grants_by_role.end()) continue;
    for (const ObjectGrantRecord* grant : it->second) {
      // A scoped token narrows grants to its privileges (ALL: any of them).
      if (principal.scope && grant->privilege != Privilege::kAll &&
          !principal.scope->privileges.count(grant->privilege)) {
        continue;
      }
      if (principal.scope && grant->privilege == Privilege::kAll && principal.scope->privileges.empty()) continue;
      if (related(grant->target, grant->scope)) return true;
    }
  }
  for (const auto& owner : names_->owners) {
    if (IdentifiersEqual(owner.object.catalog, schema.catalog) &&
        PathHasPrefix(owner.object.schema_path, schema.schema_path) && IsOwner(principal, owner)) {
      return true;
    }
  }
  return false;
}

std::set<std::string> Snapshot::RightsOf(const Principal& principal) const {
  std::set<std::string> rights;
  for (const auto& role_id : RolesOf(principal)) {
    rights.insert("role\x1f" + role_id);
    auto it = records_->grants_by_role.find(role_id);
    if (it == records_->grants_by_role.end()) continue;
    for (const ObjectGrantRecord* g : it->second) {
      std::vector<std::string> columns;
      for (const auto& c : g->columns) columns.push_back(FoldIdentifier(c));
      std::sort(columns.begin(), columns.end());
      std::string key = "grant\x1f" + PrivilegeName(g->privilege) + "\x1f" +
                        std::to_string(static_cast<int>(g->scope)) + "\x1f" + ObjectKey(g->target);
      // Each column is its own right, so narrowing a column grant takes one away.
      if (columns.empty()) {
        rights.insert(key);
      } else {
        for (const auto& c : columns) rights.insert(key + "\x1f" + c);
      }
    }
  }
  for (const auto& o : names_->owners) {
    if (IsOwner(principal, o)) rights.insert("owner\x1f" + ObjectKey(o.object));
  }
  for (auto p : AllSystemPrivileges()) {
    if (!principal.superuser && HasSystemPrivilege(principal, p)) {
      rights.insert("system\x1f" + SystemPrivilegeName(p));
    }
  }
  return rights;
}

namespace {

// What the principal's row and masking policies are: any change to them can
// hide rows or mask columns that a running statement was planned to see.
std::string PolicyFingerprint(const Snapshot& snap, const Principal& principal) {
  std::set<std::string> parts;
  for (const auto& p : snap.row_policies()) {
    // Any policy makes its table protected (no rows unless one applies); the
    // ones that apply decide which rows.
    parts.insert("protected\x1f" + ObjectKey(p.table));
    for (const auto* applicable : snap.ApplicableRowPolicies(principal, p.table)) {
      if (applicable->id == p.id) {
        parts.insert("row\x1f" + ObjectKey(p.table) + "\x1f" + p.id + "\x1f" + p.predicate +
                     (p.permissive ? "\x1f"
                                     "p"
                                   : "\x1f"
                                     "r"));
      }
    }
  }
  for (const auto& b : snap.mask_bindings()) {
    const auto* policy = snap.FindMaskingPolicyById(b.policy_id);
    bool exempt = true;
    for (const auto& [column, applicable] : snap.ApplicableMasks(principal, b.table)) {
      if (IdentifiersEqual(column, b.column)) exempt = false;
    }
    parts.insert("mask\x1f" + ObjectKey(b.table) + "\x1f" + FoldIdentifier(b.column) + "\x1f" +
                 (policy ? policy->body : "") +
                 (exempt ? "\x1f"
                           "exempt"
                         : ""));
  }
  if (const auto* user = snap.FindUserById(principal.user_id)) {
    for (const auto& [k, v] : user->attributes) parts.insert("attr\x1f" + k + "\x1f" + v);
  }
  std::string out;
  for (const auto& p : parts) out += p + "\x1e";
  return out;
}

}  // namespace

bool Snapshot::LostRightsSince(const Snapshot& before, const Principal& principal) const {
  if (PolicyFingerprint(before, principal) != PolicyFingerprint(*this, principal)) return true;
  if (ranger_ || before.ranger_) {
    // Ranger decides: a change to a policy that names the principal (or to its groups and
    // roles) may have taken something away, and its grants here count for nothing.
    if (!ranger_ || !before.ranger_) return true;
    return RangerFingerprint(before, principal) != RangerFingerprint(*this, principal);
  }
  const auto after = RightsOf(principal);
  static const std::string kOwnerPrefix = "owner\x1f";
  for (const auto& right : before.RightsOf(principal)) {
    if (after.count(right)) continue;
    if (right.rfind(kOwnerPrefix, 0) == 0) {
      const std::string key = right.substr(kOwnerPrefix.size());
      if (std::none_of(names_->owners.begin(), names_->owners.end(),
                       [&](const OwnerRecord& o) { return ObjectKey(o.object) == key; })) {
        continue;  // dropped: nothing left to protect
      }
    }
    return true;
  }
  return false;
}

bool Snapshot::HasSystemPrivilege(const Principal& principal, SystemPrivilege privilege) const {
  if (principal.superuser) return true;
  // An administrator's token with catalog_access rules keeps the administration that
  // reaches no data (instance settings, checkpoints). The rest reaches data by a path
  // the rules don't name: DETACH a denied catalog and ATTACH its file under a name they
  // allow, read the database file, an extension's scanner, a secret's remote storage.
  if (principal.catalog_rules) return principal.rules_administrator && IsRulesAdministratorPrivilege(privilege);
  if (principal.token_holds_no_system_privilege()) return false;  // a scoped or catalog_access token
  // An account privilege or a policy exemption counts only through the administrator's own
  // memberships.
  const auto roles = IsAccountPrivilege(privilege)  ? AccountPrivilegeRoles(principal)
                     : IsPolicyExemption(privilege) ? AdministratorGrantedActingRoles(principal)
                                                    : RolesOf(principal);
  for (const auto& r : records_->system_privileges) {
    if (r.privilege == privilege && r.location.empty() && roles.count(r.role_id)) return true;
  }
  return false;
}

bool Snapshot::AnyTriggerOwnerExempt() const {
  if (std::none_of(records_->system_privileges.begin(), records_->system_privileges.end(),
                   [](const SystemPrivilegeRecord& r) { return IsPolicyExemption(r.privilege); })) {
    return false;
  }
  for (const auto& o : names_->owners) {
    if (o.type != ObjectType::kTrigger) continue;
    Principal owner;
    if (o.owner_kind == OwnerKind::kUser) {
      const UserRecord* user = FindUserById(o.owner_id);
      if (!user) continue;
      owner = Principal::User(user->id, user->name);
    } else if (o.owner_kind == OwnerKind::kRole) {
      const RoleRecord* role = FindRoleById(o.owner_id);
      if (!role) continue;
      owner = Principal::Role(role->id, role->name);
    } else {
      continue;
    }
    if (ExemptFromPolicies(owner, SystemPrivilege::kExemptRowPolicies) ||
        ExemptFromPolicies(owner, SystemPrivilege::kExemptMaskingPolicies)) {
      return true;
    }
  }
  return false;
}

bool Snapshot::ExemptFromPolicies(const Principal& principal, SystemPrivilege exemption) const {
  if (!IsPolicyExemption(exemption)) return false;
  // Policies never apply to the administrator (nor to a session acting as System Admin).
  if (principal.superuser) return true;
  // Ranger mode: who sees what unfiltered or unmasked is Ranger's to say (MASK_NONE, an
  // empty filter); an exemption granted here gives nothing.
  if (ranger_) return false;
  // A session that holds an exemption asks the store before each statement; when it did
  // not answer, the policies apply.
  if (principal.policy_exemptions_unverified) return false;
  // Asked before every statement of every store user: most stores grant none.
  if (std::none_of(records_->system_privileges.begin(), records_->system_privileges.end(),
                   [&](const SystemPrivilegeRecord& r) { return r.privilege == exemption; })) {
    return false;
  }
  // A tenant's user or role is never exempt: a system privilege reaches the whole server.
  if (!TenantOfPrincipal(principal).empty()) return false;
  // Nor through a scoped token or a token with catalog_access rules (HasSystemPrivilege).
  return HasSystemPrivilege(principal, exemption);
}

bool Snapshot::HasStorageAccess(const Principal& principal, SystemPrivilege privilege, const StoragePath& path,
                                const LocalPathContext& context) const {
  if (principal.superuser) return true;
  // As HasSystemPrivilege: rules principals, scoped tokens and catalog_access tokens hold
  // no storage privilege.
  if (principal.catalog_rules || principal.token_holds_no_system_privilege()) return false;
  const auto storage = StorageOf(privilege);
  if (!storage || storage->first != path.kind) return false;
  const auto roles = RolesOf(principal);
  for (const auto& r : records_->system_privileges) {
    if (r.privilege != privilege || !roles.count(r.role_id)) continue;
    if (r.location.empty() || LocationCovers(path.kind, r.location, path, context)) return true;
  }
  return false;
}

std::optional<std::vector<std::string>> Snapshot::StorageLocationsOf(const Principal& principal,
                                                                     SystemPrivilege privilege) const {
  if (principal.superuser) return std::nullopt;
  std::vector<std::string> locations;
  if (principal.catalog_rules || principal.token_holds_no_system_privilege()) return locations;
  const auto roles = RolesOf(principal);
  for (const auto& r : records_->system_privileges) {
    if (r.privilege != privilege || !roles.count(r.role_id)) continue;
    if (r.location.empty()) return std::nullopt;
    locations.push_back(r.location);
  }
  return locations;
}

bool Snapshot::CanGrantSystemPrivilege(const Principal& principal, SystemPrivilege privilege,
                                       const std::string& location) const {
  if (principal.is_unrestricted_administrator()) return true;
  // Never delegated, whatever a store row says about an admin option: no admin option passes
  // an account privilege or a policy exemption on.
  if (IsAccountPrivilege(privilege) || IsPolicyExemption(privilege)) return false;
  // A session that uses no system privilege grants none either.
  if (principal.token_holds_no_system_privilege()) return false;
  const auto roles = RolesOf(principal);
  for (const auto& r : records_->system_privileges) {
    if (r.privilege == privilege && r.admin_option && roles.count(r.role_id) &&
        LocationWithin(r.location, location)) {
      return true;
    }
  }
  return false;
}

const MaskingPolicyRecord* Snapshot::FindMaskingPolicyByName(const std::string& name) const {
  for (const auto& m : records_->masking_policies) {
    if (IdentifiersEqual(m.name, name)) return &m;
  }
  return nullptr;
}

const MaskingPolicyRecord* Snapshot::FindMaskingPolicyById(const std::string& id) const {
  for (const auto& m : records_->masking_policies) {
    if (m.id == id) return &m;
  }
  return nullptr;
}

std::vector<const RowPolicyRecord*> Snapshot::RowPoliciesOn(const ObjectPath& table) const {
  std::vector<const RowPolicyRecord*> found;
  const std::string key = ObjectKey(table);
  for (const auto& p : records_->row_policies) {
    if (ObjectKey(p.table) == key) found.push_back(&p);
  }
  return found;
}

// ---- Ranger's row filters and masks, as records ----

const RowPolicyRecord* RangerRecords::RowPolicy(const std::string& key, const RowPolicyRecord& record) const {
  MutexLock lock(mutex_);
  auto& slot = row_policies_[key];
  if (!slot) slot = std::make_unique<RowPolicyRecord>(record);
  return slot.get();
}

const MaskingPolicyRecord* RangerRecords::Mask(const std::string& key, const MaskingPolicyRecord& record) const {
  MutexLock lock(mutex_);
  auto& slot = masks_[key];
  if (!slot) slot = std::make_unique<MaskingPolicyRecord>(record);
  return slot.get();
}

namespace {}  // namespace

std::vector<const RowPolicyRecord*> Snapshot::GoverningRowPolicies(const Principal& principal,
                                                                   const ObjectPath& table) const {
  return ranger_ ? ApplicableRowPolicies(principal, table) : RowPoliciesOn(table);
}

std::vector<const RowPolicyRecord*> Snapshot::ApplicableRowPolicies(const Principal& principal,
                                                                    const ObjectPath& table) const {
  if (ranger_) {
    // The one row filter Ranger gives the principal on the table: none, or a permissive
    // record of it (FALSE while its policy cannot be enforced).
    if (principal.superuser || RolesOf(principal).empty()) return {};
    const auto mapped = ranger::MapRequest(table, ObjectType::kTable, Privilege::kSelect);
    const auto shown = ranger_->evaluator->RowFilter(mapped.resource, RangerSubjectOf(*this, *ranger_, principal),
                                                     RangerOwnerOf(*this, table, mapped), NowMs());
    if (!shown || shown->none) return {};
    const std::string item = shown->unusable ? "unusable" : std::to_string(shown->item);
    RowPolicyRecord record{"ranger:" + std::to_string(shown->policy->id) + ":" + item,
                           ranger::PolicyLabel(*shown->policy),
                           table,
                           true,
                           {},
                           shown->unusable ? std::string("false") : shown->expression};
    return {ranger_->records->RowPolicy(record.id + "\x1f" + ObjectKey(table), record)};
  }
  std::vector<const RowPolicyRecord*> found;
  const auto roles = RolesOf(principal);
  for (const auto* p : RowPoliciesOn(table)) {
    bool applies = p->role_ids.empty();
    for (const auto& r : p->role_ids) applies = applies || roles.count(r) > 0;
    if (applies) found.push_back(p);
  }
  return found;
}

std::vector<std::pair<std::string, const MaskingPolicyRecord*>> Snapshot::ApplicableMasks(
    const Principal& principal, const ObjectPath& table, const std::vector<std::string>& columns) const {
  if (!ranger_) return ApplicableMasks(principal, table);
  std::vector<std::pair<std::string, const MaskingPolicyRecord*>> found;
  if (principal.superuser || RolesOf(principal).empty()) return found;
  const auto mapped = ranger::MapRequest(table, ObjectType::kTable, Privilege::kSelect);
  const auto subject = RangerSubjectOf(*this, *ranger_, principal);
  const std::string owner = RangerOwnerOf(*this, table, mapped);
  const int64_t now = NowMs();
  for (const auto& column : columns) {
    ranger::Resource resource = mapped.resource;
    resource.parts.emplace_back("column", column);
    const auto shown = ranger_->evaluator->Mask(resource, subject, owner, now);
    if (!shown || shown->none) continue;
    if (shown->unusable) {
      found.emplace_back(column, nullptr);  // read it nowhere (the rewrite refuses)
      continue;
    }
    const ranger::PolicyItem& item = shown->policy->masks[shown->item];
    MaskingPolicyRecord record{"ranger:" + std::to_string(shown->policy->id) + ":" + std::to_string(shown->item),
                               ranger::PolicyLabel(*shown->policy) + " (" + item.mask_type + ")",
                               ranger::kMaskParameter,
                               "ANY",
                               "the column's type",
                               shown->expression};
    found.emplace_back(column, ranger_->records->Mask(record.id, record));
  }
  return found;
}

std::vector<std::pair<std::string, const MaskingPolicyRecord*>> Snapshot::ApplicableMasks(
    const Principal& principal, const ObjectPath& table) const {
  if (ranger_) {
    // Without the table's columns: those its mask policies name by value.
    const auto mapped = ranger::MapRequest(table, ObjectType::kTable, Privilege::kSelect);
    return ApplicableMasks(
        principal, table,
        ranger_->evaluator->NamedMaskColumns(mapped.resource, RangerSubjectOf(*this, *ranger_, principal).user));
  }
  std::vector<std::pair<std::string, const MaskingPolicyRecord*>> found;
  const std::string key = ObjectKey(table);
  const auto roles = RolesOf(principal);
  for (const auto& b : records_->mask_bindings) {
    if (ObjectKey(b.table) != key) continue;
    bool exempt = false;
    for (const auto& r : b.exempt_role_ids) exempt = exempt || roles.count(r) > 0;
    if (exempt) continue;
    // A binding whose policy is gone masks with nothing: fail closed in the rewrite.
    found.emplace_back(b.column, FindMaskingPolicyById(b.policy_id));
  }
  return found;
}

const TenantRecord* Snapshot::FindTenantByName(const std::string& name) const {
  for (const auto& t : records_->tenants) {
    if (IdentifiersEqual(t.name, name)) return &t;
  }
  return nullptr;
}

const TenantRecord* Snapshot::FindTenantById(const std::string& id) const {
  for (const auto& t : records_->tenants) {
    if (t.id == id) return &t;
  }
  return nullptr;
}

std::string Snapshot::TenantOf(PrincipalKind kind, const std::string& id) const {
  for (const auto& p : records_->principal_tenants) {
    if (p.kind == kind && p.principal_id == id) return p.tenant_id;
  }
  return "";
}

std::string Snapshot::TenantOfPrincipal(const Principal& principal) const {
  if (principal.superuser) return "";
  if (principal.is_role()) return TenantOf(PrincipalKind::kRole, principal.role_id);
  return TenantOf(PrincipalKind::kUser, principal.user_id);
}

std::string Snapshot::TenantOfCatalog(const std::string& catalog) const {
  for (const auto& c : records_->catalog_tenants) {
    if (IdentifiersEqual(c.catalog, catalog)) return c.tenant_id;
  }
  return "";
}

std::set<std::string> Snapshot::TenantCatalogs(const std::string& tenant_id) const {
  std::set<std::string> catalogs;
  for (const auto& c : records_->catalog_tenants) {
    if (c.tenant_id == tenant_id) catalogs.insert(FoldIdentifier(c.catalog));
  }
  return catalogs;
}

bool Snapshot::RestrictsCatalogs(const Principal& principal) const {
  if (principal.superuser) return false;
  return principal.catalog_rules || !principal.hidden_catalogs.empty() ||
         !TenantOfPrincipal(principal).empty();
}

bool Snapshot::CatalogVisible(const Principal& principal, const std::string& catalog) const {
  if (principal.superuser) return true;
  for (const auto& hidden : principal.hidden_catalogs) {
    if (IdentifiersEqual(hidden, catalog)) return false;
  }
  if (principal.catalog_rules) {
    // DuckDB's temp is listed for everyone; what may be done there, the rules decide.
    return IdentifiersEqual(catalog, "temp") ||
           CatalogRuleLevel(*principal.catalog_rules, catalog) != CatalogAccessLevel::kNone;
  }
  const std::string tenant = TenantOfPrincipal(principal);
  if (tenant.empty()) return true;
  if (IdentifiersEqual(catalog, "temp") || IdentifiersEqual(catalog, "system") ||
      IdentifiersEqual(catalog, kServerSystemCatalog)) {
    return true;
  }
  return TenantOfCatalog(catalog) == tenant;
}

const RoleRecord* Snapshot::TenantRole(const std::string& tenant_id, const char* suffix) const {
  const TenantRecord* tenant = FindTenantById(tenant_id);
  return tenant ? FindRoleByName(tenant->name + suffix) : nullptr;
}

// ---------------------------------------------------------------------------
// Delegation
// ---------------------------------------------------------------------------

namespace {

// Does a grant held WITH GRANT OPTION cover passing on `wanted` (same
// privilege, a scope at least as wide, and every column wanted)?
bool HolderCovers(const ObjectGrantRecord& holder, GrantScope scope, const ObjectPath& target,
                  Privilege privilege, const std::vector<std::string>& columns) {
  if (!holder.grant_option) return false;
  if (holder.privilege != privilege &&
      !(holder.privilege == Privilege::kAll && IsTableLevel(privilege))) {
    return false;
  }
  if (!IdentifiersEqual(holder.target.catalog, target.catalog)) return false;
  switch (holder.scope) {
    case GrantScope::kCatalog:
      break;
    case GrantScope::kSchema:
      if (scope == GrantScope::kCatalog) return false;
      if (!PathHasPrefix(target.schema_path, holder.target.schema_path)) return false;
      break;
    case GrantScope::kObject:
      if (scope != GrantScope::kObject) return false;
      if (!PathEquals(target.schema_path, holder.target.schema_path) ||
          !IdentifiersEqual(target.object_name, holder.target.object_name)) {
        return false;
      }
      break;
  }
  if (!holder.columns.empty()) {
    if (columns.empty()) return false;  // a column grant cannot become a whole-table one
    for (const auto& c : columns) {
      if (std::none_of(holder.columns.begin(), holder.columns.end(),
                       [&](const std::string& h) { return IdentifiersEqual(h, c); })) {
        return false;
      }
    }
  }
  return true;
}

// The object, or for a schema-scope grant the schema, whose owner may grant on it.
ObjectPath OwnedTarget(GrantScope scope, const ObjectPath& target) {
  ObjectPath owned = target;
  if (scope == GrantScope::kSchema) owned.object_name.clear();
  return owned;
}

}  // namespace

bool Snapshot::CanGrant(const Principal& principal, GrantScope scope, const ObjectPath& target,
                        Privilege privilege, const std::vector<std::string>& columns) const {
  if (principal.superuser) return true;
  const auto roles = RolesOf(principal);
  if (roles.empty()) return false;
  if (scope != GrantScope::kCatalog) {
    if (const OwnerRecord* owner = FindOwner(OwnedTarget(scope, target))) {
      if (IsOwner(principal, *owner)) return true;
    }
    // The owner of the schema an object is in may grant on the object too, unless another
    // principal owns the object (as in PostgreSQL: a schema's owner may drop what is in it,
    // never hand out rights to another's object).
    if (scope == GrantScope::kObject && FindOwner(OwnedTarget(scope, target)) == nullptr) {
      ObjectPath schema = target;
      schema.object_name.clear();
      if (const OwnerRecord* owner = FindOwner(schema)) {
        if (owner->type == ObjectType::kSchema && IsOwner(principal, *owner)) return true;
      }
    }
  }
  for (const auto& role_id : roles) {
    auto it = records_->grants_by_role.find(role_id);
    if (it == records_->grants_by_role.end()) continue;
    for (const ObjectGrantRecord* g : it->second) {
      if (HolderCovers(*g, scope, target, privilege, columns)) return true;
    }
  }
  return false;
}

bool Snapshot::CanAdminRole(const Principal& principal, const std::string& role_id) const {
  if (principal.superuser) return true;
  const auto roles = RolesOf(principal);
  if (roles.empty()) return false;
  for (const auto& m : records_->memberships) {
    if (m.role_id != role_id || !m.admin_option) continue;
    if (m.member_kind == PrincipalKind::kUser && !principal.is_role() &&
        m.member_id == principal.user_id) {
      return true;
    }
    if (m.member_kind == PrincipalKind::kRole && roles.count(m.member_id)) return true;
  }
  return false;
}

Snapshot::Fallen Snapshot::FallenDelegations() const {
  // Start from what the administrator granted, and grow what stands until it
  // stops changing.
  std::vector<bool> m_ok(records_->memberships.size()), g_ok(records_->grants.size()),
      s_ok(records_->system_privileges.size());
  for (size_t i = 0; i < records_->memberships.size(); ++i) m_ok[i] = records_->memberships[i].granted_by.empty();
  for (size_t i = 0; i < records_->grants.size(); ++i) g_ok[i] = records_->grants[i].granted_by.empty();
  for (size_t i = 0; i < records_->system_privileges.size(); ++i) {
    s_ok[i] = records_->system_privileges[i].granted_by.empty();
  }

  // A user's roles through standing memberships only.
  auto roles_of = [&](const std::string& user_id) {
    std::set<std::string> roles{kPublicRoleId};
    std::deque<std::string> queue{kPublicRoleId};
    for (size_t i = 0; i < records_->memberships.size(); ++i) {
      const auto& m = records_->memberships[i];
      if (m_ok[i] && m.member_kind == PrincipalKind::kUser && m.member_id == user_id &&
          roles.insert(m.role_id).second) {
        queue.push_back(m.role_id);
      }
    }
    while (!queue.empty()) {
      const std::string current = queue.front();
      queue.pop_front();
      for (size_t i = 0; i < records_->memberships.size(); ++i) {
        const auto& m = records_->memberships[i];
        if (m_ok[i] && m.member_kind == PrincipalKind::kRole && m.member_id == current &&
            roles.insert(m.role_id).second) {
          queue.push_back(m.role_id);
        }
      }
    }
    return roles;
  };
  auto owns = [&](const std::string& user_id, const std::set<std::string>& roles,
                  const ObjectPath& path, bool schema_only) {
    const OwnerRecord* owner = FindOwner(path);
    if (!owner || (schema_only && owner->type != ObjectType::kSchema)) return false;
    if (owner->owner_kind == OwnerKind::kUser) return owner->owner_id == user_id;
    if (owner->owner_kind == OwnerKind::kRole) return roles.count(owner->owner_id) > 0;
    return false;
  };

  bool changed = true;
  while (changed) {
    changed = false;
    for (size_t i = 0; i < records_->memberships.size(); ++i) {
      if (m_ok[i]) continue;
      const auto& m = records_->memberships[i];
      if (!FindUserById(m.granted_by)) continue;
      const auto roles = roles_of(m.granted_by);
      // A tenant admin administers its tenant's roles.
      const std::string tenant = TenantOf(PrincipalKind::kRole, m.role_id);
      if (!tenant.empty()) {
        const RoleRecord* admin = TenantRole(tenant, kTenantAdminSuffix);
        if (admin && roles.count(admin->id)) {
          m_ok[i] = changed = true;
          continue;
        }
      }
      for (size_t j = 0; j < records_->memberships.size(); ++j) {
        const auto& h = records_->memberships[j];
        if (!m_ok[j] || h.role_id != m.role_id || !h.admin_option) continue;
        if ((h.member_kind == PrincipalKind::kUser && h.member_id == m.granted_by) ||
            (h.member_kind == PrincipalKind::kRole && roles.count(h.member_id))) {
          m_ok[i] = changed = true;
          break;
        }
      }
    }
    for (size_t i = 0; i < records_->grants.size(); ++i) {
      if (g_ok[i]) continue;
      const auto& g = records_->grants[i];
      if (!FindUserById(g.granted_by)) continue;
      const auto roles = roles_of(g.granted_by);
      bool stands = false;
      if (g.scope != GrantScope::kCatalog) {
        stands = owns(g.granted_by, roles, OwnedTarget(g.scope, g.target), false);
        if (!stands && g.scope == GrantScope::kObject) {
          ObjectPath schema = g.target;
          schema.object_name.clear();
          stands = owns(g.granted_by, roles, schema, true);
        }
      }
      for (size_t j = 0; !stands && j < records_->grants.size(); ++j) {
        stands = j != i && g_ok[j] && roles.count(records_->grants[j].role_id) &&
                 HolderCovers(records_->grants[j], g.scope, g.target, g.privilege, g.columns);
      }
      if (stands) g_ok[i] = changed = true;
    }
    for (size_t i = 0; i < records_->system_privileges.size(); ++i) {
      if (s_ok[i]) continue;
      const auto& r = records_->system_privileges[i];
      // An account privilege stands only as the administrator's grant.
      if (IsAccountPrivilege(r.privilege) || !FindUserById(r.granted_by)) continue;
      const auto roles = roles_of(r.granted_by);
      for (size_t j = 0; j < records_->system_privileges.size(); ++j) {
        const auto& h = records_->system_privileges[j];
        if (j != i && s_ok[j] && h.privilege == r.privilege && h.admin_option &&
            roles.count(h.role_id) && LocationWithin(h.location, r.location)) {
          s_ok[i] = changed = true;
          break;
        }
      }
    }
  }

  Fallen fallen;
  for (size_t i = 0; i < records_->memberships.size(); ++i) {
    if (!m_ok[i]) fallen.memberships.push_back(records_->memberships[i]);
  }
  for (size_t i = 0; i < records_->grants.size(); ++i) {
    if (!g_ok[i]) fallen.grant_ids.push_back(records_->grants[i].id);
  }
  for (size_t i = 0; i < records_->system_privileges.size(); ++i) {
    if (!s_ok[i]) fallen.system_privileges.push_back(records_->system_privileges[i]);
  }
  return fallen;
}

}  // namespace hardcharger::authz
