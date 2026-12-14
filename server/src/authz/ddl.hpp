// Parser for Hardcharger's access-control statements (CREATE USER / ROLE, GRANT,
// REVOKE, SHOW GRANTS, ...). DuckDB has no grammar for these, so Hardcharger reads
// them itself and they never reach the engine. One statement per call: any text
// after it other than a single trailing semicolon is an error, so a second
// statement can never ride along unparsed.

#pragma once

#include <arrow/result.h>

#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "authz/types.hpp"

namespace hardcharger::authz {

// A name as written: `a`, `a.b`, `"a"."b".c`, ... (parts already unquoted).
struct QualifiedName {
  std::vector<std::string> parts;
  std::string ToString() const;
};

enum class GranteeKind { kUnspecified, kUser, kRole };

struct Grantee {
  GranteeKind kind = GranteeKind::kUnspecified;
  std::string name;
};

struct PrivilegeItem {
  Privilege privilege;
  // SELECT (a, b) — column-level; empty means every column.
  std::vector<std::string> columns;
};

struct CreateUserCommand {
  std::string name;
  std::optional<std::string> password;  // nullopt: token-only user
  bool if_not_exists = false;
  // WITH PASSWORD '...' EXPIRE: the user must change it at its first sign-in (always so for
  // a password a delegate sets).
  bool expire = false;
};

struct AlterUserCommand {
  enum class Action {
    kSetPassword,
    kClearPassword,
    kEnable,
    kDisable,
    kLinkIdentity,    // SET IDENTITY PROVIDER: records, or replaces, the user's SSO identity
    kUnlinkIdentity,  // UNSET IDENTITY PROVIDER: clears it
    kSetAttribute,
    kUnsetAttribute,
    kExpirePassword  // ALTER USER name PASSWORD EXPIRE: the current password must be changed
  };
  std::string name;  // empty with `current_user`
  Action action;
  std::string password;   // kSetPassword
  std::string issuer, subject;  // kLinkIdentity
  std::string attribute;  // kSetAttribute / kUnsetAttribute
  std::string value;      // kSetAttribute
  // ALTER USER CURRENT_USER ...: the session's own user.
  bool current_user = false;
  // kSetPassword ... EXPIRE: the user must change it before anything else.
  bool expire = false;
  // kSetPassword ... REPLACE 'current': a user changing its own password gives the one it has.
  std::optional<std::string> current_password;
};

struct DropUserCommand {
  std::string name;
  bool if_exists = false;
};

struct CreateRoleCommand {
  std::string name;
  bool if_not_exists = false;
};

struct DropRoleCommand {
  std::string name;
  bool if_exists = false;
};

// GRANT role, ... TO grantee, ...   /   REVOKE role, ... FROM grantee, ...
struct RoleMembershipCommand {
  bool grant = true;
  std::vector<std::string> roles;
  std::vector<Grantee> grantees;
  bool with_admin_option = false;  // GRANT ... WITH ADMIN OPTION
};

// GRANT priv, ... ON [TABLE|VIEW] obj | SCHEMA s | CATALOG c TO role, ...
// GRANT EXECUTE ON TABLE FUNCTION name [(PATH ARGUMENT n[, n ...] | PATH PARAMETER name[, ...] [, ...])]
//   TO role, ...
struct ObjectPrivilegeCommand {
  bool grant = true;
  std::vector<PrivilegeItem> privileges;
  GrantScope scope = GrantScope::kObject;
  QualifiedName target;
  bool sequence = false;        // ON SEQUENCE name
  bool table_function = false;  // ON TABLE FUNCTION name
  std::vector<PathArgument> path_arguments;  // ON TABLE FUNCTION: the arguments that name files
  std::vector<Grantee> grantees;
  bool with_grant_option = false;
  bool cascade = true;  // REVOKE ... [CASCADE | RESTRICT]
};

// GRANT sys_priv, ... [ON LOCATION '<path or URL>'] TO role, ... [WITH ADMIN OPTION]
// REVOKE [ADMIN OPTION FOR] sys_priv, ... [ON LOCATION '...'] FROM role, ... [CASCADE | RESTRICT]
struct SystemPrivilegeCommand {
  bool grant = true;
  std::vector<SystemPrivilege> privileges;
  std::vector<Grantee> grantees;
  bool with_admin_option = false;  // REVOKE: only the admin option
  bool cascade = true;
  // ON LOCATION '<path or URL>' (storage privileges only), as written; empty: everywhere.
  std::optional<std::string> location;
};

// GRANT SYSTEM ADMIN TO [USER | ROLE] name, ...   /   REVOKE SYSTEM ADMIN FROM name, ...
// The capability to act as the administrator in a session that says SET ROLE SYSTEM ADMIN.
// Two words, like the system privileges, so it is no role's name: a store an earlier
// version made may hold a role called sysadmin, which stays the ordinary role it was. It
// is granted on its own, with no ON clause and no option: only the administrator, or a
// user acting as System Admin, grants and revokes it.
struct SystemAdminCommand {
  bool grant = true;
  std::vector<Grantee> grantees;
};

// CREATE [OR REPLACE] ROW POLICY name ON table [AS PERMISSIVE | RESTRICTIVE]
//   [TO role, ...] USING (predicate)
struct CreateRowPolicyCommand {
  std::string name;
  bool or_replace = false;
  QualifiedName table;
  bool permissive = true;
  std::vector<std::string> roles;  // empty: every role
  std::string predicate;           // the SQL between the parentheses, as written
};

// DROP ROW POLICY [IF EXISTS] name ON table
struct DropRowPolicyCommand {
  std::string name;
  QualifiedName table;
  bool if_exists = false;
};

// CREATE [OR REPLACE] MASKING POLICY name AS (parameter type) RETURNS type -> body
struct CreateMaskingPolicyCommand {
  std::string name;
  bool or_replace = false;
  std::string parameter;
  std::string parameter_type;  // as written
  std::string return_type;     // as written
  std::string body;            // as written
};

// DROP MASKING POLICY [IF EXISTS] name
struct DropMaskingPolicyCommand {
  std::string name;
  bool if_exists = false;
};

// ALTER TABLE t MODIFY [COLUMN] c SET MASKING POLICY p [EXEMPT ROLE r, ...]
// ALTER TABLE t MODIFY [COLUMN] c UNSET MASKING POLICY
struct SetColumnMaskCommand {
  QualifiedName table;
  std::string column;
  std::optional<std::string> policy;  // nullopt: UNSET
  std::vector<std::string> exempt_roles;
};

// CREATE TENANT [IF NOT EXISTS] name / DROP TENANT [IF EXISTS] name
struct TenantCommand {
  bool create = true;
  std::string name;
  bool if_exists = false;  // IF NOT EXISTS for CREATE
};

// ALTER CATALOG c SET TENANT t | UNSET TENANT
struct CatalogTenantCommand {
  std::string catalog;
  std::optional<std::string> tenant;  // nullopt: UNSET
};

// ALTER TENANT t SET DEFAULT CATALOG c | UNSET DEFAULT CATALOG
struct TenantDefaultCatalogCommand {
  std::string tenant;
  std::string catalog;  // empty: UNSET
};

// SHOW ROW POLICIES [ON table] | SHOW MASKING POLICIES
struct ShowPoliciesCommand {
  bool masking = false;
  std::optional<QualifiedName> table;
};

// SHOW TENANTS
struct ShowTenantsCommand {};

// CREATE SCOPED TOKEN name [FOR USER user] ALLOW SELECT[, INSERT, UPDATE, DELETE]
//   [ON CATALOG c[, ...]] [VALID FOR '8 hours']
// DROP SCOPED TOKEN name [FOR USER user]
// SHOW SCOPED TOKENS
struct ScopedTokenCommand {
  enum class Kind { kCreate, kDrop, kShow };
  Kind kind = Kind::kShow;
  std::string name;
  std::optional<std::string> for_user;
  std::vector<Privilege> privileges;
  std::vector<std::string> catalogs;
  std::optional<std::string> valid_for;
};

// CREATE GROUP MAPPING 'group' [ISSUER 'issuer'] TO ROLE role
// DROP GROUP MAPPING 'group' [ISSUER 'issuer'] [TO ROLE role]
// SHOW GROUP MAPPINGS
struct GroupMappingCommand {
  enum class Kind { kCreate, kDrop, kShow };
  Kind kind = Kind::kShow;
  std::string group;
  std::string issuer;
  std::optional<std::string> role;
};

// SET ROLE role | SET ROLE ALL | SET ROLE NONE | RESET ROLE
// (no role: act with all of the user's roles again)
// SET ROLE SYSTEM ADMIN: act as the administrator, until one of the above.
struct SetRoleCommand {
  std::optional<std::string> role;
  bool system_admin = false;
};

// ALTER TABLE | VIEW obj OWNER TO principal
struct AlterOwnerCommand {
  bool is_view = false;
  QualifiedName target;
  Grantee new_owner;
};

// SHOW NAME HOLDERS: the names of catalogs each server holds its own copy of that servers
// sharing the store hold (RbacEngine::ReconcileHeldNames), and this server's conflicts.
// RELEASE NAME TABLE | VIEW | SCHEMA catalog.schema[.name] (the administrator): forget the
// name's records (owner, grants, policies) and its holders on every server, so its next
// creator owns it.
struct NameHoldersCommand {
  bool release = false;
  enum class Kind { kTable, kView, kSchema };
  Kind kind = Kind::kTable;
  QualifiedName target;
};

// SHOW GRANTS [FOR | TO] [USER | ROLE] name ; bare SHOW GRANTS = the caller.
struct ShowGrantsCommand {
  std::optional<Grantee> principal;
};

using RbacCommand =
    std::variant<CreateUserCommand, AlterUserCommand, DropUserCommand, CreateRoleCommand,
                 DropRoleCommand, RoleMembershipCommand, ObjectPrivilegeCommand,
                 SystemPrivilegeCommand, SystemAdminCommand, AlterOwnerCommand, ShowGrantsCommand,
                 CreateRowPolicyCommand, DropRowPolicyCommand, CreateMaskingPolicyCommand,
                 DropMaskingPolicyCommand, SetColumnMaskCommand, ShowPoliciesCommand, TenantCommand,
                 CatalogTenantCommand, TenantDefaultCatalogCommand, ShowTenantsCommand,
                 SetRoleCommand, GroupMappingCommand, ScopedTokenCommand, NameHoldersCommand>;

// True when `sql` begins like an access-control statement (GRANT, REVOKE,
// CREATE/ALTER/DROP USER or ROLE, ALTER TABLE|VIEW ... OWNER TO, SHOW GRANTS).
// Cheap; comments and whitespace before the first keyword are skipped. A true
// result means the statement is Hardcharger's to parse (and reject if malformed);
// it is never forwarded to DuckDB.
bool LooksLikeRbacStatement(const std::string& sql);

// Parse one access-control statement. Errors are user-facing.
arrow::Result<RbacCommand> ParseRbacStatement(const std::string& sql);

// The SQL statement kind for logs and audit ("GRANT", "CREATE ROLE", ...).
std::string CommandKind(const RbacCommand& command);

// The account privilege a non-administrator needs for the statement (CREATE USER for
// CREATE USER, ...), or nullopt for a statement no account privilege covers.
std::optional<SystemPrivilege> AccountPrivilegeOf(const RbacCommand& command);

}  // namespace hardcharger::authz
