// What Apache Ranger's policies decide for one request: the evaluator over a PolicySet.
//
// It follows Ranger's default policy engine, as Ranger's own plugins (Hive, Trino) apply it:
//   - A policy matches a request when its resources match the request's resource at the same
//     level ("lake.sales.orders" against catalog=lake, schema=sales, table=orders), or when the
//     levels below the request that the policy names are all "*" (catalog=lake, schema=*,
//     table=* covers a request on catalog lake). A policy that stops above the request (only
//     catalog=lake) does not cover a table in it: write table=* for that, as in Ranger.
//   - Listings (kAnyAccess) also match a policy above or below the request: a schema is
//     listed when any table in it is allowed, as Ranger's "_any" access does.
//   - Override-priority policies decide before normal ones. Within a priority, a deny (not
//     excepted) wins over an allow (not excepted); a policy with isDenyAllElse denies what
//     it does not allow on its resources.
//   - Nothing allows: denied. Ranger is the authority; the native grants are not asked.
//   - A policy that cannot be enforced as written (Policy::unusable) denies every access to
//     the resources it names. Conditions and schedules this service does not evaluate never
//     allow, and always deny.
//
// Like the PolicySet, nothing here depends on DuckDB or Arrow.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "authz/model.hpp"
#include "authz/ranger/policy_set.hpp"
#include "authz/types.hpp"

namespace hardcharger::authz::ranger {

// Listing access: is anything at all allowed on (or under) the resource?
inline constexpr const char* kAnyAccess = "_any";

// Who asks, in Ranger's terms. A view owned by a native role reads as that role: no user,
// the role's name as a Ranger role.
struct Subject {
  std::string user;
  std::set<std::string> groups;
  std::set<std::string> roles;
};

// A resource path, from the top of its hierarchy down: {{"catalog","lake"}, {"schema","sales"},
// {"table","orders"}}. Values as the request names them (matching folds case).
struct Resource {
  std::vector<std::pair<std::string, std::string>> parts;
  std::string ToString() const;  // catalog=lake, schema=sales, table=orders
};

struct Decision {
  bool allowed = false;
  int64_t policy_id = -1;  // the deciding policy; -1: none decided (default deny)
  int64_t policy_version = 0;
  std::string reason;
};

// A native request in Ranger's terms: the resource the privilege is checked on, and the
// access type (the privilege's name, lower case, '_' for ' ').
struct MappedRequest {
  Resource resource;
  std::string access_type;
};

// The access type of a Hardcharger privilege: SELECT -> select, CREATE TABLE -> create_table.
std::string AccessTypeOf(Privilege privilege);

// Where a privilege on `object` (of `type`) is checked in the service definition:
//   select, insert, update, delete, maintain, alter_table/view, drop_table/view: the table;
//   create_table/view/macro/type/trigger/sequence, drop_macro/type/trigger: its schema;
//   create_schema: the parent schema (the catalog for a top-level schema);
//   drop_schema: the schema itself; usage and drop_sequence: the sequence (or its schema);
//   execute: the table function. A schema is its dotted path (SchemaPathText).
MappedRequest MapRequest(const ObjectPath& object, ObjectType type, Privilege privilege);

class Evaluator {
 public:
  // `set` may be null: Ranger mode without policies yet (Ranger Admin unreachable and no
  // cache). Every request is then denied.
  explicit Evaluator(std::shared_ptr<const PolicySet> set) : set_(std::move(set)) {}

  const PolicySet* set() const { return set_.get(); }

  // The subject for a user: its identity provider groups plus the groups Ranger's user store
  // gives it, and the Ranger roles those make it hold, plus `extra_roles` (native role names,
  // when rbac_ranger_native_roles_as_ranger_roles).
  Subject SubjectFor(const std::string& user, const std::vector<std::string>& idp_groups,
                     const std::set<std::string>& extra_roles) const;

  // May `subject` have `access_type` (or kAnyAccess) on `resource`? `owner`: the resource's
  // owner, for {OWNER}; `now_ms`: for validity schedules.
  Decision Access(const Resource& resource, const std::string& access_type, const Subject& subject,
                  const std::string& owner, int64_t now_ms) const;

  // What a table shows the subject: the row filter, and each column's mask. As in Ranger, the
  // first item that covers the subject decides, in order: override-priority policies, then
  // normal ones, in download order, then the policy's items in order. An empty filter, or
  // MASK_NONE, is "unfiltered" / "unmasked" and ends the search too. An item or policy with
  // conditions or a schedule this service cannot evaluate still applies when it narrows what
  // is shown (a filter, a mask), and is passed over when it would widen it.
  //   nullopt: no policy decides (no filter, no mask).
  //   a result whose policy is unusable: refuse to read it (the caller fails closed).
  struct Shown {
    const Policy* policy = nullptr;
    size_t item = 0;          // index into policy->row_filters / policy->masks
    bool unusable = false;    // the policy cannot be enforced
    std::string expression;   // the filter, or the mask body over kMaskParameter ("NULL" for MASK_NULL)
    bool none = false;        // an empty filter, MASK_NONE: shown as it is
  };
  std::optional<Shown> RowFilter(const Resource& table, const Subject& subject, const std::string& owner,
                                 int64_t now_ms) const;
  std::optional<Shown> Mask(const Resource& column, const Subject& subject, const std::string& owner,
                            int64_t now_ms) const;
  // The columns of `table` that mask policies name by value (not by a wildcard): what can be
  // listed without knowing the table's columns.
  std::vector<std::string> NamedMaskColumns(const Resource& table, const std::string& user) const;

  // The policies that name the subject (any item, any type, in its users, groups or roles),
  // with their versions, plus every policy that cannot be enforced: when this changes between
  // two sets, the subject may have lost access (a running statement is then stopped).
  std::string Fingerprint(const Subject& subject) const;

 private:
  std::shared_ptr<const PolicySet> set_;
};

// Ranger's match of one policy resource set against a request resource.
enum class MatchScope {
  kNone,
  kSelf,                    // the same resource
  kSelfAndAllDescendants,   // the same, and everything below it ("*" on the levels below)
  kDescendant,              // the request is below what the policy names
  kAncestor,                // the request is above what the policy names (some of it)
};
MatchScope Match(const ResourceSet& policy, const Resource& request, const std::string& user);

// Text for listings (hardcharger_policies(), SHOW POLICIES).
//   PolicyLabel: "ranger:12 emea rows".
//   ResourceValues: one resource's values, "a,b" ("NOT a,b" when excluded); nullopt when the
//     set does not name it.
//   ResourceText: "catalog=lake, schema=sales, table=orders" in hierarchy order.
//   ItemText: who an item names and what it applies, "groups analysts; users bob: region = 'EU'".
//   ShownText: what a row filter or mask item applies: its filter ("(no filter)" when empty),
//     or its mask type and expression.
std::string PolicyLabel(const Policy& policy);
std::optional<std::string> ResourceValues(const ResourceSet& resources, const std::string& name);
std::string ResourceText(const ResourceSet& resources);
std::string ItemText(const PolicyItem& item, const std::string& what);
std::string ShownText(const PolicyItem& item, bool mask);

}  // namespace hardcharger::authz::ranger
