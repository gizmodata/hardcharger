# Apache Ranger: design notes

Hardcharger can take its data-access rules from Apache Ranger (`rbac_ranger_*`). The user
guide is `hardcharger-docs/src/content/docs/guides/apache-ranger.mdx`. This note covers the
decisions behind the code in `server/src/authz/ranger/`, for people changing it.

## Opt-in, and authoritative when on

- Ranger mode is on only when `rbac_ranger_url` and `rbac_ranger_service_name` are set, with
  `rbac_store_uri`. Without them, no Ranger code runs. There is no poller, no DDL lockout and
  no Ranger branch in `Snapshot`.
- When on, Ranger is the only source of data access: object and column privileges, row
  filters and masks. Native object grants, owner rights, native row and masking policies, and
  `EXEMPT … POLICIES` give nothing. Their DDL is refused (`RbacEngine::Execute`), so the two
  models never mix.
- The store keeps users, credentials, tenants, system privileges, SYSTEM ADMIN, scoped tokens
  and `catalog_access` rules.
- Tenants, `catalog_access`, scoped tokens and the guards still run before Ranger, and they
  can only narrow access.
- The administrator and SYSTEM ADMIN sessions are not held to Ranger. That is the way in when
  Ranger Admin is down or a policy is wrong.

## One seam: `Snapshot`

Every decision already goes through the immutable `Snapshot` (`model.hpp`). Ranger mode
attaches a `RangerMode` to it (evaluator, policy set, generation, record cache). The
data-access methods branch on it:

- `Check`, the `*Listed` methods and `HoldsOnCatalog`
- `ApplicableRowPolicies` and `ApplicableMasks`
- `TableFunctionPathArguments`

Callers don't change, so SQL checks, listings, `SHOW` and introspection all agree.

Ranger row filters and masks become synthetic `RowPolicyRecord`/`MaskingPolicyRecord`
objects. They are cached per policy set, so `ApplyPolicies` and the policy-function
substitution are reused unchanged.

## Fail closed, never open

- **Unusable policies:** a policy that can't be enforced (a bad SQL expression, an unknown
  mask type) is kept as an *unusable* marker. Any request on its resources is denied. It is
  never dropped.
- **Unsupported conditions:** a condition the evaluator can't evaluate never satisfies an
  allow item and always satisfies a deny item.
- **Uncertain row-filter and mask items:** these apply when they would narrow what is shown,
  and are skipped when they would widen it.
- **No policies yet:** with no policies held (no cache, no answer), store users are refused
  (`RequireFreshSnapshot`). `rbac_ranger_max_policy_age_seconds` does the same for stale
  policies.
- **Tag-based policies:** these aren't evaluated. A tag policy that only allows is left out,
  which gives less access, and a warning is logged. One that would take access away (a deny
  item, `isDenyAllElse`, a mask or a row filter) makes the client download which resources
  carry tags (`/service/tags/.../download`). Each resource carrying a tag such a policy names,
  and everything under it, is refused (`PolicySet::refused`). Ranger Admin links a tag service
  with an `EXPIRES_ON` deny policy to every new service, so with nothing tagged nothing is
  refused. Without the tag download (a 404 from an older Ranger Admin), every resource is
  refused. A 401 or 403 is an outage, like any other download.
- **Security zones:** Ranger decides a zone's resources by the zone's policies alone. Those
  aren't evaluated, so each zone resource, and everything under it, is refused. Applying the
  service's own policies there instead could allow what the zone doesn't. A zone resource the
  server can't read (an unknown resource, a gap in the hierarchy, none at all) refuses every
  resource.
- **Version changes:** the composite version (store `data_version` plus Ranger's policy, role
  and user-store versions) is what prepared statements compare. So a Ranger change makes them
  check again.

## Download, cache and audit

- **Policy client** (`client.cc`): one thread, with the same poll and backoff shape as the
  store poller. It downloads policies, roles and the user store through the plugin
  endpoints, with `lastKnown*Version` (a 304 means unchanged) and a `pluginId`, so the server
  appears under Plugin Status.
- **Disk cache:** the last set that parsed is written atomically to `rbac_ranger_cache_dir`,
  owner-only. A set that fails to parse never replaces a good one.
- **No RBAC store format change:** Ranger state lives in memory and in the cache file, so
  `kRbacFormat` is unchanged.
- **Audit sink** (`audit_sink.cc`):
  - Documents follow Ranger's `ranger_audits` schema. Solr receives `update` with a JSON
    array; Elasticsearch receives `_bulk` NDJSON.
  - Ids are a per-process random prefix plus a sequence number, so a resend is stored once.
  - Batches that aren't taken go to an owner-only JSONL spool and are replayed oldest first,
    after a restart too.
  - Non-retryable 4xx answers are dropped and counted rather than retried forever.
  - `Submit` never blocks. A full queue drops the event and counts it.
- **Audit events:** the plan checker records Ranger's decisions (`PlanChecker::TakeRangerEvents`).
  Refusals are recorded before the check throws, through the session state. Only decisions
  Ranger made are sent, not native system-privilege checks.

