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

## Not in v1

- Tag-based policies and Atlas (the server warns)
- Security zones (the server warns)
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