## Tests

- **Unit tests:** `server/unit/ranger_*_test.cc` cover the parser, the evaluator, the
  snapshot branch, the client (with a fake fetcher), the audit sink (with a fake poster), and
  the shipped service definition.
- **Integration tests:** `server/tests/test_rbac_ranger.py` runs a real server against
  `FakeRangerAdmin` and `FakeSolr`. The fake Admin serves the shipped service definition.
- **End to end:** `server/tests/test_rbac_ranger_admin.py` runs a real server against Apache
  Ranger Admin 2.8.0 and its Solr, from the test compose file's `ranger` profile (opt-in: `-m
  ranger_admin`). It registers the service definition with the shipped script, writes users,
  groups, roles, policies and tags through Ranger's REST API, and checks the decisions, the
  row filter and mask, a policy change, the audit events in Solr and in Ranger Admin's audit
  view, Plugin Status, and a tagged table's refusal.

## How this answers the spike (issue #92)

**Approach.** The spike listed three options: sync Ranger's policies into native grants (1),
evaluate Ranger's policy cache at query time (2), and audit export (3). This is option 2,
in C++ inside the server (no JVM plugin), plus option 3 for Solr and Elasticsearch.

Option 1 can't translate Ranger exactly, and the spike requires anything untranslatable to
be refused. Deny items and their exceptions, override priority, `isDenyAllElse`, excludes,
wildcards over names that don't exist yet, `{USER}`, and groups from Ranger's user sync have
no exact equivalent in grants. Most real policy sets would be refused. Evaluating Ranger's
semantics directly keeps them exact, and it still runs inside Hardcharger's plan check. So
tenants, `catalog_access`, scoped tokens and the guards keep narrowing what Ranger allows,
and decisions are audited with the existing tooling.

**Mapping.** Each Ranger construct and what Hardcharger does with it:

| Ranger | Hardcharger |
| --- | --- |
| Service of type `hardcharger` | one server's (or cluster's) data access, `rbac_ranger_service_name` |
| `catalog` > `schema` > `table` > `column` | attached database, schema (nested: dotted), table or view, column |
| `sequence`, `table_function` | sequence, table function |
| `*`, `?`, exclude | evaluated as Ranger does, folding case |
| Access types | Hardcharger privileges, 1:1; `all` is every one but `execute` |
| Allow and deny items, their exceptions | evaluated as Ranger does |
| Override priority, `isDenyAllElse` | evaluated as Ranger does |
| Users | the Hardcharger user name |
| Groups | groups from the sign-in token or SSO identity, plus Ranger's user store |
| Roles | Ranger roles (nested), optionally Hardcharger roles of the same name |
| `{USER}`, `{OWNER}` | the user asking, the object's owner |
| Validity schedules | evaluated; recurring ones never allow and always deny |
| Policy and item conditions | not evaluated: never allow, always deny |
| Row-filter policies | row policies on the table, through the same rewrite as native ones |
| Masking policies | masks on the column, with the service definition's transformers |
| A bad filter or mask expression, an unknown mask type, resource or policy type | **refused**: its resources are refused |
| Tag-based policies that only allow | ignored, with a warning (less access) |
| Tag-based policies that deny, mask or filter | **refused**: each resource carrying a tag they name |
| Security zones | **refused**: each zone resource and what is under it |
| Policy deltas | not used: whole policy sets are downloaded |
| Audit | Solr `update` or Elasticsearch `_bulk`, with spooling |

**The spike's other questions:**

- **Users and groups:** Ranger is asked about the Hardcharger user name, so the identity
  source that signs users in (OIDC, SSO, and Kerberos once #91 lands) must produce the names
  Ranger's user sync knows.
- **Ranger unreachable:** the last downloaded policies stay in force, cached on disk
  across restarts. `hardcharger_ranger_policy_age_seconds` is the alert signal, and
  `rbac_ranger_max_policy_age_seconds` refuses store users past a limit. It never fails
  open.
- **Conflicts with native rules:** none. While Ranger decides, it owns all data access, and
  native object grants and policy DDL are refused.

## Not in v1

- Evaluating tag-based policies, with Atlas tag mappings (refused or ignored, as above)
- Evaluating security zones (refused, as above)
- Policy deltas
- Kerberos/SPNEGO authentication to Ranger Admin
- System privileges in Ranger
- User provisioning from Ranger

## Settled decisions

- `GRANT EXECUTE ON TABLE FUNCTION … WITH PATH ARGUMENTS` is still accepted in Ranger mode
  (the only object GRANT that is), because it declares which arguments are file paths. Ranger
  still decides who may run the function.
- Native owner rules that aren't data access stay native:
  - creating a trigger needs ownership of its table
  - a trigger's owner can drop it
  - `ALTER … OWNER` keeps its limits

  Ownership still feeds Ranger's `{OWNER}` macro, but it grants no data access by itself.
