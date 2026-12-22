# Changelog

All notable changes to the Hardcharger server are documented here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project uses
[Semantic Versioning](https://semver.org/spec/v2.0.0.html). The Python package keeps its
own changelog in `python/CHANGELOG.md`.

## [Unreleased]

## [2.15.2] - 2026-12-21

### Changed

- Access control follows an object more closely when it is dropped, replaced or renamed while
  other transactions are open. A statement may be refused with a message that says to run it
  again in a new transaction. After a DuckLake table is dropped, renamed or replaced
  (`CREATE OR REPLACE TABLE` included), only an administrator reads the older versions of
  its name (`AT (VERSION => ...)`); tables that were never replaced are read at any version
  as before. See "Object lifetimes and access-control records" in the README.

### Fixed

- **Access control on PostgreSQL:** on a server alone on its access-control store, a table,
  view or schema dropped by a user who isn't its owner (with the `DROP` privilege) no longer
  leaves its name blocked for everyone but that owner. A name 2.15 left blocked is free
  once an administrator makes the object again; the new object has none of the old owner,
  grants, row policies or masks. A name recorded before 2.15 still needs an administrator's
  `RELEASE NAME` (or `DROP ... IF EXISTS`). With other servers on the store, or a
  stopped one whose database file has the name, the records are kept as before.
  `SHOW NAME HOLDERS` also lists owned names that no server has, and the refusal mentions
  other servers only when one may have the name.
  [#154](https://github.com/gizmodata/hardcharger/issues/154)
- **Access control in a cluster:** when two nodes attached a catalog of the same name at the
  same moment, one of them could go on refusing users in it, whatever they were granted,
  until its next `ATTACH` or restart.
- The **Cluster** page waits for a status query in flight before it closes its session
  on Refresh or after writing the TPC-H sample. Before, it closed the session under
  the running query, and the browser logged the cut-off response as an error
  ("Connection terminated unexpectedly" in WebKit).
- **Server Configuration** no longer offers an editor tab's session after the server
  has ended it (idle timeout or restart). It now says that the session ended and
  that the tab opens a new one at its next run, shows the workspace session until
  then, and offers the tab's new session once it exists. Before, the page selected
  the ended session and showed the engine's "Session … not found" error.
- The admin pages' own session now recovers after the server ends it for being
  idle. A Server Configuration page left open past the idle timeout showed
  "no such session" on Refresh, and the replacement session lacked the page's
  queue bypass. The workspace session row now names the sign-in session's current
  ID, not the one from sign-in.

## [2.15.1] - 2026-12-15

### Added

- **Hardcharger Desktop for Linux (Preview)** includes DEB and AppImage downloads
  for x86-64-v3 and Arm64, signed in-app updates, a dashboard that stays accessible
  without a system tray, and administrator-managed certificate trust for local TLS.
  Packaging tests open the SQL workspace and check zoom shortcuts in both windows.
  See the [Linux installation guide](https://github.com/gizmodata/hardcharger/blob/v2.15.1/docs/desktop-app.md#install-on-linux).
  [#82](https://github.com/gizmodata/hardcharger/issues/82)
- The [`duckdb` configuration section](https://github.com/gizmodata/hardcharger/blob/v2.15.1/README.md#duckdb-startup-settings) applies
  built-in DuckDB settings such as `threads` at startup. It also accepts
  `HARDCHARGER_DUCKDB_<SETTING>` and repeated `--duckdb setting=value` flags.
  Desktop and Helm expose the same settings. A local cluster divides the thread
  and memory budgets among its nodes. Startup settings exclude HTTP proxy URLs
  and credentials to keep them out of public configuration and logs.
  [#113](https://github.com/gizmodata/hardcharger/issues/113)
- The [Kubernetes quickstart](https://github.com/gizmodata/hardcharger/blob/v2.15.1/docs/kubernetes-in-five-minutes.md) installs
  PostgreSQL and MinIO with the Helm chart and opens a shared DuckLake on
  every node. Enable it with `quickstart.enabled=true` for a disposable demo.
  [#117](https://github.com/gizmodata/hardcharger/issues/117)
- [`EXPLAIN DISTRIBUTED`](https://github.com/gizmodata/hardcharger/blob/v2.15.1/docs/distributed.md#reading-explain-distributed)
  shows files or row groups per node for each split scan and reports worker
  statement slots separately from recovery slots. Unrestricted administrators
  also see each node's shared DuckDB thread count.
  [#137](https://github.com/gizmodata/hardcharger/issues/137)
- The [local cluster diagnostic](https://github.com/gizmodata/hardcharger/blob/v2.15.1/bench/cluster-progress.md) records worker CPU,
  memory, fragment progress and admission waits during paired queries.
- A three-node regression checks that cancelling a blocked result stream
  releases worker slots and lets a queued query on another coordinator
  finish while the first client still holds its response open.
  [#134](https://github.com/gizmodata/hardcharger/issues/134)
- An opt-in [scan memory profile](https://github.com/gizmodata/hardcharger/blob/v2.15.1/bench/cluster-progress.md#profiling-repeated-scans)
  compares worker RSS with DuckDB memory and external file cache usage during
  repeated scans and after cache eviction.
  [#123](https://github.com/gizmodata/hardcharger/issues/123)
- Distributed statements waiting for worker slots, memory or an earlier request
  report the blocked node in query progress, SQL Monitor and the interactive
  client. Previously a statement could wait indefinitely for workers. The new
  default is 300 seconds across all nodes and retries. Set
  `cluster_distribution_admission_timeout` at startup or change
  `hardcharger.distribution_admission_timeout` per session or globally.
  Zero removes that limit. [#135](https://github.com/gizmodata/hardcharger/issues/135)
- The interactive client and SQL Monitor identify which side won an automatic
  race. A worker wait on the cluster side leaves the statement running while
  the local query makes progress. A regression test checks that a local win
  releases reservations and clears the worker queue before the client fetches
  its result. [#135](https://github.com/gizmodata/hardcharger/issues/135)
- A [fragment progress benchmark](https://github.com/gizmodata/hardcharger/blob/v2.15.1/server/tests/bench_fragment_progress.py)
  measures coordinator CPU while workers report unchanged progress and
  verifies the next worker completion and cancellation. [#134](https://github.com/gizmodata/hardcharger/issues/134)
- A regression test checks that ten concurrent ClickBench-style Parquet
  aggregations wait for two statement slots and return the expected answers
  under a shared 256 MiB DuckDB memory limit. [#74](https://github.com/gizmodata/hardcharger/issues/74)

- **Apache Ranger can decide data access (opt-in).** Chris Harrison contributed
  the [Ranger integration](https://github.com/gizmodata/hardcharger/pull/110).
  Set `rbac_ranger_url`, `rbac_ranger_service_name` and `rbac_store_uri` to download
  policies from a `hardcharger` service in Ranger Admin. The server enforces those
  policies when it checks each query plan.
  - Use HTTP or HTTPS base URLs for Ranger Admin and its audit store. Paths are supported.
    Supply credentials through the separate authentication settings and omit query strings
    and fragments from both URLs.
  - **Access policies** decide object and column privileges, with allow and deny items and
    their exceptions, override priority, validity schedules, groups, Ranger roles, `{USER}` and
    `{OWNER}`. Access is denied when no policy decides.
  - **Row-filter and masking policies** filter rows and mask columns. The mask types' SQL comes
    from the service definition Ranger Admin serves with the policies.
  - **Fail closed:** a policy that can't be enforced, such as a bad expression or an unknown
    mask type, blocks access to everything it names. Security zones aren't evaluated, so
    their resources are refused. Tag-based policies aren't evaluated either. One that only
    allows is ignored. One that denies, masks or filters refuses the resources carrying a tag
    it names, so Ranger's default `EXPIRES_ON` policy refuses nothing until something is
    tagged.
  - **What stays in the store:** users, credentials, tenants, system privileges and SYSTEM
    ADMIN. Object `GRANT`/`REVOKE` and row and masking policy DDL are refused while Ranger
    decides.
  - **Ranger Admin unavailable:** policies are polled every `rbac_ranger_poll_interval_ms` and
    can be cached on disk (`rbac_ranger_cache_dir`), so a restart while Ranger Admin is down
    still enforces them. `rbac_ranger_max_policy_age_seconds` refuses store users once the
    policies are older than that limit.
  - **No JVM:** the evaluator is built into the server.
  - **Setting it up:** `server/scripts/ranger-register-servicedef.py` registers the service
    definition (`server/src/authz/ranger/servicedef-hardcharger.json`) and creates the service.
  - **Default:** without these options the server's own grants decide everything, as before.
- **Audit to Ranger.** With `rbac_ranger_audit_url`, each decision Ranger made goes to Ranger's
  audit store, Solr or Elasticsearch (`rbac_ranger_audit_type`), where Ranger Admin's Audit tab
  shows it with the deciding policy.
  - Events are batched and never hold up a statement.
  - While the store is down, events wait in an owner-only spool (`rbac_ranger_audit_spool_dir`)
    and are sent after a restart too. Each event has a unique id, so a resend is stored once.
  - The native audit log is kept either way.
- **Metrics:**
  - `hardcharger_ranger_policies_held`
  - `hardcharger_ranger_policy_age_seconds`
  - `hardcharger_ranger_policy_version`
  - `hardcharger_ranger_audit_events_total{result}`
  - `hardcharger_ranger_audit_post_failures_total`
  - `hardcharger_ranger_audit_queued`
  - `hardcharger_ranger_audit_spool_bytes`
- **HTTP client:** custom headers, client certificates (mutual TLS), a custom CA bundle,
  conditional requests (`304 Not Modified`), millisecond timeouts and POST with a body. The Ranger
  client and the audit sink use them.

### Changed

- Hardcharger Engine v2.0.6 keeps the DuckDB v2.0.1 extension ABI. It includes
  [Lorenzo Mangani’s fix for remote appends](https://github.com/gizmodata/hardcharger-engine/pull/24).
  An appender now passes in-memory rows to the remote catalog’s insert path
  without converting those rows to SQL.
- When combining exported aggregate states, use the same function name and
  input types on both sides, including aliases such as `arg_max` and `max_by`. For indexed
  and nested columns, `UPDATE ... FROM` checks `NOT NULL` and `CHECK` on every
  source match. The optimizer preserves the placement of expressions wrapped
  by compressed materialization.
- In automatic distribution mode, scans estimated to read more than one
  billion rows before filtering now skip the race between one node and the
  cluster. The previous threshold was two billion. Set
  `hardcharger.race_max_rows` to override it, or use `0` to disable the upper bound.
- Distributed scans, top-N queries and partial aggregates can run alongside
  other work even on a final attempt or with `hardcharger.stage_retries = 0`.
  Under pressure, each eligible gather reader keeps one spare slot on its
  last attempt instead of reserving a fallback slot for every worker.
  When full recovery would exceed 64 simultaneous parts per statement on
  one node, a read can still run without spares if only its base work fits.
  [#136](https://github.com/gizmodata/hardcharger/issues/136)
- For correlated aggregates over Parquet such as TPC-H Q17, the distributed
  planner can skip a redundant scan when both sides read the same unfiltered
  integer column. Workers filter the facts before exchanging rows.
- The [distributed query guide](https://github.com/gizmodata/hardcharger/blob/v2.15.1/docs/distributed.md#checking-worker-capacity)
  explains how to check live thread and memory budgets, interpret worker
  slots and distinguish worker waits from the local statement queue.
- PostgreSQL 17 Alpine and 18 integration test containers use pinned
  multi-architecture image digests. [#131](https://github.com/gizmodata/hardcharger/issues/131)
- CI checks the Engine SDK checksum manifest against the digest pinned
  alongside the engine source before installing a release archive.
  [#130](https://github.com/gizmodata/hardcharger/issues/130)
- Multi-node Helm installations route clients to pod 0 so sessions survive
  source IP changes behind a proxy. Reconnect after upgrading. The headless
  Service still includes all nodes. [#132](https://github.com/gizmodata/hardcharger/issues/132)
- Statements with collated text in either input of `EXCEPT`, `INTERSECT` or
  `UNION` stay on one node. A distributed query could previously lose the
  right input's collation and return incorrect rows.

- With direct exchange, workers can compute `EXCEPT` on matching partitions of two `SELECT DISTINCT`
  inputs. For queries such as TPC-DS Q87, the coordinator can then gather
  one partial count per worker.
  [#126](https://github.com/gizmodata/hardcharger/issues/126)

- Distributed DuckLake and Parquet scans with more than 1,024 distinct files use compact filename
  ranges when their byte balance is close to the greedy file assignment.
  This avoids evaluating long lists of filenames before opening each file.
  Worker retries preserve SQL-like text in quoted paths and comments.
  [#137](https://github.com/gizmodata/hardcharger/issues/137)
- Distributed DuckLake planning batches the catalog lookups for grouping
  and join columns and reuses identical file and delete listings within
  the same plan and snapshot. Each column still has its own distinct count.
- When only one source in a join can use matching ranges, the planner
  skips the Parquet footer or DuckLake catalog lookup for those ranges.
  Join columns that need the same Parquet files share one footer sample.
  `EXPLAIN DISTRIBUTED` shows how many columns shared each sample.
- When planning waits for distinct counts, workers can sketch up to four
  columns in one scan of the same Parquet files. Each column keeps its own
  cached estimate and excludes its own NULLs.
- Startup checks ownership and name holders through PostgreSQL's object
  indexes while registering large catalogs. The [first-start benchmark](https://github.com/gizmodata/hardcharger/blob/v2.15.1/server/tests/bench_rbac_startup.py)
  measures startup and scan counts at 30,000 and one million names.
  [#124](https://github.com/gizmodata/hardcharger/issues/124)
- Access-control updates take the shared version row only after writing the
  changes and their journal entry. Other replicas can commit while a large
  catalog is being registered. A writer that loses a race rechecks permissions
  against the new version. Revoking a scoped token removes children created
  concurrently, and a pending request to mint a child stops if its parent
  was revoked. [#125](https://github.com/gizmodata/hardcharger/issues/125)
- The release workflow assigns ThreadSanitizer test files consistently and
  runs the Windows serial and parallel suites on separate standard runners
  against the same binaries. Each Windows test job creates its own PostgreSQL
  database for access-control tests. Both suites must pass before signing.
  [#118](https://github.com/gizmodata/hardcharger/issues/118)
- Cancelling a distributed attempt also cancels the statements on its
  reserved worker sessions. Chargewire retries the interrupt if cancellation
  arrives before DuckDB starts executing. Worker capacity remains charged
  until the session releases it. [#134](https://github.com/gizmodata/hardcharger/issues/134)

### Fixed

- Linux CI lets Docker assign loopback ports for the two PostgreSQL test
  databases and the S3 gateway, so a busy port no longer blocks the server tests.
- Reconsider expensive single-node plans for grouped semi joins when a
  DuckLake filter exceeds the planning budget and distinct-count estimates
  disagree sharply with the optimizer. Recheck only the affected inputs,
  retaining measured filter counts through projections and the larger
  estimate for memory use. If a stage cannot be written as SQL, the
  planner can still compare plans that avoid it. After a worker loss, a
  retry also rechecks the cost on the remaining nodes while keeping the
  original lake snapshot. Explicit NDV settings are unchanged.
- `EXPLAIN DISTRIBUTED` now follows the execution decision for queries too
  large to race, including when the planner keeps the query on one node.
- Local clusters give each node a separate spill directory below an explicit
  `duckdb.temp_directory`. Startup errors retain file names and port numbers
  that contain digits used in DuckDB settings. [#113](https://github.com/gizmodata/hardcharger/issues/113)
- The Helm chart renders whole numbers in `server.duckdb` and `server.extraEnv`
  as decimal integers so large byte limits pass startup validation. Quickstart
  stops with recovery instructions if an earlier installation left data
  volumes without their matching Secret. [#117](https://github.com/gizmodata/hardcharger/issues/117)
- Local clusters choose exchange, client and cluster ports together. An
  exchange could otherwise take another node's port during startup and leave
  the cluster a worker short.
- Startup and `ATTACH` give competing writers more time between batches of
  object registrations on a shared PostgreSQL access-control store. This
  reduces repeated retries of concurrent `CREATE TABLE` statements.
  Repeated conflicts during registration now shrink the uncommitted batch
  so it can finish between writes on another replica.
- Distributed scans compare file paths byte for byte. A case- or accent-insensitive
  default collation could previously assign the same file to multiple workers
  and count its rows more than once.
- After a worker loss, `auto` refuses a local retry that would drop the original
  lake snapshot. A two-node aggregate without spare recovery slots could
  previously include a later commit, even when reading through a view.
- The hash exchange retry test now waits for a worker to send data before
  stopping it. A faster repeat could previously finish before the timed
  stop and report a missing retry.
- SQL Monitor counts time waiting for workers as execution time. The local
  queue duration stays fixed once the statement starts, even while its
  status shows **Queued** for workers.
- `hardcharger_duckdb_memory_limit_bytes` now reports the engine's exact
  byte limit after a cluster node reserves stream memory and after a live
  `SET GLOBAL memory_limit`. Both Prometheus and SQL use this value.
- An idle connection to the metrics port no longer holds up other scrapes
  or prevents the server from stopping. [#13](https://github.com/gizmodata/hardcharger/issues/13)
- The coordinator no longer replays every previously completed stream when
  another worker finishes. It reports each completion once and publishes
  the final rows and timings together when the last stream ends.
- Repeated worker status reports leave the progress document untouched
  when neither state nor progress changed. The coordinator redacts each
  shared statement once before recording the per-node SQL and parameters.
- Cluster tests reserve the port used to re-enable a saved configuration
  and wait for every replica to load the setup policies before testing
  distributed writes. Mid-query access revocation still interrupts work.
- The browser test records distributed worker counts while it takes a
  screenshot, so a quick second stage no longer goes unobserved.
- Gather recovery tests verify the replacement worker and the completed
  fragment even when a connection fails before its first batch arrives.
- Failed iOS simulator tests retain device diagnostics and report simulator
  service crashes separately from XCTest failures. The original test failure
  still blocks release. [#128](https://github.com/gizmodata/hardcharger/issues/128)
- The desktop command access test now checks all five workspace commands in both
  debug and release builds, including rejections from other windows and origins.
  [#129](https://github.com/gizmodata/hardcharger/issues/129)
- A Linux server with `--stop-on-stdin-close` can now exit on SIGTERM while
  its parent still holds the pipe open. On Fedora 43, closing the desktop
  app could previously hang after the server reported it had stopped.

## [2.15.0] - 2026-12-11

### Added

- **Distributed query.** Several Hardcharger servers can now act as one cluster and run a
  statement across their nodes over shared data (DuckLake and Iceberg tables, and Parquet,
  CSV and JSON files every node can read), with the single node's answer. The new
  [distributed query guide](https://github.com/gizmodata/hardcharger/blob/main/docs/distributed.md) covers trying it, setting up a cluster, how
  the planner decides and every setting; the README's Clusters section is the full reference.
  A server that is not configured as a cluster node is unchanged: it opens no extra port,
  starts no cluster threads, needs no new setting, and its web UI looks as in 2.14 (no Cluster
  page, no Distribution control, "This server" in the data tree).
  - **A cost-based planner.** A statement is planned from DuckDB's optimized plan, as its
    caller, and each part is placed by cost in seconds, memory included:
    - scans are split by files, or, where the files are too few or too uneven (one big
      Parquet file, a DuckLake table with few files), by ranges of row numbers along the
      files' row groups (read from their footers once and kept); two DuckLake tables joined
      on a key their files are clustered on are split by ranges of that key, so matching
      ranges join on the same node;
    - small sides are read on every node, or sent to every node;
    - aggregates are computed as partial states on the nodes and finished once;
    - joins, aggregates and `PARTITION BY` windows whose inputs are too big to gather are
      repartitioned between the nodes by a hash of their keys, so every row of a key meets on
      one node;
    - a subquery DuckDB works out once as a CTE with several readers is planned both ways
      (worked out once, or a copy of its plan for each reader) and the cheaper is kept; never
      for `AS MATERIALIZED` or volatile CTEs, and only for statements estimated at half a
      second or more;
    - a join's hash table and an aggregate's groups are weighed against the memory limit of
      the node that builds them (for a part that runs on every node, the node with the
      least); what would be over it is costed as written to disk, and a node with too little
      memory for that is not given them while another plan fits.
  - **Runtime filters.** Where one side of an equi-join leaves its nodes, a Bloom filter of the
    other side's keys drops the rows that cannot match before they travel, whether that side is
    gathered or repartitioned by hash; when the other side is repartitioned by the same keys,
    its own exchange builds the filter as it sends its rows. A plan with a filter is weighed
    against the plan without it: a join of 300,000 rows with a side that 3,000 of them match
    sends about 3,000 rows instead of 300,000, while a filter that would cost more than the
    rows it drops is left out (`hardcharger.exchange_bloom`, on;
    `hardcharger.exchange_bloom_max_bytes` and `cluster_exchange_bloom_max_bytes`, 64 MiB).
  - **Better estimates.** Joins and `GROUP BY`s over DuckLake tables and Parquet files are
    estimated from distinct-count sketches of their key columns, taken in the background the
    first time a column is a join or group key (`hardcharger.ndv_estimates`,
    `hardcharger.ndv_background`). A group key computed from columns counts as at most their
    combinations, and a date part (`year(o_orderdate)`, `date_trunc('month', ...)`) as at most
    its domain, the range of its column's statistics, or (where the scan keeps none, as
    DuckLake for a catalog attached at a snapshot) its column's distinct values; such groups
    are no longer guessed at one per row (TPC-H Q9 at SF1000 gathered its 4.28B joined rows
    whole). Until a statement's sketches are in, `EXPLAIN DISTRIBUTED` says its plan is
    provisional (`estimates`).
  - **Auto, force or off.** `cluster_distribution` (startup) and `SET [SESSION|GLOBAL]
    hardcharger.distribution` choose: `auto` (the default) distributes a statement when its
    plan is worth it, `force` fails a statement that cannot be distributed and says why, and
    `off` runs everything on the node the client is connected to. Editor tabs on a cluster
    node have a **Distribution** control: "Server default (Auto)", naming the server's current
    default, or Off / Auto / Force for the tab alone.
  - **`EXPLAIN DISTRIBUTED <statement>`** shows the plan: its stages, where each runs, where
    its rows go ("-> hash", "-> broadcast", "-> gather"), the estimates it used, the race
    decision and, when the statement stays on one node, the reason.
  - **One node races the cluster.** In `auto`, a `SELECT` that may be faster on one node
    starts there at once, and after `hardcharger.race_delay_ms` (1000; `0` starts both sides
    together, `-1` turns racing off) the same statement starts across the nodes; the first to
    answer wins and the other is cancelled. Statements whose scans read fewer than
    `hardcharger.race_min_rows` rows (1,000,000) run on one node without a race, and those
    reading over `hardcharger.race_max_rows` rows of their tables (2,000,000,000, whatever
    their filters keep) go across the nodes at once, planned on their distinct-count sketches
    (taken first if missing), unless one node is estimated at under half the cluster plan's
    cost. Writes and statements in a transaction never race. SQL Monitor records the winner
    and how the cluster's side stood then (`cluster_side`).
  - **Iceberg tables.** A table of an Iceberg catalog is shared out over the nodes by its
    data files, or by row numbers in them, and every node reads it at one snapshot: the one
    the table was at when the statement was planned, so a commit while the statement runs
    changes nothing of its answer. The snapshot's delete files are applied by whichever node
    reads the rows, and `EXPLAIN DISTRIBUTED` names the snapshot. A table read
    `AT (TIMESTAMP => ...)`, a table without a snapshot, and a table whose columns were changed
    after its snapshot are read on one node.
  - **Distributed writes, all or nothing.** `INSERT INTO <lake table> SELECT ...` (with a
    column list or `BY NAME`) and `CREATE [OR REPLACE] TABLE ... AS SELECT` into a DuckLake
    table compute their `SELECT` across the nodes and write their rows on the nodes, each node
    its own Parquet file under the lake's `DATA_PATH` in `hardcharger-writes/<table key>/` (a
    directory named from a hash of the table's names). The write commits as one transaction and
    one DuckLake snapshot: readers see the old table (or none) or the complete new one, and a
    failure anywhere registers nothing. A failed or cancelled write removes the files its nodes
    wrote, and the files of a write whose coordinator stopped are removed by the first live
    node once they are older than `cluster_write_orphan_lease_seconds` (86400) and no snapshot
    refers to them; only files the cluster's write journal (in the store) names for that lake
    are ever removed. A `HUGEINT` or `UHUGEINT` column (which Parquet would hold as a `DOUBLE`) is
    written on the coordinator. `COPY (SELECT ...) TO ...` computes its `SELECT` across the
    nodes and writes its file(s) on the coordinator, where the statement says. Under `auto` an
    `INSERT` or `CREATE TABLE AS` is placed by cost as a write (its rows costed as written where
    they end), so a large one is written on the nodes and a small one stays on one node;
    `EXPLAIN DISTRIBUTED` shows both estimates (`write:` in `placement`) and who writes the rows
    (`written_by`).
  - **`UPDATE`, `DELETE` and `MERGE` find their rows across the nodes.** Only finding the rows
    (and an `UPDATE`'s new values) is distributed in this release; the coordinator then changes
    those rows by row id in one statement, one transaction and one DuckLake snapshot. The rows
    are found at the statement's own transaction snapshot, so a writer that commits in between
    makes it fail with DuckLake's transaction conflict (SQLSTATE `40001`, safe to retry) rather
    than lose that writer's change. One whose `WHERE` costs little runs on one node.
  - **Access control as the caller.** A statement is planned as its caller and every part of
    it runs on the nodes as the caller, so grants hold on every node and a statement the caller
    may not run is refused with the same error as on one node. Writes by users of the
    access-control store are planned the same way: the whole statement is checked as the user
    first, and for `INSERT` and `CREATE TABLE AS` each node gets a claim, signed with the
    cluster's key, on the one Parquet file it writes and nothing else; the coordinator checks
    each file's rows and columns before it registers them in the user's transaction. Cluster
    stages are bound to the user that created them.
  - **What runs on one node.** A statement the planner cannot place runs on the node the
    client is connected to (in `force`, it fails saying why), as do: a statement that a row or
    masking policy applies to for the caller, or that reads a view with its owner's rights
    (`EXPLAIN DISTRIBUTED` says so without naming the table, policy or view); `SET ROLE`
    sessions and read-only sessions; a statement whose session holds state another node would
    lack (an open transaction, session variables, temporary objects, a session setting such as
    `TimeZone` or `default_collation`); one with bind parameters; one that calls a table
    function of the server (`hardcharger_sessions()` and the others answer for the node that is
    asked); one that calls a volatile function (`nextval`, `random`, `uuid` and the like, also
    inside a macro); one whose rows would lose a `TIMETZ` offset or an unnamed struct field, or
    change a `BIT` value, on the way between nodes; text join keys under a collation; and these
    write forms: `INSERT ... VALUES`, an `INSERT` or `CREATE TABLE AS` with a `WITH` clause,
    `INSERT ... ON CONFLICT`, `RETURNING` on any write, `DELETE ... USING`, `UPDATE ... FROM`, a
    `DELETE` or `UPDATE` without a `WHERE`, a write inside an open transaction, and a write to a
    table that is not a DuckLake table (a write to an Iceberg table runs on the connected node).
  - **Lost nodes.** A node that dies, freezes or is cut off is given up after
    `cluster_node_timeout_seconds` (30) without an answer on its cluster port. A `SELECT` that
    loses a node before its first row reached the client is planned again without it, at the
    same lake snapshots, at most `hardcharger.stage_retries` times (2); then it fails naming the
    lost nodes. A cancelled statement stops waiting for its nodes within a few seconds. The
    other nodes end the sessions a lost node opened on them (its fragments, stages and races)
    once it has been gone for `cluster_node_timeout_seconds`.
  - **Memory.** The rows a distributed statement keeps between its parts are held in DuckDB's
    buffer pool and count against each node's memory limit (a sixteenth of it, at most 4 GiB,
    is set aside for rows on their way between nodes); they spill to the `temp_directory`, or
    past `cluster_stage_memory_bytes` to `cluster_spill_directory`.
  - **Two node-to-node ports, with mutual TLS.** The cluster port (`cluster_port`) is a second
    Chargewire listener on which only nodes sign in: a certificate chained to `cluster_ca_cert`
    whose SAN URI is `hardcharger://<cluster_id>/<node name>`, revocable through
    `cluster_crl_file`; a node checks the certificates of the nodes it dials the same way, and
    a node whose certificate is refused takes no work. The tokens the nodes mint for one
    another's work name the `cluster_id` and are taken only by nodes of that cluster. Revoking a
    node's certificate also calls for rotating `secret_key` and the store's credentials (README,
    "Revoking a node"). Rows between nodes travel on the
    exchange port (`cluster_exchange_port`; `0`, the default, takes any free port and tells the
    other nodes; the Helm chart and the compose example use 31340) under the same mutual TLS
    and CRL, with their certificate files reloaded when they change. Keep both ports off the
    public ingress.
  - **Direct or object-storage exchange.** `cluster_exchange_mode`: `direct` (the default)
    sends rows over the exchange port; `object_store` writes them under
    `cluster_exchange_location` (`s3://`, `gs://`, `azure://` or a shared directory, with the
    server's own DuckDB secrets) for nodes that cannot reach each other; `auto` uses object
    storage when the coordinating node cannot reach every node's exchange port. Through object
    storage, each task of a stage writes one object per exchange and a commit marker, a stage
    that reads an exchange starts once every task of the stage that feeds it has committed, and
    the statement removes its objects when it ends; `cluster_exchange_object_wait_seconds`
    (300) and `cluster_exchange_object_retention_hours` (24) bound the wait and the leftovers.
    Rows travel as Arrow IPC (aggregate states, which Arrow cannot carry, in DuckDB's own
    serialization). Every frame or object of rows says which format it is written in, so nodes
    of two releases (during a rolling upgrade) fail a statement with an error naming both
    formats rather than misread a row.
  - **Joining a cluster.** The nodes share a cluster UUID (`cluster_id`) and `secret_key`, and
    each gets a node name, a `cluster_port` and a node certificate (`hardcharger cluster-cert
    create-ca` and `create-node` mint them). Membership lives in the PostgreSQL access-control
    store, or each node lists its peers in `cluster_peers`; with access control, use the
    PostgreSQL store, which also replicates persistent secrets, `ATTACH`, `INSTALL`/`LOAD`, and
    macros, views and types in node-local catalogs made on one node to every node, each made
    there as the user who made it, in the schema and search path of their session, and
    checked by each node's access control. Nodes are
    `coordinator`, `worker` or `both` (`cluster_role`, the default `both`).
    `cluster_enabled: false` keeps the cluster settings while the server runs on its own.
    `hardcharger_cluster_members()` lists the nodes and their health,
    `hardcharger_cluster_check()` compares what the nodes must agree on, and
    `hardcharger.cluster_enabled` says whether the server is a cluster member.
  - **Ready-made clusters.** The Helm chart runs a cluster as a StatefulSet; each release
    publishes it at `oci://ghcr.io/gizmodata/charts/hardcharger` under the server's version
    (`helm install lake oci://ghcr.io/gizmodata/charts/hardcharger --version 2.15.0`) and
    attaches it to the GitHub Release. The compose example in `docker/cluster` runs three nodes on one machine,
    `hardcharger cluster init` and `hardcharger cluster up` write and start a lab cluster on one
    machine, and the desktop app's **Settings → Join a cluster** joins its local server to a
    cluster.
  - **A local cluster for testing.** `hardcharger-server --local-cluster N` (2 to 8) starts the
    server and N-1 worker copies of the same binary on this machine as one cluster: a throwaway
    cluster CA and node certificates minted at each start (keys 0600, the CA's key deleted),
    workers on free 127.0.0.1 ports only, each node with an even share of threads and memory,
    and every worker stopped when the server stops or crashes. Files live in
    `--local-cluster-directory` (default `<database>-local-cluster`).
    `hardcharger_local_cluster()` lists the processes, `hardcharger_local_cluster_stop(node
    [, 'kill'])` and `hardcharger_local_cluster_start(node)` stop and start a worker, and
    `hardcharger_local_cluster_sample(scale)` writes TPC-H (scale factor 0.01, 0.1, 1 or 10) to
    a DuckLake every node attaches read-only as `tpch_sf<scale>` (`tpch_sf0_1` for 0.1);
    unrestricted administrators only. The web UI's Cluster page has the same controls, and the
    desktop app's **Settings → Join a cluster → Local cluster on this computer** starts one
    with 2, 3 or 4 nodes. With `--enable-instrumentation` every worker records its statements
    too (in its own directory), so the query timeline and profiles cover every node. All nodes
    share one machine: it checks that distributed queries work, not how fast they run.
  - **Seeing it.** SQL Monitor and `hardcharger_live_queries()` show each distributed
    statement's stages and fragments by node, live; the editor's progress panel and the query
    timeline show every stage and node (a node that records no instrumentation is named as
    such, with no timings; a statement offers its operator spans only when its profile has
    operator timestamps); the **Cluster** page and a header pill ("Cluster · N of
    M nodes", amber naming a node that does not answer) show membership, with the threads and
    memory limit each node runs with. `hardcharger_cluster_query(sql)`,
    `hardcharger_cluster_sessions()` and `hardcharger_cluster_live_queries()` look across the
    nodes, and `KILL SESSION` and `hardcharger_cancel()` reach a session on any node.
    `SET GLOBAL` / `RESET GLOBAL ... ON CLUSTER` changes a runtime setting on every node.
    The SQL editor's **Profile** control (Off, Standard, Detailed; on every server that has the
    setting, hidden in read-only sessions) sets `hardcharger.capture_query_profile` for that
    tab's session, kept across a reconnect, so profiles and the timeline need no `SET`.
  - **Settings.** Server options: `cluster_id`, `cluster_enabled`, `cluster_role`,
    `cluster_node_name`, `cluster_port`, `cluster_exchange_port`, `cluster_advertise_url`,
    `cluster_client_url`, `cluster_peers`, `cluster_ca_cert`, `cluster_cert`, `cluster_key`,
    `cluster_crl_file`, `cluster_insecure_peers` (development only), `cluster_identity_source`,
    `cluster_heartbeat_seconds`, `cluster_node_timeout_seconds`, `cluster_stream_idle_seconds`,
    `cluster_stage_memory_bytes`, `cluster_spill_directory`,
    `cluster_write_orphan_lease_seconds`, `cluster_distribution`, `cluster_exchange_mode`,
    `cluster_exchange_location`, `cluster_exchange_object_wait_seconds`,
    `cluster_exchange_object_retention_hours`, `cluster_exchange_bloom_max_bytes`,
    `local_cluster` and `local_cluster_directory`. Session settings:
    `hardcharger.distribution`, `hardcharger.race_delay_ms`, `hardcharger.race_min_rows`,
    `hardcharger.race_max_rows`, `hardcharger.stage_retries`, `hardcharger.exchange_bloom`,
    `hardcharger.exchange_bloom_max_bytes`, `hardcharger.ndv_estimates`,
    `hardcharger.ndv_background` and `hardcharger.cluster_spill_directory` (global).
  - **Measured.** The 22 queries derived from TPC-H at scale factor 1000, data in a DuckLake on
    Amazon S3, took 105.6 s in total on 8 × AWS m8gd.8xlarge (32 vCPU, 128 GB each), about 6.4×
    faster than one node of the same size (675.8 s); DuckDB on one r9gd.16xlarge (64 vCPU) took
    118.1 s. TPC-H, TPC-DS and ClickBench return correct results at scale factor 1000 on the
    cluster, verified against DuckDB's answers. Not an official TPC-H result.
- Query details show a loading message while restoring an existing sign-in.
- On macOS, clicking the Dock icon brings the front Hardcharger window forward, Query details
  included, and opens the dashboard only when no window is visible.
- At startup the server waits for an access-control store that can't be reached yet
  (PostgreSQL still starting, a failover, a refused connection): it tries again after 0.5 s,
  1 s, 2 s and so on, up to 10 s apart, logging each attempt, for up to
  `rbac_store_startup_timeout_seconds` (default 60; 0 tries once), then exits with the last
  error as before. Errors a retry can't fix, such as a wrong password, still end startup at
  once (issue #102).
- `token_issuer_ca_file`: a PEM file of CA certificates the server trusts, in addition to the
  system's, for its calls to the identity provider (OpenID Connect discovery, the JWKS, the
  OAuth token endpoint) and for nothing else: for a provider whose certificate a private CA
  issued (issue #109).
- `hardcharger_server_info()` shows the stores' versions to the unrestricted administrator:
  `rbac_store_schema_version`, `rbac_store_data_version` (read when asked; NULL when the store
  doesn't answer), `rbac_loaded_data_version` (what this server enforces, which trails the
  store's until its next poll) and `instrumentation_store_schema_version` (issue #85).

### Changed

- Chargewire 2.7.1: the C++ SDK and protocol release this server builds on (distributed
  statements, the SDK fixes listed under Fixed); the startup banner names Chargewire 2.7.1.
- The web UI uses `@gizmodata/chargewire` 2.5.0, the published release (it reads a
  statement's distribution details).
- Hardcharger Engine v2.0.2 (better anti-join estimates): an anti join (`NOT EXISTS`, or a
  `LEFT JOIN ... IS NULL`) whose other side names only a few of its keys is no longer estimated
  to remove most of its rows, so the joins after it keep their build side on the smaller input.
- Hardcharger uses the Hardcharger Engine v2.0.4 release SDKs. This release fixes
  ARM64 wide-integer comparisons and buffer eviction ordering, and reduces memory
  usage when writing large compressible Snappy Parquet pages. The Linux ARM64
  ThreadSanitizer jobs use the instrumented engine SDK and its static OpenSSL.
- Hardcharger Engine v2.0.3 (join estimates on min/max-only statistics): a join on keys that
  have min/max statistics but no distinct counts (Parquet files, DuckLake tables) is no longer
  estimated at the smaller side's row count when the keys span a wide range, so a large table
  joined to a small lookup keeps its hash table on the lookup. Query profiles also record each
  operator's first start and last end (`operator.first_start_us`, `operator.last_end_us`, Unix epoch
  microseconds), which the query timeline uses for operator spans.
- The web UI's SQL editor uses DOMPurify 3.5.1 (an npm override in `ui/package.json` lifts the
  version Monaco Editor pins).
- The desktop app uses the `cookie` crate 0.18.3.
- The Android app uses OkHttp 4.12.1.
- While several servers run on one PostgreSQL access-control store (replicas, cluster nodes,
  or `rbac_store_shared` deployments), only an administrator creates, replaces or renames
  objects in a server's own catalogs (memory or its database file, attached DuckDB, SQLite,
  PostgreSQL or MySQL databases): users create theirs in DuckLake, Iceberg, MotherDuck and
  `temp`, and the refusal says so. Objects users already have keep working for their owners
  and grantees. A server alone on its store is unchanged. See the README's "Servers sharing
  one access-control store".
- A `CREATE TABLE ... AS` that DuckDB runs inside an attached PostgreSQL database (also under
  `EXPLAIN ANALYZE`) is checked and recorded as a creation like any other: its creator owns
  it, and it no longer needs `EXECUTE` on `postgres_query`.
- Whether another server on a shared store is running is read from the store's own clock,
  so servers whose clocks disagree still agree.
- The README says what `EXECUTE` on `postgres_query`, `postgres_execute`, `mysql_query` and
  the like gives: the attached database's whole login.

### Fixed

- A delayed access-control notification could interrupt a running statement after its user gained a privilege.
- Active connections report a submitted statement as queued until the engine admits it.
- Distributed writes release their cluster slots before retrying a refused write locally. Other distributed queries can use those slots while the write finishes.
- Distributed statements reserve worker slots on each participating node before starting their
  stages. The number of stages that can run together also depends on each node's DuckDB memory
  limit, so concurrent joins can wait for other statements to release their working memory.
  A busy node can still answer a peer's membership poll over mutual TLS. During a rolling
  upgrade, nodes continue to poll peers that use the earlier membership protocol. Nodes using
  a membership store also renew their heartbeats while applying catalog changes.
- The distributed write sweeper waits for catalog changes to commit before inspecting
  DuckLake metadata. A newly attached PostgreSQL-backed lake can create its first table
  while other lakes have old write-journal entries.
- When a worker fails while feeding an exchange, the coordinator cancels the other parts of the
  stage and reports the worker's error. A receiver that hears the abort before the sender
  answers also receives the original error. Once the coordinator detects an unreachable worker,
  it can replan without waiting a second time to release that worker's reservation.
- Servers sharing a PostgreSQL access-control store refresh changed records from a versioned
  history. This reduces the time an administrator waits to create a table while another server
  registers its existing objects. Revocable administrative privileges are checked against the
  shared store on each statement.

- A server with TLS no longer keeps a few hundred bytes of memory for every client connection
  after it closes (an OpenSSL BIO the connection's TLS stream held one reference too many on).
- A server with an access-control store now releases its access control and token service
  when it stops (their store connection, caches and background work): each held the other, so
  neither was ever destroyed.
- `hardcharger_settings()` and any other statement no longer refuse a non-administrator
  because a string in them contains the instrumentation or log catalog's name inside a longer
  word: with instrumentation attached as `_instrumentation`, asking for the setting
  `hardcharger.enable_instrumentation` by name was refused as reading that catalog (#112). A
  string names one of those catalogs only when the catalog's name stands in it as a whole
  name, in any case.
- Creating an object whose name another user's object on another server already uses no
  longer changes that object's owner or grants. Servers that share one PostgreSQL
  access-control store but each hold their own DuckDB catalog (in memory or a file: the
  replicas of a cluster, the nodes of a distributed one) treat a name as one object in
  access control. A table, view or schema made on one server under a name whose records
  belong to another principal is refused with a permission error that names the owner,
  for the administrator too; the records' owner may make it (with the CREATE privilege) and
  keeps its grants, and the administrator's own names stay the administrator's, so an
  administrator's `CREATE SCHEMA` on a new node keeps every grant under that schema. A
  renamed object can't take such a name either. The store now records which servers hold
  an object of each such name (`SHOW NAME HOLDERS`), and a name's owner, grants and
  policies go only as described below. A server is known by an id kept next to its
  database file (`<database>.holder-id`), else by its cluster and `cluster_node_name`, else
  by its host and port, and a second running server with the same identity does not start;
  a server with a database file keeps holding its names while stopped, one in memory holds
  nothing once stopped, and an attached PostgreSQL or MySQL database or a DuckLake is one
  holder for every server that attaches it. A drop or rename lets a name's
  records go only when no other server holds it, and only when the owner or an
  administrator does it: a DROP or RENAME by anyone else (a user with the DROP or ALTER
  privilege on the schema) changes that server's object but keeps the name's owner, grants
  and policies, a `CREATE OR REPLACE` by anyone else is refused, and a schema owner's
  `DROP SCHEMA ... CASCADE` keeps the records of what others own in it. An administrator's
  `DROP TABLE IF EXISTS <name>` (or `VIEW`, `SCHEMA`) frees a name whose object is not on
  that server only when no other server holds it, and is refused (naming the servers)
  otherwise; the new `RELEASE NAME TABLE | VIEW | SCHEMA <name>` frees a name that only
  servers no longer running, or servers not on record, hold. Records left by an object that is gone without a DROP (an in-memory catalog lost
  at a restart) keep its name until its owner makes it again or an administrator frees it.
  Schemas, tables and views made outside access control (the init SQL, an attached file's
  own) with no owner on record are the administrator's on such a store; one whose name
  another principal made first on another server is a conflict: logged as an error, shown
  by `SHOW NAME HOLDERS`, and that principal's records don't reach it. The server's own
  instrumentation and log catalogs and a database's system schemas (`pg_catalog`,
  `information_schema`) get no records, and a start with many such objects writes them in
  a few statements per few hundred names, so it takes seconds. A store written by
  an earlier version counts every name with an owner as held by servers not on record:
  its owner's drop still frees it, an administrator's `DROP ... IF EXISTS` elsewhere doesn't. A schema's owner may no longer grant rights on another
  user's object in the schema (she may still drop it). Every attached
  catalog counts as one each server holds its own copy of (SQLite, DuckLake, PostgreSQL and
  MySQL included), except Iceberg REST catalogs and MotherDuck. A single server with a
  DuckDB-file store is unchanged.
- With a membership store, `hardcharger_cluster_members()` no longer lists a node once per start:
  a node that starts again under the same `cluster_node_name` (a cluster restarted, or its
  workers going from 3 to 2 and back to 3) replaces the rows of its earlier starts as it joins.
  A node that stopped is still listed as `gone` until five minutes after its last heartbeat.
- A statement with a timeout (`query_timeout_seconds`, a session's `hardcharger.query_timeout`,
  a client's `Chargewire-Statement-Timeout`, and every statement one cluster node runs on
  another) no longer stays in memory after it has ended, even once deleted, until the
  timeout runs out. Under steady load with 10-minute timeouts, a single server held
  about 8,700 such statements (its heap levelled off at 134 MB, now 76 MB), and the asking
  node of a three-node cluster about 7,400 (165 MB, now 127 MB).
- A server whose process was stopped, or whose host slept, for longer than
  `session_idle_timeout` no longer ends every session as idle when it resumes: the idle
  sweep leaves out the time the server did not run.
- A renewed TLS certificate from a Kubernetes Secret volume (the kubelet swaps a `..data`
  symlink to new files) went unnoticed when the new files had the old ones' size and
  modification time, and the old certificate stayed in service until a restart. The reload
  now also notices a file replaced through its symlinks (Chargewire; issue #100).
- The server's requests to an identity provider (OpenID Connect discovery, its JWKS, the
  token endpoint) and to an external policy service (`rbac_opa_url`) left a non-default port
  out of the `Host` header. A provider that builds its URLs from `Host` then advertised its
  sign-in page on port 80 or 443, and browser sign-in sent people there. `Host` now carries
  the port unless it is the scheme's default, and an IPv6 address in brackets (issue #106).
- A session that access control ended (its user's password changed, the user was dropped or
  disabled, its scoped token was revoked) stayed in `hardcharger_sessions()` and the other
  session listings until it idled out, and its client couldn't close it: the request carried
  the token the password change had made stale, and was refused. Such a session now ends in
  the server at once, on every replica as soon as it sees the change, and a token refused
  only because the password changed may still close the sessions it opened (`DELETE` of the
  session; nothing else works with it) (Chargewire; issue #103).
- `read_avro()` of a file on the server's own disk failed with "HardchargerPrivateFiles:
  GetFileSize is not implemented!", and with it every read of an Iceberg table whose files
  are on a disk (its manifests are Avro files). The server's guard of its own files now
  answers what is asked of an open file from the file system that opened it. Files in object
  storage were not affected.
- On Linux, a client or cluster node reading a large result slowly (but steadily) was dropped by the
  response write timeout while it was still reading: the socket reported room for more only after
  a third of its 8 MiB send buffer drained. Accepted connections now set `TCP_NOTSENT_LOWAT`
  (256 KiB), so each write completes as the reader takes bytes (Chargewire). On Windows, where an
  overlapped send completes only once all of it is sent, each write now hands over at most 64 KiB.
- On Windows, a command-line option or `HARDCHARGER_*` variable with a character outside ASCII
  (a `--cluster-spill-directory` or database path with "é") stopped the server at startup with
  "No mapping for the Unicode character exists in the target multi-byte code page": the server
  read them in the ANSI code page. It now reads them as Unicode.
- The web UI's Upload data dialog labelled its default schema "Default (main)" whatever the
  session's schema was. It now names the catalog and schema the server reports for the upload's
  own session ("Session default (lake)", "Default (staging)"), or "Default" alone when the server
  can't be asked, and shows the full target. A default schema in another catalog is the one the
  server picks for that catalog, never an assumed `main`.
- A session tagged only by the Chargewire `session_tag` option (sent when the session opens,
  or by a PATCH of its options) had a `NULL` `session_tag` in `_hardcharger_instr.sessions`
  and the views built on it. The option is now recorded too, merged with
  `SET hardcharger.session_tag` as `hardcharger_active_connections().session_tags` merges
  them (the setting's keys win), and a tag given at creation is there for the session's first
  statement. Clearing either side records the merge of what remains (#111).

## [2.14.1] - 2026-12-01

### Fixed

- **A prepared statement on a DuckLake catalog could crash the server**
  ([#93](https://github.com/gizmodata/hardcharger/issues/93)). A statement prepared with bound
  parameters (an ADBC `executemany`, a dbt seed, any `INSERT ... VALUES (?, ?)` a driver prepares
  and runs again) was planned in one transaction and run in a later one. When another session
  changed the DuckLake catalog's schema in between (`CREATE TABLE`, `ALTER TABLE ... ADD COLUMN`,
  `DROP TABLE`), or ran `ducklake_expire_snapshots()`, DuckLake freed the catalog entries the plan
  still pointed to, and the server could die with SIGSEGV or SIGBUS. Only the administrator's
  sessions (signed in as the server's administrator, without `catalog_access` rules) were exposed:
  every other session's prepared statements were already planned again on every run. Now a
  prepared statement that touches a DuckLake catalog is bound and planned again in the transaction
  that runs it, from its parsed form, unless it was prepared in that same open transaction. That
  adds about 0.2 ms of server CPU to a prepared DuckLake write run in autocommit, and no extra
  queries to the DuckLake metadata catalog. Statements on other catalogs keep their plan.
  Upstream: duckdb/ducklake#1911, duckdb/duckdb#28326.
- Bulk ingest now refuses the server's own catalogs (the instrumentation and log catalogs), as SQL
  already did, for every session.

### Changed

- **Unqualified names in a prepared DuckLake write are resolved at each run.** Outside the
  transaction that prepared it, an administrator's prepared write to a DuckLake catalog follows
  `USE <catalog>.<schema>` within that catalog: after `USE lake.s2`, `INSERT INTO t ...` writes
  `lake.s2.t` (2.14.0 kept the table it was prepared for). This is how every other session's
  prepared statements already behaved.
- **A prepared DuckLake write whose names would now resolve in another catalog is refused** with
  "Prepare the statement again", for the administrator's sessions: after `USE` of another
  database, whether the statement is bound again because of this fix, because the catalog's
  schema changed, or because a parameter arrived with another type (a JSON number for an
  `INTEGER` column, `EXECUTE name(2)`), also under `EXPLAIN ANALYZE EXECUTE`. In 2.14.0 such a
  statement either kept its prepared table or wrote to the other catalog, depending on those
  conditions. Other sessions are not refused: their prepared statements are planned and checked
  against their grants or rules on every run, and follow `USE` as before.
- **Build and CI downloads retry with exponential backoff, up to a limit**
  ([#97](https://github.com/gizmodata/hardcharger/issues/97)). A short failure of a download host
  (GitHub release assets answering `618 jwt:expired`, a timeout) used to fail the build at once:
  CMake's own download retries only connection errors, never an HTTP error status. The server's
  CMake archives (Boost, googletest, jwt-cpp, yaml-cpp, zlib) now download through
  `server/cmake/RetryDownload.cmake`, the dependency scripts (OpenSSL, CRoaring, libpq, libcurl,
  replxx, the engine source and SDK, Arrow and the archives its bundled build uses: LZ4,
  uriparser, xsimd, zstd) through `server/scripts/download.sh`, and the workflows' own `curl`
  steps use `--retry 5 --retry-all-errors --retry-max-time 120`. `apt-get` in the workflows and
  the Dockerfiles retries too (`Acquire::Retries=5`). Each tries 5 times, waiting
  2, 4, 8 and 16 s between attempts within a total time limit, logs every failed attempt with its
  URL and error, and keeps its hash check: a hash mismatch fails at once, without retrying. Pinned
  versions and hashes are unchanged.

### Known issues

- An `INSERT ... PIVOT` without an `IN` list reports no affected-row count. The rows are written
  correctly; the count is missing because the engine returns the statement group's final result
  instead of the `INSERT`'s count. `INSERT ... PIVOT ... IN (...)` reports the count correctly.

## [2.14.0] - 2026-11-22

### Highlights

- **Security functions work in plain SQL**
  ([#60](https://github.com/gizmodata/hardcharger/issues/60)): `is_role_active('role')`,
  `session_attribute('key')`, `current_user` / `session_user` / `user` (the Hardcharger user)
  and `current_role()` (the role `SET ROLE` made active) answer in any statement, view or macro
  exactly as they do inside a row or masking policy, so you can check what a policy will see:
  `SELECT is_role_active('hr'), session_attribute('region'), current_user, current_role();`
  [Docs](https://docs.hardcharger.gizmodata.com/guides/row-policies-and-masking/#the-policy-functions-in-plain-sql-v2140)

### Added

- Hardcharger uses Hardcharger Engine v2.0.1, GizmoData’s performance-tuned fork of DuckDB 2.0.1.
  It improves selective joins, filtered scans, and repeated string operations. Release builds link
  the engine’s platform SDKs. Local source builds use the same pinned commit.
  [Engine changes and benchmark results](https://github.com/gizmodata/hardcharger-engine/blob/v2.0.1/docs/optimizations.md)
- RBAC and instrumentation now record their own store format versions. Version 2.14 upgrades
  existing version 1 stores in place: the RBAC store to format 2.0, the instrumentation store to
  format 1.1. **Hardcharger 2.13 and earlier refuse an RBAC store that 2.14 has upgraded**, so back
  up the RBAC store before upgrading if you may need to roll back.
- Administrators can link SSO identities to RBAC users and list accounts with both SSO and
  password sign-in in `hardcharger_users()`. After upgrade, the first verified SSO sign-in
  matching an unlinked account records its issuer and subject and preserves the local password.
  A link is recorded only when the provider vouches for the name (a verified e-mail, or a subject
  that is the user's name), not while the store is down, and an administrator can replace it with
  `SET IDENTITY PROVIDER` or clear it with `ALTER USER … UNSET IDENTITY PROVIDER`.
- **Web UI: start read-only from the sign-in page, or from a link**
  ([#61](https://github.com/gizmodata/hardcharger/issues/61)). The sign-in page has **Start
  sessions read-only**, for password, client-certificate and browser (single sign-on) sign-in:
  every new editor session on the server the UI is served from (new tabs, New session, a reload,
  the replacement for a lost session) then opens read-only, confirmed by the server before
  anything runs, and Upload is off as on a read-only connection. It is a default for your own
  sessions in that tab, not a restricted account: New session, then clearing **Read-only**,
  still opens a writable one. A link with `?read_only=1` ticks the box (and makes an
  already-signed-in page's new sessions read-only); `?sign_in=browser&read_only=1` opens a
  read-only workspace in one click, the choice surviving the identity provider's round trip.
  The parameter leaves the address bar at once. A server without read-only sessions refuses at
  sign-in, with its own message, before anything runs.
- **Desktop app: other programs on this computer can connect in Only this computer mode**
  ([#56](https://github.com/gizmodata/hardcharger/issues/56)). The local server's administrator
  password is generated once, kept in the macOS Keychain or Windows Credential Manager and reused
  on every start, instead of changing at every start and never being shown. The dashboard shows
  the user name and the masked password with **Reveal**, **Copy password** and **Generate new
  password** (which restarts a running server after the Restart confirmation; the old password
  stops working), and a **Connect from this computer** panel has Web UI, Python / ADBC, JDBC, CLI
  and JavaScript examples for `127.0.0.1` over plain HTTP that read the credentials from
  `HARDCHARGER_USER` / `HARDCHARGER_PASSWORD`. The password stays out of Export YAML, logs, the
  command line and the examples. Upgrading users get a password on their first start.
- **Desktop app: text size** ([#55](https://github.com/gizmodata/hardcharger/issues/55)). Every
  window (the dashboard, the SQL workspace and query details) zooms with Safari's shortcuts:
  ⌘+ (typed as ⌘= or ⌘⇧= on a US keyboard, or with the + key of Dutch, German and other
  layouts), ⌘−, ⌘0 and the numeric keypad's + and −, also with the cursor in the SQL editor,
  where they type nothing. A **View** menu has Bigger, Smaller and Actual Size, and Settings has
  a **Text size** control. The size is remembered and applied to each window as it opens. At
  large sizes in small windows the dashboard's sidebar keeps only its icons, and the SQL
  workspace's editor gives way so Run and the results stay reachable. Thanks to maartenb for
  the report.
- `SYSTEM ADMIN`: named users act as the administrator, under their own names. `GRANT SYSTEM
  ADMIN TO alice` (or `TO ROLE dba`) lets the user say `SET ROLE SYSTEM ADMIN` in a session,
  which then does everything the administrator does (users, roles, grants, policies,
  tenants, administrative commands; no grant, row policy or mask applies to it) until
  `RESET ROLE`. Holding it changes nothing by itself, and no new, reconnected or replaced
  session inherits it. Only the administrator or a session acting as System Admin grants and
  revokes it: it has no admin option, is no part of `ALL PRIVILEGES`, and a role carries it
  only through memberships they granted (and identity-provider group mappings). It is asked
  of the grants on every statement, prepared ones included, so a revoke, a dropped role or a
  removed membership ends it for open sessions at their next statement, on every replica
  at once: such a session asks the store itself before every statement, and runs nothing as
  System Admin while the store does not answer.
  Sessions limited by a scoped token, `catalog_access` rules, a read-only connection, the
  `readonly` role or a tenant are refused. The administrator stays outside it, as the way in.
  `SHOW GRANTS`, `hardcharger_grants()` and `hardcharger_effective_privileges()` show who
  holds it; `HARDCHARGER_IS_SYSTEM_ADMIN()`, `HARDCHARGER_ACTIVE_ROLE()` and a `system_admin`
  column in `hardcharger_sessions()` and `hardcharger_active_connections()` show which
  sessions act as one. The store gains one table on the first start; a 2.13 store is
  upgraded in place.
- The access-control audit records name who and what: `user_id` and `session_id` on every
  record, and on access-control statements the users and roles they are about (`target`,
  `target_ids`) and the privilege, membership or object they change. Acting as System Admin
  adds `acting_as`, records each start, refusal and end of it, and records every statement
  run that way. No record holds a password, hash, token or secret; chains written by earlier
  versions still verify.
- Delegated account management: `CREATE USER`, `ALTER USER`, `DROP USER`, `CREATE ROLE` and
  `DROP ROLE` are system privileges (`GRANT CREATE USER, ALTER USER TO helpdesk`), so a help
  desk manages accounts without reading data or holding `SYSTEM ADMIN`. A holder reaches only
  the server's own users and roles that are no more than its session: never a `SYSTEM ADMIN`
  holder or the server administrator, nor a user holding a role, admin option or session
  attribute the session lacks (or a role the administrator granted it that the session holds
  only through a delegated membership), nor (for a password or `ENABLE`) one that owns objects; a role
  is dropped only when nothing beyond the session goes with it and no policy names it. Session
  attributes stay the administrator's, a new role holds nothing and gives its creator no
  admin option, and tenants stay with their tenant admins. Only an unrestricted administrator
  grants them (no admin option, not to `PUBLIC` or a tenant's role), a role carries them only
  through memberships the administrator granted, scoped tokens and `catalog_access` tokens
  never use them, and a revoke counts at the next statement on every replica. A 2.13 server
  on the same store keeps working (to it, nobody holds them).
- Temporary passwords and self-service password changes. A password a delegate sets for
  someone else (a holder of `CREATE USER` / `ALTER USER`, a tenant admin), or an administrator
  sets with `WITH PASSWORD '…' EXPIRE` (or `ALTER USER name PASSWORD EXPIRE`), must be changed
  before anything else: its sign-in succeeds, but the session (which opens with the server's
  default options and may not change them) runs only `ALTER USER
  CURRENT_USER WITH PASSWORD '<new>' REPLACE '<current>'`, which every user may run for itself
  and which needs the current password (and a new one that differs from it). `hardcharger_users()` gains `password_must_change`,
  `--verify-credentials` says `"password_must_change": true`, and the web UI asks for a new
  password when it signs in with a temporary one. A temporary password stops working after
  `password_temporary_max_age_hours` (72; 0: no limit), and an administrator then sets a new one.
- Access-control audit records of account changes (users, roles, memberships, account
  privileges) carry what authorized them (`authorized_by`), the account's sanitized state
  `before` and `after` (never a password, hash or attribute value), and the privilege the
  statement needs; every access-control record carries the statement's Chargewire id
  (`statement_id`) and the session's `active_role`, refusals included.
- Web UI: a tab whose session acts as System Admin says so (a "System Admin" badge in the tab
  and the header), and while one does, the UI offers the administrator's pages (Server
  Configuration, SQL Monitor, every session with End on the Sessions page), each through a
  session of its own that says `SET ROLE SYSTEM ADMIN` too. It follows the server, never a
  remembered flag: the tab asks its session after `SET ROLE`, `RESET ROLE`, a refused
  statement or a refusal on one of those pages, so `RESET ROLE`, a revoke, or a new session
  closes them again.
- **Access control: exemptions from row and masking policies**
  ([#59](https://github.com/gizmodata/hardcharger/issues/59)). `GRANT EXEMPT ROW POLICIES,
  EXEMPT MASKING POLICIES TO ROLE replicator` lets a trusted job (a replication service, say)
  read every table without row-policy filters and every column unmasked, those created later
  too, without running as the administrator. A principal exempt from every row policy and mask
  on a table writes it as freely as it reads it (`INSERT`, `UPDATE`, `MERGE`, `INSERT ... ON
  CONFLICT`, `DELETE ... RETURNING`, bulk ingest); everyone else's writes into such a table are
  refused as before. Only the administrator or a session acting as System Admin grants them,
  never with an admin option or to `PUBLIC`, and a role carries them only through memberships
  they granted (as `SYSTEM ADMIN`); scoped tokens, tokens with `catalog_access` rules and a tenant's
  users never hold them; a user's trigger body uses its owner's exemptions, never the
  writer's. A revoke counts at the next statement, prepared ones included, on every replica at
  once (a session that holds one asks the store before each statement, as does every session
  while a trigger's owner holds one, and while the store doesn't answer no exemption applies,
  in a trigger body either). `SHOW GRANTS`, `hardcharger_grants()` and
  `hardcharger_effective_privileges()` list them, `hardcharger_policies()` says which policies
  no longer apply, and the audit record of each statement an exemption let through names it. A
  2.13 replica on the same store doesn't read them, and applies every policy.
- **Access control: the policy functions work in plain SQL**
  ([#60](https://github.com/gizmodata/hardcharger/issues/60)). `is_role_active(name)` and
  `session_attribute(name)` are ordinary functions now, and `current_user`, `session_user` and
  `user` return the Hardcharger user (as `hardcharger_user()` does) instead of `duckdb`;
  `current_role()` returns the role `SET ROLE` made active, or NULL. Each gives the same answer
  in a statement, a view or a macro as inside a row or masking policy for the same session, and
  is worked out when the statement runs, so `SET ROLE` counts at the next statement, prepared
  ones included. `is_role_active` is false alike for a role the user doesn't hold and one that
  doesn't exist. Without access control, and for the administrator, every role is active and
  there are no attributes. Policies still can't call `current_role()` (written with or without
  parentheses).
- **Limits on failed password sign-ins.** After 5 wrong passwords for one user from one client
  address, that pair is locked for 15 minutes; per user across addresses, and per address
  across users, there is a growing delay (at most 30 s), never a lock, so no account can be
  locked out from everywhere. Attempts in flight count toward each limit, so a delay lets one
  attempt through when it ends however many arrive at once. Refusals are `429 rate_limited`
  with `Retry-After`, the same for every user name. Every number is a setting (`login_*`); counts are shared through the
  access-control store by every replica and by `--verify-credentials`, which takes an optional
  `client_address`; overlapping verifications take turns through the store, so they check no
  more than the limits allow, and one that can't record its failure answers undecided. Administrators list and clear them with `hardcharger_login_locks()` and
  `hardcharger_clear_login_lock(user, address)`; locks are logged and audited, with new metrics.
  The client address honours `trusted_proxies`. The current password a user gives in `ALTER USER
  ... REPLACE` counts the same way, as a sign-in from the session's client address.
- **A password policy.** New passwords need 12 characters (`password_min_length`); character
  classes (`password_min_character_classes`) and expiry (`password_max_age_days`) are optional.
  An expired password still signs in, held like a temporary one until its user changes it.
  Existing passwords keep working.
- **`hardcharger_users()` shows `last_sign_in_at` and `failed_sign_ins`.**
- **`trusted_proxy_secret`: trust a reverse proxy by a secret header, not its address.** A
  request carrying the secret in `X-Hardcharger-Proxy-Secret` has its `X-Forwarded-For` /
  `Forwarded` read as from a listed proxy, for proxies whose address range other workloads share.
  The header is compared in constant time, always removed from requests, and the secret is never
  logged or listed.
- **A performance regression suite (`bench/regress`, #6).** It runs a candidate server and
  published releases (installed by the official installer) on one machine with identical
  settings, interleaved round-robin over repeated server starts: TPC-H (per-query latency, cold
  and warm suite time), plans with many pipelines (q311's shape), concurrent clients at 1, 4 and
  10 (throughput, p50/p90/p99, errors) and the ten-client TPC-H case, with server CPU and peak
  memory. Every answer is checked, separately from timing. The report flags changes whose
  bootstrap interval is past configurable thresholds and keeps raw JSON and per-host baselines.
  Release CI gates publication on comparisons with previous stable releases and a 25% warm-query
  overhead budget against stock DuckDB. Each GitHub Release includes the measurements, thresholds
  and verdict. The suite also runs weekly, on demand and on AWS. See `docs/benchmarks.md`.

### Changed

- Chargewire 2.6.2: the C++ SDK and protocol release this server builds on. It carries the
  trusted-proxy secret, sign-in context for lockouts, and the idle-session fixes.

- CI checks Clang thread-safety annotations, treats native compiler warnings as errors and
  checks formatting on changed C/C++ lines. Linux ARM64 runs Clang 18’s address and undefined-behavior
  sanitizers with stack-use-after-return detection enabled. Manual CI can target a single
  build leg while release tags still require the full matrix.

- Linux server and CLI binaries use PIE, full RELRO and stack protection. The CLI reports a failure to change to the home directory when running `.cd`.

- **Desktop app: a network administrator password has at least 12 characters**, as 2.14.0's
  password policy asks of every new password. Settings refuses a shorter one with a message
  before saving. A network setup saved earlier with a shorter password keeps working; the
  dashboard and Settings ask you to choose a longer one.
- **Android: built with Android Gradle plugin 9.5.1 and Gradle 9.9.1**
  ([#58](https://github.com/gizmodata/hardcharger/issues/58)), from 8.13.2 and 8.13, as Play
  Console recommends for R8's newer optimizations. Kotlin is compiled by the plugin's built-in
  support. Release builds still minify and shrink, and keep the native bridge's methods.
- The iOS simulator and signed device builds now select Xcode 27 and require iOS SDK 27 or later (#63).

- Changing one's own password through `ALTER USER <own name> WITH PASSWORD '…'` needs the
  current one (`… REPLACE '<current>'`), for every user but the administrator; `CURRENT_USER`
  in `ALTER USER` names the session's own user (a user named `current_user` is written quoted).
- `SYSTEM ADMIN` is no longer available as a user's or role's name (`CREATE ROLE "SYSTEM
  ADMIN"` is refused). One a store already has stays an ordinary role, written quoted.
- **Behaviour change for sign-in tokens with `catalog_access` rules under access control.** A
  store user's session that signed in with a token carrying `catalog_access` rules no longer
  uses any system privilege its roles hold (`READ FILESYSTEM`, `WRITE FILESYSTEM`, `MANAGE
  CATALOGS`, `MANAGE EXTENSIONS`, `MANAGE SECRETS`, `MANAGE CONFIG`, `EXPORT DATABASE`, `IMPORT
  DATABASE`, `CHECKPOINT`, the object storage and HTTP privileges, everywhere or on a location,
  and the policy exemptions), nor grants one with an admin option, the same as a scoped token's
  session. Until 2.13 such a session used them. Its statements that need one are refused, saying
  the token's rules are why; the same user signed in without `catalog_access` rules is not
  affected, and the rules still grant a store user no table access of their own.
- `current_user`, `session_user`, `user` and `current_role()` answer for the session (above)
  everywhere, so a view or query that compared them with `'duckdb'` sees the Hardcharger user
  now. A user's new macro can't be named `is_role_active` or `session_attribute` (they are
  built-in functions now), and a row or masking policy that reaches `current_role` through a
  macro or as a bare name, or calls `hardcharger_active_role()`, is refused when a table it
  protects is read, as a direct `current_role()` call always was.

### Fixed

- Fixed idle session eviction between consecutive status requests for a long-running statement.
  The idle timeout starts again when the server finishes responding to a waiting client.

- Android release UI checks recover from temporary emulator ADB disconnects during setup and evidence collection.

- Align statement logging examples and integration coverage with masking for columns named `token`.
- Verify that query detail windows preserve ordinary comments and copy credential comments with values masked.
- Seed the shared cache with signed autocomplete before testing startup and access controls.
- Register access-control binder hooks before database workers start.
- Verify Hardcharger’s expression depth cap and disabled autocomplete in Chargewire conformance tests.
- Refuse disabled autocomplete before execution or automatic installation on every build.
- Keep login-delay and statement instrumentation regression checks reliable on slower runners.
- Make instrumentation queue saturation and shutdown tests independent of writer scheduling.
- SQL log redaction no longer crashes on one-token statements such as `BEGIN`, `COMMIT`, or `ROLLBACK`.
- Read-only connections enforce sequence and table-function restrictions when DuckDB binds views and macros.
- A blocked macro replacement reports catalog dependencies and names only objects the caller can see.
- The iOS SQL console hint wraps at larger Dynamic Type sizes, and the LAN sharing sheet exposes its Done button.

- Web UI connection notices no longer move the server tree under the pointer.
- **Android console: result tables line up**
  ([#57](https://github.com/gizmodata/hardcharger/issues/57)). A table's borders ran past its
  rows: Android's monospace font has no box-drawing characters, so they came from a wider
  fallback font. The console now uses JetBrains Mono (no ligatures), bundled under the SIL Open
  Font License, in which every character is one cell wide.
- **iOS console: results wider than the screen scroll sideways, at every text size**
  ([#57](https://github.com/gizmodata/hardcharger/issues/57)). A line wider than the screen
  wrapped, so a wide table's borders broke across lines; each result now keeps its lines whole
  and scrolls sideways on its own, from the smallest text size to the largest accessibility
  size. The console also no longer stops responding when `.tables` follows a few other results
  (its transcript could re-lay itself out without end, at any text size). At the larger
  accessibility text sizes the catalog and schema prompt moves above the input instead of
  leaving it little or no room to type, and Run and Cancel show their icons alone.
- Queries whose plans have many parts (a UNION ALL of dozens of SELECTs, many scalar
  subqueries) run as fast as in 2.8.0 and earlier again. Since 2.9.0, which turned on DuckDB's
  progress estimate for the Web UI and the CLI, DuckDB recomputed the estimate after every
  piece of work, under a lock its worker threads need: on a 30-way UNION ALL that added stalls
  of 150 ms to over a second and up to 13 times the CPU time on Linux servers. DuckDB is now
  patched to compute the estimate only once a statement has run for `progress_bar_time`
  (2 seconds unless set), and then at most every 100 ms. What changes for you: a statement
  shows an estimated percentage once it has run for 2 seconds, not from its start (until then
  the Web UI and the CLI show it as running, without a percentage). `SET progress_bar_time =
  0` gives a session estimates from the start again, still computed at most every 100 ms.

### Security

- Read-only connections enforce their restrictions throughout view and macro evaluation. A connection held for a temporary or expired password can renew its own credential with the current password.
- Stored expressions use the owning object's context for name resolution. Access-control checks now cover more operations on stored objects.
- New limits bound SQL nesting and joins during statement intake. The default join limits are 64 tables per clause and 512 per statement. SQL autocomplete is disabled by default.
- Credential masking uses DuckDB's tokenizer and applies consistently across logs, audit records and query history. Values written to a column named `token` are masked. Oversized error details are omitted when redaction exceeds its work budget.

## [2.13.4] - 2026-11-20

A security and compatibility release for access control. Tokens with `catalog_access` rules, the
per-catalog tokens GizmoSQL 1.x servers use, can use DuckLake's functions on their own catalogs again.
Hardcharger's port of GizmoSQL's test battery is brought up to GizmoSQL 1.42.3, closing what that
release closed. Roles and grants (RBAC) remain the recommended way to control access; this release
also closes gaps there.

**Upgrading.** What changes on purpose:

- a role that holds `EXECUTE` on a `ducklake_*` function now also needs a privilege on the catalog
  the call names: `SELECT ON CATALOG` to inspect, `MAINTAIN ON CATALOG` to maintain
  (`GRANT ALL ON CATALOG` includes both);
- a view or macro that wraps a DuckLake function is refused for everyone but an administrator
  without `catalog_access` rules; call the function directly;
- `CHECKPOINT` of a DuckLake catalog runs DuckLake's maintenance on it (compaction, expiring
  snapshots, removing old files), so it needs what that maintenance needs: write access for a token
  with `catalog_access` rules, and `MAINTAIN ON CATALOG` beside the `CHECKPOINT` privilege for a
  store user. Checkpoints of other databases are unchanged;
- `delta_*()` and `iceberg_*()` need `READ FILESYSTEM`, `READ OBJECT STORAGE` and `READ HTTP`
  everywhere, not a location grant;
- `setval()` and `nextval()` are checked wherever DuckDB evaluates them, including while it binds a
  statement and inside the macros it calls, so they need the same privileges everywhere (`USAGE` on
  the sequence, `DROP SEQUENCE` on its schema for `setval()`), and a `readonly` token's session moves
  no sequence at all;
- on DuckDB 2.0.1 a table depends on the user types of its columns: `DROP TYPE` of one a table uses
  is refused (other objects depend on it), and `DROP TYPE`, `DROP SEQUENCE`, `DROP TABLE` or
  `DROP SCHEMA` with `CASCADE` needs the right to drop everything it would take with it;
- extensions are installed for DuckDB v2.0.1 (`extensions.duckdb.org/v2.0.1`), so ones installed
  for v2.0.0 must be installed again, and `allow_extension_repositories` no longer
  accepts `'undecided'`: its default, `'hosts'`, refuses new repositories as `'undecided'` did
  (see Security), so drop the setting from startup SQL that sets `'undecided'`. Changing
  `allow_extension_repositories` takes an administrator without `catalog_access` rules; a role
  with `MANAGE CONFIG` is refused it;
- a sequence `OWNED BY` a table now needs the right to be dropped (`DROP SEQUENCE` on its schema)
  when its table is dropped or replaced, and a drop whose dependents a user cannot see is refused
  with a message that does not name them.

### Fixed

- Isolate the DuckLake plan-check unit fixture from built-in extensions, so the baseline
  and sanitizer builds can register its test function without colliding with DuckLake's.
  Failed C++ unit cases now include their original diagnostics in the Python test report.
- Keep downloaded, uninstrumented Delta code out of the TSan permission fixtures;
  all permission cases still run there, while native and ASan jobs exercise the real extension.
- Match terminal progress-line escapes in the read-only CLI test and observe the queued
  state independently of its timeout in the SQL-monitor test, avoiding sanitizer-only flakes.
- Declare the expected HTTP refusal in read-only browser tests, which already assert the
  exact read-only error, whether it arrives immediately or in an asynchronous statement.
- Dismiss the soft keyboard before checking Android console output in the UI test, so
  the small emulator's keyboard does not hide the transcript. Preserve release-tag build
  caches before tests run so a failed gate can reuse them on its next attempt.
- Test the idle-session wait exemption with one continuous request, avoiding a legitimate
  idle eviction between separate long polls on a slow Windows arm64 runner.
- The concurrent-DDL test under access control no longer fails when the store itself is slower
  than the test's deliberately short timeout (an emulated PostgreSQL on a Windows arm64 runner);
  only such an attempt is run again, and any other failure still fails at once.
- **DuckLake functions work for tokens with `catalog_access` rules.** Every `ducklake_*` function,
  and a DuckLake catalog's own calls such as `lake.snapshots()`, was refused for a `user` token
  (and for an administrator's token with rules), because it needed an `EXECUTE` grant such a token
  can't hold. As in GizmoSQL 1.42.3, a call is now checked against the token's access to the catalog
  it names. Inspection (`ducklake_snapshots`, `ducklake_table_info`, `ducklake_list_files`,
  `ducklake_table_changes`, `ducklake_options`, `ducklake_settings`, ...) needs read access.
  Maintenance (`ducklake_merge_adjacent_files`, `ducklake_expire_snapshots`,
  `ducklake_cleanup_old_files`, `ducklake_delete_orphaned_files`, `ducklake_rewrite_data_files`,
  `ducklake_flush_inlined_data`, `ducklake_set_option`, `ducklake_set_commit_message`) needs write
  access. In DuckLake builds with branches, `ducklake_branches`, `ducklake_current_branch` and
  `ducklake_branch_table` need read access, and the other branch functions need write access.
- **Store users can compact and flush DuckLake tables.** With `MAINTAIN ON CATALOG` (and `EXECUTE`
  on the function), `ducklake_merge_adjacent_files`, `ducklake_rewrite_data_files` and
  `ducklake_flush_inlined_data` now run when there is work to do (they were refused as extension
  operators). `MAINTAIN` is enough: the rows DuckLake reads to rewrite a table are not handed back, so
  a maintenance role needs no `SELECT` and still can't read the tables. A DuckLake catalog's own
  functions (`lake.snapshots()`) can be called. The `EXECUTE` hint for
  `lake.snapshots()` names `ducklake_snapshots`, the function that runs.
- A non-administrator's `CREATE MACRO IF NOT EXISTS sniff_csv(x) AS ...` was refused as a read of
  `sniff_csv()`: a macro's own name is not a call (GizmoSQL 1.42.3).
- The release gate waits on each downstream publish's own conclusion, so a run that the API
  doesn't show yet right after it is dispatched no longer fails a release that published.

- **A prepared statement was refused now and then under access control** ("its plan could not be
  checked against user ...'s grants"). The session skipped re-planning a run when the statement
  sat at the address of one checked earlier at the same grants version; the statement DuckDB runs
  is never the one checked at PREPARE, so a match came only from another, freed statement whose
  address the allocator had reused, and that run reached no check. Every run is now planned and
  checked again. A plan that reaches no check is still refused, now saying that it is not about
  the user's grants, and the server logs the details.
- **`THIRD_PARTY_NOTICES.md` lists what the baseline Linux x86_64 build contains.** Since 2.13.2
  that build compiles in httpfs, DuckLake and the PostgreSQL extension with CRoaring, libpq and
  libcurl, and since 2.13.3 the SQLite extension, but the notices named them for iOS only and left
  the SQLite extension out. They now name the baseline build for each, and list the SQLite
  extension (MIT) and the public-domain SQLite library it builds in; the notices check reads the
  baseline build's extension list too.

### Security

- **No extension repository is added until an administrator allows it, as on DuckDB 2.0.0.** DuckDB
  2.0.1 lets `CREATE EXTENSION REPOSITORY <host>` add a repository named by its host by default:
  its `allow_extension_repositories` defaults to `'hosts'`, and `'undecided'`, 2.0.0's default that
  refused every new repository, is gone. Adding a repository trusts a new signing key, whose
  extensions then run inside the server, so a role with `MANAGE EXTENSIONS` could have trusted
  any host's key. Hardcharger keeps 2.0.0's rule: under the default, `CREATE EXTENSION REPOSITORY`
  is refused in both forms, the administrator's included, with a message that says so, until an
  administrator without `catalog_access` rules runs `SET GLOBAL allow_extension_repositories =
  'allowed'` (or `'hosts_only'`, for repositories named by their host only), which cannot be undone
  while the server runs. Setting or resetting it takes that administrator; `MANAGE CONFIG` is not
  enough. Repositories added before stay, and `DROP EXTENSION REPOSITORY` and `INSTALL` are
  unchanged.
- **`DROP ... CASCADE` could drop tables the user may not drop.** It drops, with what it names,
  every object DuckDB records as depending on it, in any schema, and what a dropped object owns:
  a table whose column default calls a sequence (`DROP SEQUENCE ... CASCADE`); a sequence
  `OWNED BY` a dropped table, and the tables whose defaults call it (`DROP TABLE ... CASCADE`,
  `DROP SCHEMA ... CASCADE`); and with DuckDB 2.0.1, which records a table's dependency on its
  columns' user types again, a table whose column has the type (`DROP TYPE ... CASCADE`) or a type
  in a dropped schema. A role with `DROP SEQUENCE`, `DROP TYPE` or `DROP TABLE` on one schema could
  drop the administrator's tables in another. Each object a drop takes with it now needs the right
  to drop it, as if it were named (a trigger or index that goes with its own table needs nothing
  more; a trigger on another table needs `DROP TRIGGER` or owning it; an index whose table stays, taken
  because a macro its expression calls is dropped, needs what `DROP INDEX` needs, the administrator;
  an index's or trigger's table is the one in its own schema, nested schemas included),
  and a sequence `OWNED BY` a dropped table needs it with or without `CASCADE`.
- **Refusals named objects the user cannot see.** DuckDB's refusal of a drop that other objects
  depend on ("Cannot drop entry ... because there are entries that depend on it"), with `CASCADE`
  or without, also of `DROP SCHEMA` of a schema that is not empty, of a sequence an `OWNED BY` links
  to a table, and of the old object a `CREATE OR REPLACE` drops first, named every dependent, and
  the foreign-key refusal of `DROP TABLE ... CASCADE` ("this table is main key table of the table
  ...") named the referencing table, to any user, also tables, indexes and triggers in schemas the
  user cannot see. For a user or token that is not the unrestricted administrator these are now
  refused by access control first, saying that other objects depend on it and naming only those the
  user sees, as the metadata views list them.
- **A user could read tables it held no grant on through a table function's argument.** A subquery
  handed to a table function that takes its input as rows (`SELECT * FROM unnest((SELECT list(v) FROM
  t))`, `range((SELECT count(*) FROM t))`, `generate_series(1, (SELECT max(n) FROM t))`, also with
  `CALL`) was not checked, so a user under access control read a table it held no privilege on, and
  `range((SELECT setval('s', 9)))` moved a sequence without the privilege (row and masking policies
  still applied). Every operator's input is now checked as any query's. Also in 2.13.3 and earlier.
- **A user could read any column through a temporary type named like PIVOT's.** DuckDB makes a
  temporary enum named `__pivot_enum_...` for a `PIVOT` without an `IN` list, and access control let a
  type of that name through without checking its query, so `CREATE TEMP TYPE __pivot_enum_x AS ENUM
  (SELECT v FROM t)` read a column of a table the user held no grant on. A statement may no longer
  create a type of that name, and PIVOT's own enum is checked as the user's own `SELECT`: a `PIVOT`
  of a table the user may read works as before. Also in 2.13.3 and earlier.
- **A store user's `EXECUTE` on a DuckLake function no longer reaches every catalog.** It reached
  every DuckLake catalog on the server, including ones the user held no grant on; see Upgrading.
- **`CHECKPOINT` of a DuckLake catalog follows the DuckLake maintenance rules.** An administrator's
  token with `catalog_access` rules could checkpoint a DuckLake catalog its rules deny or allow only
  to read, which compacted it, wrote a snapshot into it and, with `expire_older_than` set, expired its
  snapshots; so could a store user holding only the `CHECKPOINT` privilege; see Upgrading.
- **Compacting a DuckLake table with row or masking policies is refused** for everyone but an
  administrator without rules. For an administrator's token with `catalog_access` rules on a server
  with an access-control store, DuckLake read the table through the policy and failed to commit,
  which invalidated the database until a restart. Had the commit gone through, the table's files
  would have kept only the rows the policy shows.
- For tokens with `catalog_access` rules, a DuckLake function must name its catalog as a string
  literal, may not be wrapped in a view or macro, and is refused where the server can't check it
  before it runs. Tables, views and columns named like DuckLake's functions (`settings`, `options`,
  `snapshots`, `ducklake_*`) are ordinary names: `INSERT INTO s.settings(k, v) ...` works as before. `ducklake_add_data_files`, `ducklake_scan` and `ducklake_commit` stay the
  administrator's, and a `ducklake_*` function the server doesn't know is refused. A `readonly`
  token can't change a DuckLake catalog through these functions, whatever its rules (before, a
  `SELECT` from `ducklake_expire_snapshots(...)` or `ducklake_set_option(...)` did).
- **What DuckDB evaluates while it binds a statement is checked first.** DuckDB evaluates a table
  function's arguments, a PRAGMA's parameters, an `AT` clause and `EXECUTE`'s values while it binds,
  before access control checks the plan. So `SELECT * FROM range(setval('c.main.seq', 1))` (also
  through `CALL`, `EXPLAIN`, `DESCRIBE`, `SUMMARIZE`, `PIVOT`, `SET VARIABLE`, a scalar macro whose
  body calls `setval()` or `nextval()`, or an administrator's table macro) moved a sequence that a
  token with read-only rules, a `readonly` token or a store user without the privilege could not
  otherwise change. Such calls are now checked before binding, by the rules the plan check applies,
  and refused in a `readonly` token's session whatever its rules.
- **An administrator's macro no longer has DuckDB bind what a non-administrator hands it.** A macro
  that passes its argument to `query()` or to a table function
  (`CREATE MACRO route(s) AS TABLE SELECT * FROM query(s)`) had DuckDB bind the caller's SQL before
  the plan check refused it (a `postgres_query()` prepared on the remote database, a file sniffed).
  The macro's body is now checked with the caller's arguments first, wherever the macro is stored (a
  DuckLake catalog included, whatever the macro's name: only DuckDB's and DuckLake's own built-in
  macros are left out); SQL the caller may run itself still works through it (GizmoSQL 1.42.3).
- `PRAGMA json_execute_serialized_sql` is the administrator's, like the table function of that name
  (GizmoSQL 1.42.3).
- The check before binding refuses a kind of statement it has no rule for. It now also reads `PIVOT`
  without an `IN` list, `SET VARIABLE` values, `EXECUTE` values and `PRAGMA` parameters (a
  `PIVOT '<file>'` was bound, reading the file, before the plan check refused it).

### Changed

- **A slow access control store is told apart from one that is down.** When a statement to the
  store takes the whole `rbac_store_timeout_seconds`, its caller is still told the store is
  unavailable; once the store does answer, the server now also logs a warning naming the
  statement (such as `COMMIT`) and how long it took. A store that never answers logs nothing
  more, as before.
- **DuckDB v2.0.1.** The server runs DuckDB's v2.0.1 bug-fix release (commit `8d78114e90`), with its
  fixes to decorrelation, join ordering and runtime filters, Parquet statistics and casts. The
  extensions the iOS app and the baseline Linux x86_64 build compile in move to the commits DuckDB
  2.0.1 builds: httpfs (retries when S3 throttles, per-file credentials), DuckLake (the latest
  v2.0 branch) and the PostgreSQL and SQLite extensions 2.0.1. `INSTALL` fetches from
  `extensions.duckdb.org/v2.0.1`, so extensions installed for v2.0.0 must be installed again.
  What 2.0.1 adds is classified: `parquet_page_index()` reads a file (`READ FILESYSTEM`, like
  `parquet_metadata()`); `duckdb_live_query_metrics()`, which shows every connection's counters,
  and `add_grammar_extension()` / `remove_grammar_extension()`, which change the SQL grammar as
  `SET active_grammar_extensions` does, stay the administrator's under access control and are
  refused in read-only sessions. Every form of `CREATE EXTENSION REPOSITORY`, and
  `INSTALL ... FROM <host>`, takes the administrator or `MANAGE EXTENSIONS`, as before (see
  Security for when a repository may be added at all).
- **`delta_*()` and `iceberg_*()` need the storage privileges everywhere.** They read the files their
  table's log or manifest names, wherever those are, with a storage client of their own, so a
  location grant never bounded what they could read; see Upgrading. (A user's own table macro named
  like them, `delta_summary()`, is a macro and is unaffected.)
- A token with `catalog_access` rules still reaches no DuckLake catalog's data files directly, its
  own catalog's included, where GizmoSQL 1.42.3 lets it read and write there: only DuckLake reads
  and writes a DuckLake catalog's files. The migration guide says so.
- Hardcharger's port of GizmoSQL's test battery is brought up to GizmoSQL 1.42.3 (`main` at
  b820719d): 605 cases, 565 passing, 37 not applicable, and the same 3 failing as before.
- **ADBC driver 2.7.0**: the Python package's `adbc` extra needs `hardcharger-adbc` 2.7.0 or later
  (the `X.Y.Z-adbc` images bundle 2.7.2, below). Its options are all named `hardcharger.*`, as the
  [ADBC driver style guide](https://adbc-drivers.org/building-drivers/style-guide.html) asks
  (`hardcharger.ingest.parts`, `hardcharger.query.result_partitions`); the names from before
  still work but print a deprecation warning. The README and docs use the new names.
- **The `-adbc` image bundles the latest releases of the GizmoData ADBC drivers it carries**:
  Hardcharger 2.7.2 (from 2.7.0), Quack 1.1.0 (from 1.0.4), Oracle 1.1.0 (from 1.0.6) and Db2 0.3.0
  (from 0.2.6); GizmoSQL stays at 2.0.18. Quack, Oracle and Db2 now name their options as the
  ADBC driver style guide asks, `quack.*` (`quack.auth.token`, `quack.tls.enabled`), `oracle.*`
  (`oracle.query.batch_size`, `oracle.connect_timeout_seconds`) and `db2.*`
  (`db2.query.batch_rows`, `db2.session.current_schema`); the old `adbc.<driver>.*` names still
  work but print a deprecation warning. Behaviour changes to check when upgrading: Quack refuses
  unknown `quack.*` and `adbc.quack.*` keys and unrecognised boolean values instead of ignoring
  them; Db2 applies `db2.session.current_schema` (and `?schema=`), which it ignored before, so
  that schema must exist; Oracle's and Db2's `GetOption("uri")` hides the password; every
  driver's errors start with its name (`[quack]`, `[oracle]`, `[db2]`). The image's smoke test
  sets every driver's options under the new names and fails on any deprecation warning.

## [2.13.3] - 2026-11-20

### Added

- **The baseline Linux x86_64 build has sqlite_scanner built in**
  ([#62](https://github.com/gizmodata/hardcharger/issues/62)). On a CPU without AVX2 the
  baseline build loads only its built-in extensions, and 2.13.2's set (httpfs, ducklake,
  postgres_scanner) left out SQLite, so DuckLake with a SQLite catalog (`ATTACH
  'ducklake:sqlite:...'`) and SQLite files were refused there. sqlite_scanner is now compiled in
  too, at the commit DuckDB's own build uses; `INSTALL sqlite; LOAD sqlite` succeeds without
  downloading anything. The server's guard on its own files covers SQLite's paths as before.
  Every release gate now also runs a DuckLake with a SQLite catalog in its emulated `kvm64` smoke
  test. The optimized build and the container image are unchanged.

## [2.13.2] - 2026-11-20

### Added

- **A Linux x86_64 build for CPUs without AVX2**
  ([#62](https://github.com/gizmodata/hardcharger/issues/62)). Each release now also ships
  `hardcharger-linux-amd64-baseline.tar.gz`, which runs on any x86-64 CPU: DuckDB and Arrow are
  built for the compiler's baseline (`DUCKDB_OPTIMIZATION_PROFILE=NONE`, `ARROW_SIMD_LEVEL=NONE`)
  instead of x86-64-v3 (AVX2) and x86-64-v2 (SSE4.2). It is for virtual machines whose CPU model
  hides those instructions, such as QEMU's `kvm64` ("Common KVM processor"), and for older
  processors. It is slower than the optimized build, because DuckDB does not choose instructions
  at run time, so use it only where the optimized one can't run (a VM's CPU model setting, such
  as `host`, QEMU's `Haswell` or Proxmox's `x86-64-v3`, is often the better fix). Every release gate runs its smoke test on an
  emulated `kvm64` CPU on Oracle Linux 8, and its full test suite. The container image keeps the
  optimized build. Thanks to jhonvirtucio for the report and the diagnosis.
- **The baseline build has httpfs, ducklake and postgres_scanner built in, and never loads an
  extension that would crash it.** The extensions DuckDB publishes for download are compiled for
  x86-64-v3 too, so on an older CPU loading one (httpfs, autoloaded by any `https://` or `s3://`
  path) died with "Illegal instruction" and took the server down. The baseline build compiles
  httpfs, ducklake and postgres_scanner in, next to core_functions, parquet, json and icu, and on a
  CPU without x86-64-v3 it installs and loads no other extension: `INSTALL` and `LOAD` fail with a
  message that says why and names the built-in ones, and the server logs a warning at startup. On a
  CPU with AVX2 it loads every extension, as the optimized build does. As in any build once httpfs
  is loaded, DuckDB asks a custom extension repository given as `http://` over https.
- **Building from source for a CPU target.** `HARDCHARGER_CPU_TARGET=baseline` (or `optimized`,
  the default) chooses the target for `server/scripts/build-deps.sh`; the server's CMake reads the
  target from the dependency installs and refuses a mix. See `server/scripts/cpu-target.sh`.

### Fixed

- **The optimized Linux x86_64 binaries explain an unsupported CPU instead of crashing**
  ([#62](https://github.com/gizmodata/hardcharger/issues/62)). On a CPU without the instructions
  they were built for, `hardcharger-server` and `hardcharger` died with "Illegal instruction"
  before printing anything, even for `--version`. They now check the CPU before any other code
  runs and exit 1 with a message that names the missing features and the baseline build. The
  server needs x86-64-v3 (AVX2: Intel Haswell, AMD Excavator or newer); the client needs
  x86-64-v2 (SSE4.2), as before.

### Changed

- **Android builds reach internal testers automatically.** Each release publishes its Android
  build to Google Play's internal testing track, as iOS builds reach TestFlight, instead of
  leaving a draft to publish by hand in Play Console. A leftover draft no longer stops the
  upload (2.13.1's was refused because 2.13.0's draft was still there), and an older build never
  replaces a newer one. Closed and open testing and production stay manual in Play Console.

## [2.13.1] - 2026-11-15

### Fixed

- **Access control: chains of triggers run**
  ([#52](https://github.com/gizmodata/hardcharger/issues/52)). A write was refused with "the
  statement a trigger fires on could not be found in the plan" when a trigger's body read a
  transition table (`REFERENCING NEW TABLE AS ...`) and wrote a table with a trigger of its own,
  and when the writer's own statement had a `WITH` clause (an ordinary user got "no SELECT
  privilege" there instead). A `FOR EACH ROW` trigger whose body wrote a table with a statement
  trigger was refused with "a row trigger ... could not be matched to its body". All of these run
  now, as they do without access control: each body is still checked with its owner's rights, and
  an administrator's trigger fired from another trigger's body runs with the rights of that
  body's owner. Thanks to Jfoxyyc for the report.
- **Access control: `INSERT ... ON CONFLICT` on a table with a trigger runs**
  ([#53](https://github.com/gizmodata/hardcharger/issues/53)). It was refused with "a trigger
  fired by MERGE INTO is not available under access control", for the administrator too, because
  DuckDB runs `ON CONFLICT`, `INSERT OR IGNORE` and `INSERT OR REPLACE` as a merge. They fire the
  table's `INSERT` triggers now, the body checked with its owner's rights as for a plain insert.
- **Access control: a merge needs only the privileges of its actions**
  ([#53](https://github.com/gizmodata/hardcharger/issues/53)). `INSERT ... ON CONFLICT DO NOTHING`
  and `INSERT OR IGNORE` needed `INSERT`, `UPDATE` and `DELETE` on the table, as every statement
  DuckDB plans as a merge did. They need `INSERT`; `DO UPDATE` and `INSERT OR REPLACE` need
  `INSERT` and `UPDATE`; `MERGE INTO` needs the privilege of each `WHEN ... THEN` action it has.
  All of them still need `SELECT` on the target's columns they read (for the conflict forms, the
  key columns). The refusal of such a write into a table with row or masking policies now says
  "MERGE (or INSERT ... ON CONFLICT)".
- The server builds against OpenSSL 4 (a certificate name is taken as `const`).
- **Web UI: the Read-only box shows the session the tab has, never only what was asked for.**
  With a session open, the box was checked whenever read-only had been asked for (the
  connection's "Read-only sessions" turned on while the tab was connected, say), even over a
  session the server had opened read-write and that still wrote. It is now checked and locked only
  once the server has said that this session is read-only; while it is being asked, it shows a
  pending state ("Confirming with the server…"), not checked. The connection's setting applies to
  sessions opened after it (a new tab, New session, a reload, a replacement for a lost session);
  an open read-write session stays read-write, and the box says so, until it is ticked. A run
  asked to be read-only on an open read-write session switches it first and runs nothing if the
  server refuses. With no session open, the box shows the tab's choice for the next one, which the
  server confirms before anything runs in it.
- **Web UI: a refused Read-only leaves the session as it was.** When the server refused to make a
  session read-only and kept it (temporary sequences: "drop them first"; a transaction with work
  in it: "commit or roll back first"; a server without read-only sessions), the UI closed the
  session: its temporary tables and settings went with it, the server's advice could not be
  followed, the tab was blocked until New session, and an open transaction was rolled back. Such a
  refusal, told apart by the server's error code and status, now leaves the session open and
  read-write, the box unchecked and usable, and shows the server's message. Only an outcome that
  is not known (no answer, the session gone, an answer that doesn't confirm it) ends the session,
  with a message that says which.
- **Web UI: signing in again to a connected server works.** Adding a server that was already
  connected (to change its settings, such as Read-only sessions) failed with "no such remote
  server" and disconnected it: the check used the connection opened through the registration the
  new one had replaced. A tab whose session was opened through the old registration now finds it
  gone and opens a new one, as the connection now asks, with a note (or, with a transaction open,
  runs nothing and says so).
- **Web UI: Upload is offered only where its session can write.** The schema browser's Upload
  button and its "Upload data…" items (on a server, a catalog, a schema) opened the upload dialog
  for a connection saved with "Read-only sessions", and the server refused the upload only after
  the form was filled in; a file dropped on a read-only tab opened a session of its own that
  could write. Each of these, and the tab's own Upload, is now unavailable when the session it
  would use is or will be opened read-only, with the reason as its tooltip ("Upload is off: this
  connection opens read-only sessions", "Upload is off in a read-only tab"); a file dragged over
  such a tab shows the reason and dropping it opens nothing. The server's refusal of an upload in
  a read-only session stays as the backstop.
- **A read-only connection could advance or set a sequence through a statement that held
  the call itself.** DuckDB evaluates the arguments of table functions while it binds a
  statement, before the read-only guard sees a plan, and the guard's screen missed what
  DuckDB binds under another statement: `EXPLAIN CALL range(nextval('s'))` and `EXPLAIN` of
  `INSERT`, `UPDATE`, `DELETE`, `MERGE`, `COPY`, `PREPARE` and `EXECUTE`; a `COPY`'s file name
  and options; what a `PIVOT` is pivoted on; `json_execute_serialized_sql()` (as a function
  and as a pragma) and `json_serialize_plan()`. Each answered `403 read_only` after the
  sequence had moved (`setval`: to a value of the reader's choice), also when the statement
  was only prepared, for the administrator and for ordinary users. All of them are now
  refused before DuckDB binds anything: the screen walks every kind of statement and refuses
  what it has no rule for, and a table function or pragma is bound only when it is on the
  server's list. In a read-only connection this also changes: a table function or pragma that
  does not exist is answered `read_only` rather than a catalog error; `EXPLAIN` of `LOAD`,
  `VACUUM`, `BEGIN`, `COMMIT`, `DEALLOCATE` and `PREPARE`, which answered a plan, is refused;
  and `EXPLAIN` of a statement that changes a catalog is refused with other words
  (`EXPLAIN of INSERT is not allowed in a read-only session`).
- **Switching a connection to read-only could silently discard uncommitted work.** Sending an
  option that changed nothing between the work and the switch (`autocommit` again with the
  value it had, as connection pools do) made the server accept the switch and roll the work
  back; the commit that followed answered success. The switch is now refused with
  `invalid_option_value` whenever the open transaction holds work, by DuckDB's own account of
  the transaction as well as the server's, and the work stays the client's to commit.
- A statement that is cancelled while a read-only connection reads the views' and macros'
  definitions is logged and recorded as cancelled, not as a read-only refusal.

### Known, not fixed in this release

A read-only connection can still advance or set a sequence through a view or macro that
someone allowed to create one has made, where the statement does not lead the server to its
definition: a view the reader holds no privilege on (the answer is `permission_denied`, after
the sequence has moved) or was granted a moment ago; a view or macro created in a DuckLake
after the connection's first statement; a view created `WITH (DEFER_BINDING)`, read through
`information_schema.columns`, `SHOW ALL TABLES`, `DESCRIBE` or the table listing; a view with a
dot in its name, quoted inside a string argument; a macro that passes its argument to a table
function; and a macro named like one of DuckDB's functions. With two attached databases, a
statement that is only prepared and moves a sequence in one of them can still leave a `COMMIT`
that answers `422` after part of the transaction was stored. Both are as in 2.13.0.

### Changed

- **The Python package downloads the server without a GitHub token**
  ([#54](https://github.com/gizmodata/hardcharger/issues/54)). `pip install hardcharger` fetches
  the release tarball from its direct download URL and checks it against the release's
  `SHA256SUMS`, so neither a token nor GitHub's API (and its limit on anonymous requests) is
  needed. A token that is refused is followed by an anonymous retry. On Linux, when GitHub
  can't be reached or refuses, the launcher takes the server from the public image
  `ghcr.io/gizmodata/hardcharger:<version>` through the registry's HTTP API, with every layer
  checked against its digest. `HARDCHARGER_INSTALL_SOURCE` (`auto`, `github`, `ghcr`) chooses;
  see the package's README and CHANGELOG. Thanks to Jfoxyyc for the report.
- CI runs the Chargewire conformance suite with `CHARGEWIRE_TEST_REQUIRE_READ_ONLY=1` (Linux,
  macOS, sanitizers, Windows): a build without read-only sessions fails its read-only
  conformance tests, which would otherwise skip.

### Added

- Tests: read-only connections as an ordinary user under access control and as the
  administrator (bind-time evaluation in every statement form that holds it, executed and
  prepared; temporary sequences; an option sent between pending work and the switch); a
  cancel that lands in the read-only screen; the CLI's `HARDCHARGER_CLIENT_READ_ONLY`
  spellings and the flag's precedence over it.

## [2.13.0] - 2026-11-14

### Added

- Server-enforced Chargewire `read_only` connections, independent of token roles, with
  one-way transitions and `read_only` / SQLSTATE `25006` refusals. Hardcharger monitoring
  queries and local timeout/tag settings remain available; access-control changes and
  administrative mutations are refused, including commands prepared before transition.
- The CLI accepts `--read-only` and `HARDCHARGER_CLIENT_READ_ONLY=true` to require a
  server-confirmed read-only session, including after reconnecting. Servers without
  support refuse the connection; ordinary connections keep their existing behavior.
- The web UI can start connections read-only or enable read-only on an existing editor
  session. The checkbox locks after server confirmation; **New session** permits a fresh
  choice. Automatic session replacement retains the restriction.

### Fixed

- Python package CI waits for an unpublished server release before scheduling its
  download tests. Published-version PRs still run them, and package publication
  continues to require every download and integration gate.

- Transaction-state refresh no longer holds the SDK engine lifetime lock while entering
  DuckDB, preventing a lock-order inversion with active-session monitoring.
- Extension validation waits for asynchronous installation to finish and downloads
  its signed replacement-test fixture after startup, with statement diagnostics.

- A failed internal transaction during statement binding rolls back and cleans up
  without invalidating the shared database. Ordinary writable connections and
  read-only-session enforcement retain their existing behavior.

- Keep parenthesized query terms intact in `EXPLAIN ANALYZE`, including unions. Built-in
  index metadata remains available in read-only sessions, including computed table names;
  attempts to move the secrets directory report `read_only` for a read-only administrator.

- Android publishes loaded notices and privacy text on the UI thread, keeping the
  document screen's lazy-list initialization on a thread with an Android looper.

### Changed

- **The `-adbc` images' Quack driver moves to 1.0.4 (was 0.1.0-alpha.11): it now reaches DuckDB
  2.0 Quack servers, and no longer DuckDB 1.5 ones.** Quack 1.x speaks Quack protocol version 3,
  the one DuckDB 2.0's `quack_serve` serves; the alpha spoke DuckDB 1.5's (version 1) and failed
  its handshake with a DuckDB 2.0 server (tried against Hardcharger 2.12.0 serving Quack). A
  connection to a DuckDB 1.5 Quack server now fails at connect (`Failed to deserialize: expected
  end of object, but found field id: 7`, from a DuckDB 1.5.6 server): move that DuckDB to 2.0, or
  keep an `-adbc` image up to 2.12.1 for it. The driver's
  [changelog](https://github.com/gizmodata/adbc-driver-quack/blob/main/CHANGELOG.md) lists what
  1.0 fixed since the alpha, among them a naive `TIMESTAMP` coming back as UTC, `TIMESTAMP_NS`
  losing its nanoseconds, and dates, times, UUIDs and intervals nested in LIST/STRUCT/MAP coming
  back NULL.
- The `-adbc` images bundle the Oracle ADBC driver 1.0.6 (was 1.0.1) and the Db2 driver 0.2.6
  (was 0.2.1), both now passing the adbc-drivers.org validation suite. Among their fixes: Oracle
  dates before 1677 or after 2262 read back exactly (`0001-01-01` came back as `1754-08-30`), a
  bound parameter stream runs every batch (only the first ran), and a Db2 `BLOB`/`CLOB` in a
  NOT NULL column keeps its first byte. Two changes to expect: both drivers refuse an unknown
  database option (`NOT_IMPLEMENTED`) where they ignored it, so a misspelt option now fails, and
  Db2 `FOR BIT DATA` columns are Arrow `binary` (were `utf8`). Oracle accounts with only a 10g
  password verifier can sign in with `adbc.oracle.allow_10g_verifier=true`. See the
  [Oracle](https://github.com/gizmodata/adbc-driver-oracle/blob/main/CHANGELOG.md) and
  [Db2](https://github.com/gizmodata/adbc-driver-db2/blob/main/CHANGELOG.md) changelogs.
- In the `-adbc` images, the Oracle, Db2 and Quack libraries export only the ADBC API, and their
  manifests in `/etc/adbc/drivers` name the entrypoints those releases document
  (`AdbcDriverOracleInit`, `AdbcDriverDb2Init`, `AdbcDriverQuackInit`; `OracleDriverInit`,
  `Db2DriverInit` and `QuackDriverInit` are still exported, and deprecated). `driver 'oracle'`,
  `'db2'` and `'quack'` load as before. Their manifests say `license = 'MIT'`, which these
  drivers have always been (the manifests said Apache-2.0), and each driver's `NOTICE` is now
  beside its `LICENSE` under `/usr/share/doc/hardcharger-adbc/`.
- The `ADBC images` workflow checks more before it publishes. Staging refuses a driver library
  that is not an ELF shared object for the architecture being built, that lacks the entrypoint
  its manifest names, or whose archive has no `LICENSE`. The smoke test opens the five
  GizmoData-built drivers through the driver manager by manifest: Hardcharger and Quack run a
  query and must report the driver version their manifest names (Quack against a Quack server
  the image's own Hardcharger starts), and GizmoSQL, Oracle and Db2, which have no server in the
  test, must load and fail with their own connection error.
- Enable Android's optimized resource shrinker so release builds optimize code and
  resource references together.

### Security

- Improve credential masking in statement logs and stored statement errors. Masking now
  reads SQL tokens, masks values before shortening long statements, and conceals the whole
  statement when its text cannot be safely read. Stored errors and captured query profiles
  are suppressed for credential-bearing statements, including prepared executions, while
  clients retain their own errors. Comment bodies and escaped literals are concealed
  conservatively; malformed URL masking now has bounded scanning cost.

## [2.12.1] - 2026-11-14

### Changed

- The web UI's JavaScript client moves from chargewire-js 2.3.5 to 2.3.6 (`ui/vendor`; the same
  files as npm's `@gizmodata/chargewire@2.3.6`). 2.3.6 fixes a session that replaces a lost one,
  or the first session on a server that was stopped, opening in the new catalog with the old
  schema after the schema and then the catalog were set. The UI's tabs were not affected (a tab
  sets catalog and schema in one step, or reads the session right after, and replaces a lost
  session itself); a test now holds that in place with the real client.
- The Python package's `[adbc]` extra requires `adbc-driver-hardcharger` 2.5.0 or newer (was
  2.4.9): `Server.connect()` then gets the driver that opens a connection in the catalog and
  schema it is given.
- The `-adbc` images bundle GizmoSQL's ADBC driver 2.0.18 (was 2.0.15): its library exports
  only the ADBC API, as the ADBC shared-library requirements ask. Nothing changes in how the
  image loads it.

### Fixed

- **A finished statement no longer answers `"state": "running"` with its result attached**
  ([#42](https://github.com/gizmodata/hardcharger/issues/42)). A statement without rows (INSERT,
  UPDATE, DELETE, `CREATE TABLE ... AS`, SET, BEGIN, COMMIT, any DDL) sent with
  `Accept: application/vnd.apache.arrow.stream`, as the drivers and the documented `curl`
  example send it, could answer `{"state":"running","result":{"kind":"update","rows_affected":1}}`:
  the server set the statement's result a moment before its state, and answered in between. It
  has been so since the first release. It showed when the machine was busy or small: about 1
  answer in 700 on four CPUs, nearly every answer on one (a one-CPU container). A client that
  reads `state` then asked once more for a statement that was over: the ADBC driver sent three
  requests for an INSERT instead of two. The result and the state are now set in one step
  (Chargewire 2.4.2), and the answer comes no later than before.
- A cancel or a statement timeout that arrived in that same moment, after the statement's
  change had been made, ended the statement as `cancelled` (with a `statement_cancelled` or
  `statement_timeout` error) although its rows were written and its answer had reported
  `rows_affected`. Such a statement is now `succeeded`: a cancellation that comes too late to
  stop the work changes nothing. A cancellation that reaches a statement while it runs stops
  it as before.
- Enable Android release code and resource optimization, preserve JNI entry points,
  and verify the optimized app and its bundled crash mappings before upload.
- Remove test-order and startup-log timing dependencies from the metrics and health
  logging integration tests.
- Tests: two test servers no longer install the spatial extension into the shared extension
  cache at the same moment, which failed on Windows when both started together on a cold cache
  ("Could not move file ... Access is denied").

## [2.12.0] - 2026-11-12

Hardcharger comes to Android for the first time, bringing the server, DuckDB and the
SQL workspace to phones and tablets. Google Play availability is coming soon; initial
builds are available through internal testing.

### Added

- **Hardcharger for Android**: run the embedded server on your device, query through
  the built-in web workspace or native SQL console, and start, stop or restart the
  server from a native dashboard. Supports Android 9 and later, ARM64 and x86_64.
- **Built-in database extensions**: DuckLake, PostgreSQL connectivity, HTTP/S3 access,
  Parquet, JSON, ICU, TPC-H and autocomplete. The Play distribution includes its native
  extensions in the app; regular local builds also support installing compatible
  signed extensions.
- **Files and connections**: import and export data through Android's document picker
  and share actions, save remote server connections, sign in with a password or browser,
  and share the local server over TLS. Credentials are protected by Android Keystore.
- **A familiar native interface**: iOS-inspired phone tabs, adaptive tablet navigation,
  light and dark appearance, searchable logs with Emoji and Plain display options,
  and the branded About screen with component versions, privacy policy and software
  notices. Tablet navigation supports short windows and larger text.
- **Automatic resource limits**: memory defaults to 30% of device RAM, bounded to
  256–4096 MB, and threads default to one per core. Presets and custom limits are
  available in Settings.
- **Android release artifacts**: a signed Android App Bundle accompanies the desktop
  and server downloads, with checksums and source metadata. The combined release
  pipeline builds and tests both Android architectures and prepares an internal
  Google Play draft for review.

## [2.11.0] - 2026-11-12

### Added

- SQL Monitor has clickable sort headers, including longest elapsed time first, and a
  Reset sorting control. The default is start time descending, using queue time while
  waiting; the selected sort stays in effect across monitor refreshes.

- **Homebrew.** `brew install gizmodata/tap/hardcharger` installs `hardcharger-server` and the
  `hardcharger` CLI on macOS 15+ (Apple silicon) and Linux (x86-64 and arm64), and
  `brew install --cask gizmodata/tap/hardcharger-desktop` installs the desktop app on macOS.
  Each release updates both: the release run bumps them in
  [gizmodata/homebrew-tap](https://github.com/gizmodata/homebrew-tap) from the release's
  `SHA256SUMS`, and nothing is pushed there until `brew install` and `brew test` (a server
  started and queried through the CLI) passed on macOS and on both Linux architectures.

### Changed

- Update Chargewire C++ to 2.4.1 and the vendored JavaScript client to 2.3.5: deferred
  session options and empty transactions no longer wake a stopped cluster, and a new
  browser connection can recover once from a cached token revoked by a cluster Stop.
- Update zlib to 1.4 with upstream security and correctness fixes, and CRoaring to 5.5.5
  for the iOS and ThreadSanitizer extension builds. Refresh dependency checksums and notices.
- Update the desktop single-instance plugin to 2.5.5 for shutdown/startup race fixes,
  and require ADBC driver 2.4.9 or newer in Python's optional client extra.
- Refresh compatible UI and desktop JavaScript dependencies. Override the lint tools'
  transitive minimatch to 11.0.8 to address its glob-expansion denial-of-service advisory.

### Fixed

- Access-control metadata follows table/view renames and schema cascade drops, including
  administrator and prepared statements. New objects cannot inherit stale grants from a
  previous object of the same name. `DROP USER` and `DROP ROLE` disregard stale ownership
  only when the object is confirmed absent in an attached catalog.
- Catalog spelling suggestions no longer disclose hidden object names to ordinary RBAC
  users or catalog-restricted sessions.
- Query profiles format estimated row counts with thousands separators, including large
  integer estimates. Operator times now have gradient data bars colored by relative
  duration, a slowest-first order, collapsible small subtrees, and large estimate-error
  indicators. Operator times use aligned decimal points and consistent millisecond
  precision. The timing summary also aligns elapsed decimals, retaining sub-0.01 ms
  indicators and separating live-status labels. Query-detail headers fit phone widths.

## [2.10.0] - 2026-11-07

The server is unchanged; this release is for the CLI, the web UI and the Python package (lazy
connect to a stopped auto-resume server).

### Added

- **The CLI no longer starts a stopped GizmoData Cloud cluster unless you run SQL** (Chargewire 2.4.0
  lazy connect). When the server's discovery says it is stopped (`"state": "stopped"`, from
  GizmoData Cloud's auto-resume holder), `hardcharger` connects without signing in or opening a
  session, and says so: "The server is stopped; it starts when you run the first statement." The
  banner, the prompt, tab completion and `.show` send nothing more. The first statement (or dot
  command that reads the server, such as `.tables`) signs in, opens the session, runs the
  `--session-tag` / `--query-tag` SETs and then runs; a wrong password is reported by that
  statement, as connecting would have reported it. A server that is serving is connected to as
  before.
- The CLI's User-Agent names its version (`hardcharger-client/<version>`), so session lists such as
  GizmoData Cloud's Activity card can tell which client it is.

### Changed

- Update Chargewire to 2.4.0. Its C++ client never signs in to close or cancel: exiting the CLI, or
  pressing Ctrl-C, late in a token's life no longer signs in again first (which started a stopped
  auto-resume cluster for nobody, or undid a person's Stop).
- Update the web UI's JavaScript client to chargewire-js 2.3.4: lazy connect to a stopped server, and
  closes, cancels and a transaction's clean-up that never sign in. Leaving the page no longer sends a
  session DELETE for a connection that never opened a session.

### Fixed

- Read CLI progress-test terminal output through completion with a bounded, sanitizer-scaled timeout, including on loaded macOS CI hosts.
- Retry transient Apple timestamp-service failures with bounded exponential backoff when signing macOS server, CLI and desktop artifacts, retaining mandatory signature and notarization checks.
- Reuse a successful release's tested artifacts on main when sanitizer dependency cache warm-up was deliberately skipped, instead of repeating the native build matrix.

## [2.9.0] - 2026-11-06

### Added

- Change an editor tab’s connection from its toolbar while preserving its SQL, name and row limit. Switching starts a fresh session and clears server-specific state; running queries and open transactions lock the selector.

- Format SQL in the editor with Alt+Shift+F or its context menu, including selections and Undo. Query details offer Formatted/Original views and copy the selected view.
- Open the exact execution's SQL details and profile from query results or script messages, including remote servers, without rerunning SQL.
- Live estimated query progress in the Web UI and interactive CLI, with distinct execution and result-receiving states. Redirected and quiet CLI output stays clean.
- Detect TPC-H/TPC-DS tables and offer all 22/99 benchmark queries in new editor tabs.
- Expose 14 operational startup settings in SQL and Server Configuration, covering result limits and defaults, listeners, Web UI, metrics and guard flags. Infrastructure settings remain administrator-only.
- SQL Monitor shows Internal/Monitoring badges and expandable query tags, searchable by tag name and value. Explicit producer tags classify generated queries; independent include toggles reveal overlapping categories.

### Fixed

- Give the editor context menu an opaque, theme-aware surface even when it overlaps results.
- Resolve bound file paths before storage authorization, including every prepared execution, preserving location grants and sensitive-file guards.
- Update Chargewire to 2.3.0 for connection reuse, efficient C++ result reads, bounded progress observation and TLS certificate/key/CA reload without a restart. Update the JavaScript client to 2.3.0.


## [2.8.0] - 2026-11-05

### Added

- **The CLI waits for a server that is resuming.** A stopped server starting again, such as a
  GizmoData Cloud cluster with auto-resume, answers `server_resuming` (503 with `Retry-After`,
  Chargewire 2.2.0 §11.2) while it starts. The CLI sends the sign-in, the session and the
  statement again as the server asks, and shows where it stands while it waits: a countdown in a
  terminal (`The server is resuming (…): retrying in 4 s, 0:21 so far. Ctrl-C stops waiting.`), a
  line per answer in a log, nothing with `--quiet`. Ctrl-C stops waiting within a second.
  `--resume-timeout SECONDS` (`HARDCHARGER_RESUME_TIMEOUT`) sets how long, 600 by default; `0`
  reports the first answer.
- **The web UI waits for a remote server that is resuming.** Signing in to a remote, or opening a
  session on one, while its GizmoData Cloud holder answers `server_resuming` waits as the
  server asks instead of failing: the Add a server dialog shows a countdown (`The server is
  resuming (…): retrying in 4 s, 0:21 so far.`) with **Stop waiting**, and the server's row in
  the tree shows `resuming… 0:21` while one of its sessions waits. Each saved connection has a
  **Resume timeout** (600 s by default, 0 not to wait). The UI's client is chargewire-js 2.2.1.

- **A GizmoData Cloud host needs no port.** A `hardcharger://` URI, or `--host`, naming
  `gizmodata.com` or a `*.gizmodata.com` host without a port connects on 443, where GizmoData
  Cloud's clusters answer, instead of 31337; an explicit port (or `HARDCHARGER_PORT`) still wins.
  The web UI's and the desktop app's server forms switch Port to 443 when such a host is typed or
  pasted, until a port is typed. The Hardcharger drivers (hardcharger-adbc, hardcharger-jdbc,
  hardcharger-js, hardcharger-odbc-driver) do the same in their releases alongside 2.8.0.

### Changed

- **The dialog for other servers is "Add a Hardcharger server"**, its button too, so nobody takes
  it for a general one: and a server that isn't Hardcharger is refused saying that only
  Hardcharger servers can be added (not GizmoSQL or other Flight SQL servers).
- Chargewire 2.2.3: `server_resuming` (2.2.0, §11.2) and the C++ client's wait for it, with a progress
  callback; the tables listing and idle-in-transaction fixes above.

### Fixed

- **Table listings showed DuckDB's internal catalog.** In 2.7.0 the tables metadata
  (`GET /chargewire/v1/metadata/tables`, which ADBC's `GetObjects`, JDBC's `getTables`, BI tools'
  table browsers and the CLI's `.tables` use) also listed the `system` catalog's internal views:
  `information_schema`, `pg_catalog` and the `duckdb_*` views. Chargewire 2.1.0 had built the
  listing from `duckdb_tables()` and `duckdb_views()`, to name nested schemas by their path,
  without the `internal` filter that `information_schema.tables` applies. It matches
  `information_schema.tables` again (Chargewire 2.2.3).
- **A session evicted as idle while it held a transaction open now says so** (#29). When
  `session_idle_timeout` evicted a session that had run SQL `BEGIN`, its next request got
  `session_not_found`, which doesn't say a transaction was rolled back, and a client that opens
  a new session could run its next statement there alone, in autocommit, without the
  transaction's earlier statements. Such a session now ends with `session_ended`, reason
  `idle_in_transaction`, as the idle-in-transaction timeout ends one, and instrumentation
  records `stop_reason` `idle_in_transaction`. A session with no transaction open still gets
  `session_not_found`. Since 2.7.0 the sweep also evicts a session whose client stopped
  polling a running statement, so this happened more often (Chargewire 2.2.3).
- **The CLI signs in again after a server restart.** A server restarted without a fixed secret
  key signs tokens with a new key, so the CLI's token was refused and it failed with "a valid access
  token is required". It now signs in again with the password or client certificate it has and
  sends the refused request once more (it never ran); a refusal with a reason (revoked, credentials
  changed) is still reported for the person to act on.
- **The CLI refuses a value it can't use instead of replacing it with the default.** A negative
  `--resume-timeout`, or a `HARDCHARGER_RESUME_TIMEOUT` or `HARDCHARGER_RESULT_PARTITIONS` that
  isn't a whole number, is an error at startup; they used to fall back to 600 and 8 silently. A
  session ended for an idle transaction is described in words in the CLI's warning.
- **A session read right after `BEGIN` could still say "no transaction".** A statement without
  rows answered on the streamed path (as the CLI, the web UI and the drivers ask) was answered
  before the server recorded what it did to the transaction, so a read of the session at once
  could see `BEGIN` still "none" and `COMMIT` still "open"; a client deciding from it whether a lost
  session's statement may run again could run it alone after a `BEGIN`. The server now records it
  first (Chargewire 2.2.3). The CLI and the web UI also no longer trust a "none" read right after a
  statement that may open a transaction, for servers before 2.8.0: only a read after one that ends
  it clears that. Found by this release's own test on a CI runner; tests reproduce it with a
  planted delay and with a stand-in that answers stale reads.
- **After USE or SET, a lost session's statement is not run again on a new one.** The CLI and the
  web UI open a new session when the server no longer has theirs, and ran the statement there when
  no transaction was open; but a new session starts without what `USE`, `SET`, `RESET` or `PRAGMA`
  set, so `USE other; INSERT INTO t …` could insert into `main.t` instead of `other.t`, with no
  error. They now refuse and say why (run `USE`/`SET` again, then the statement).
- **A new tab's editor no longer takes focus from the search box.** When a new tab's editor
  finished getting ready, the page moved focus to it even if the person had already clicked into
  another field, so a search typed right after opening a tab could land in the SQL editor. Focus
  the page moves by itself now never leaves a field the person is typing in.
- **A missing catalog or schema set in a transaction no longer aborts it.** Setting the session's
  catalog or schema (a client's connection option) to one that doesn't exist, inside a
  transaction, aborted the transaction and answered only "transaction is aborted"; it is now that
  option's error, naming it, and the transaction stays open (Chargewire 2.2.3).
- **The CLI connects over TLS to a fully qualified host name** (one written with its final dot,
  `db.example.com.`); every such connection failed the certificate check (Chargewire 2.2.3).
- **Previewing a table of the log or instrumentation catalog works.** The web UI opened the
  preview's tab in the table's catalog, and the server never makes its own catalogs (catalog
  logging's, instrumentation's) a session's catalog, so the preview failed with "Permission Denied"
  before it ran. The tab now stays in its own catalog and runs the preview, which names the
  catalog, with a note saying why; asking a tab to use such a catalog says the same and leaves the
  pickers where they were. Works with servers of any version.
- **The web UI no longer lists DuckDB's own `system` catalog** in the schema browser or a tab's
  Catalog picker. It held nothing to browse (its `information_schema` and `pg_catalog` views are
  the engine's internal ones, which no listing shows) and read as if it were part of the user's
  data. Those views are still queried by name (`SELECT * FROM information_schema.tables`).
- **The CLI ran a statement again after losing a session that held a transaction open.**
  When the server no longer had the session (an idle eviction, or a restart), the CLI opened a
  new one and ran the statement there, so after `BEGIN; INSERT …;` and a restart, the next
  `INSERT` committed alone while the earlier one was rolled back. It now runs a statement again
  only when it knows the old session held no transaction (it reads the session's state after
  statements that can open or end one), and otherwise says the transaction was rolled back
  and that the statement was not run. The web UI already did; the drivers' releases alongside 2.8.0
  (chargewire-js, chargewire-adbc, chargewire-jdbc) do too, and chargewire-odbc never runs a
  statement again.


## [2.7.0] - 2026-11-04

### Added

- **`idle_in_transaction_session_timeout`, as PostgreSQL has it
  ([#26](https://github.com/gizmodata/hardcharger/issues/26)).** A session that holds a
  transaction open (`BEGIN`, or autocommit off) with nothing running and no request for this
  many seconds is ended, within 5 s, and its transaction rolled back; its next request gets
  `session_ended` with the new reason `idle_in_transaction`, and the instrumentation sessions
  table records `stop_reason` `idle_in_transaction`. Off (0) by default. A startup option
  (`idle_in_transaction_session_timeout` in the configuration file,
  `--idle-in-transaction-session-timeout`, `HARDCHARGER_IDLE_IN_TRANSACTION_SESSION_TIMEOUT`),
  and at runtime `SET hardcharger.idle_in_transaction_session_timeout` for one session or
  `SET GLOBAL` (administrators) for every session that hasn't set its own. The session document
  shows a session's limit as `idle_in_transaction_timeout_s`. The web UI stays signed in when
  one of its tabs' sessions ends this way; the statement that finds the session gone shows the
  server's message.

- **Table functions for users: the `EXECUTE` privilege**
  ([#24](https://github.com/gizmodata/hardcharger/issues/24)). Under access control a table
  function that reads no table and no file is every user's, one that reads files goes through
  the storage privileges, and any other, an extension's say, was the administrator's. `GRANT
  EXECUTE ON TABLE FUNCTION read_hl7 TO analyst` opens one to a role, and the grant declares which
  arguments name the files it reads, `(PATH ARGUMENT 2)`, `(PATH ARGUMENTS 1, 2)` or
  `(PATH PARAMETER files)`: their values are checked against the storage privileges (`READ
  FILESYSTEM`, `READ OBJECT STORAGE`, `READ HTTP`, `ON LOCATION`) as written, before DuckDB opens
  them, and again as bound; a computed path is refused. A table macro an administrator wraps
  around the function works for the grantee. The grant is refused on a function every user may
  call already, on one the storage privileges check, and on the ones that stay the
  administrator's (`hardcharger_*()`, `query()`, `duckdb_secrets()`, `checkpoint()`, the engine's
  internals). `EXECUTE` is never part of `GRANT ALL`; `hardcharger_grants()`,
  `hardcharger_effective_privileges()` and `SHOW GRANTS` list it as `TABLE FUNCTION`, with the
  declared path arguments where `SELECT` lists columns. A refusal of an ungranted function now
  names the grant.

- **Nested schemas (DuckDB 2.0) under access control**
  ([#19](https://github.com/gizmodata/hardcharger/issues/19)). `CREATE SCHEMA` and `DROP SCHEMA`
  are granted `ON SCHEMA` as well as `ON CATALOG`: `CREATE SCHEMA sales.child` needs `CREATE
  SCHEMA` on `sales` (granted on it or its catalog, or owning `sales`), the creator owns the
  child, and `GRANT ALL ON SCHEMA` includes both. The owner of a schema may drop the schemas
  nested in it; `DROP SCHEMA ... CASCADE` needs the right to drop every schema below. A grant
  on `sales.payroll` covers `sales.payroll.*` and nothing alike (not `hr.payroll`, not the
  top-level `"sales.payroll"`), and one on `sales` covers its children, as before, now with
  regression tests. The access-control guide documents it.

- **Types for users: the `CREATE TYPE` and `DROP TYPE` privileges**
  ([#18](https://github.com/gizmodata/hardcharger/issues/18)). Under access control,
  `GRANT CREATE TYPE, DROP TYPE ON SCHEMA s TO r` (or `ON CATALOG`) lets a role create and drop
  enums, structs and type aliases there; replacing one needs both, a schema's owner holds them,
  and `GRANT ALL` and a tenant's admin role include them. An enum made from a query reads with its
  creator's rights. So that a user's type can't change what anyone else's SQL means, these stay the
  administrator's: temporary types; a built-in or extension type's name (`integer`, `json`: DuckDB
  finds a schema's type first); a name that a view, a macro, a trigger, a row or masking policy, or
  a column default or `CHECK` constraint resolves to another type; and dropping or replacing a type
  one of those names. (A table's columns copy their type, so they pin nothing.) `duckdb_types()`
  lists a user's own schemas' types and the built-in ones, and `COMMENT ON TYPE` needs `DROP TYPE`
  on the schema.

- **Triggers for users: the `CREATE TRIGGER` and `DROP TRIGGER` privileges**
  ([#17](https://github.com/gizmodata/hardcharger/issues/17)). `GRANT CREATE TRIGGER, DROP TRIGGER
  ON SCHEMA s TO r` (or `ON CATALOG`) lets a role create triggers on the tables it owns and drop
  them (the owner always may). A user's trigger runs with its **owner's** rights, whoever writes
  the table: DuckDB binds a trigger's body into the statement that fires it, and Hardcharger finds
  the body in that plan and checks it, and applies row and masking policies, as the owner. A
  writer who may only `INSERT` still fires a trigger that writes the owner's log table, and an
  administrator's write lends the body no administrator rights: a body its owner may not run
  refuses the write, naming the trigger and its owner. An administrator's trigger keeps running
  with the writer's rights, as before. A body may call only what its creator may (no `query()`,
  files beyond the creator's storage privileges), the functions it calls are pinned against users'
  macros like a view's, and `duckdb_triggers()` lists the triggers of the tables a user may access.

- **Other servers in the web UI.** The schema browser's root is now a list of servers: this
  server first (with the admin pages, as before), then the Hardcharger servers you add with
  **Add a server**, one page with everything on it: your saved connections to pick from (also
  from the Display name field), the display name, Host and Port (31337 by default; pasting a
  `hardcharger://`, `chargewire://`, `jdbc:hardcharger://` or `https://` URI fills them, and a
  user name in it), the user name and password (a scoped token signs in as user `token` with
  the token as the password; SSO to another server isn't supported yet and says so), **Use TLS**
  and **Trust this server's certificate** (the certificate's fingerprint, subject, issuer and
  expiry shown inline before it is pinned), a query timeout for that server's statements, and
  **Save connection for later**. Errors show under the field they concern (unreachable, not a
  Hardcharger server, wrong credentials, certificate untrusted or changed). Each server shows a
  lock beside its name: green when its certificate was verified against trusted roots, amber
  when you trusted it by its SHA-256 fingerprint, red and open for plain HTTP. The schema
  browser, its search, autocomplete, previews, uploads and editor tabs then work on that server
  (a tab is bound to one server, shown on the tab; **New tab on…** picks it). Saved connections
  are kept in the browser (address, trust, user name, timeout; never a password); sign-ins last
  for the tab only. **Remember password** keeps a password in the operating system's keychain in
  the desktop app; in a browser it stays off, since browser storage is no place for one. A browser can't reach a second server
  itself (Chargewire's CORS allow-list is exact by design), so the server serving the UI relays
  the remote's Chargewire requests under `/ui/v1/remotes/<id>/chargewire/...`, streaming
  results and uploads both ways; `web_ui_remote_servers: false` turns the relay off.

- **`hardcharger ui`: the web UI on its own.** The command-line client serves the same web UI
  (and the relay) on a port of its own, with no engine behind it, and opens it in the browser:
  the UI then opens on Add a server and works with the servers you add. `--listen HOST:PORT`
  (default `127.0.0.1:0`, a free loopback port), `--no-open`, `--tls-cert`/`--tls-key` to serve
  HTTPS for others, and `--allow-plaintext` before it will serve plain HTTP on an address
  other computers can reach. A client built without the UI says so and exits with code 2.

- Desktop: **Open SQL workspace** no longer needs the local server. With it stopped, the app
  starts `hardcharger ui` on a loopback port, opens the workspace on it with the remote servers
  you saved in **Settings › Remote servers** (the same Host, Port, Use TLS and Trust fields as
  the workspace's Add a server dialog), and stops it when the workspace closes. With the server
  running, the workspace opens on it as before, with the same saved servers listed. Remember
  password in the workspace stores the password in the keychain (macOS Keychain, Windows
  Credential Manager, the Secret Service), keyed by the saved connection, and forgets it with the
  connection; the workspace window gets only those three keychain commands, on its own origin
  ([#20](https://github.com/gizmodata/hardcharger/issues/20)).

- Web UI: nested schemas (DuckDB 2.0's `CREATE SCHEMA a.b`) show as a tree under their parent,
  a top-level schema whose name holds a dot (`"x.y"`) as its own node, and double-click or drag
  inserts the full path, each part quoted as SQL needs; the search finds tables under their
  path ([#19](https://github.com/gizmodata/hardcharger/issues/19)).

- `stop_on_stdin_close`: the server stops, as the first stop signal would (draining under
  `graceful_shutdown`), when its standard input reaches its end. A parent process that starts
  the server with its stdin on a pipe and holds the other end then stops the server by
  going away, however it goes: the kernel closes the pipe. Off by default, since a server
  started with stdin on `/dev/null` would otherwise stop at once.

### Changed

- **A dead client's running write no longer keeps its session, and the write's open
  transaction, alive ([#26](https://github.com/gizmodata/hardcharger/issues/26)).** A
  replication loader's pod was killed at its deadline mid-`MERGE`; the server ran the `MERGE`
  to its end 9 hours later and then kept the session, `idle_in_transaction` with the
  uncommitted staging table, for 20+ hours, and every later run failed with "Catalog
  write-write conflict on create" until an administrator ran `KILL SESSION`. A running
  statement kept the session out of the idle sweep's reach. Now a request waiting on a
  statement (`Prefer: wait`), a read of a result, a bulk ingest in progress or an unexpired
  retained result keeps a session; a statement that runs with nobody waiting on it or reading
  it does not. So with `session_idle_timeout` 900 (the default) a client that vanished
  mid-write loses its session 15 minutes later: the statement is cancelled (`cancel_reason`
  `session_closed`) and its transaction rolled back, while a client whose connection blipped
  and that polls its statement within the window keeps everything. A client that polls a long
  statement less often than `session_idle_timeout` loses its session; with
  `session_idle_timeout` 0 a dead client's session and transaction still live until the server
  restarts, which the option now says. The instrumentation sessions table records an idle
  eviction's `stop_reason` as `idle` (it was `closed`).

- The web UI uses the JavaScript client `@gizmodata/chargewire` 2.1.0. After the server ends a
  session for an idle transaction, the client replaces it, and the statement that found it ended
  fails instead of running again in autocommit on the new session: it would have committed on its
  own while the transaction's earlier statements had been rolled back.

- **Chargewire 2.1.0.** Its changes are the ones above: a running statement keeps an idle
  session only while a request waits on it or reads it (spec §5.7), the idle-in-transaction
  timeout with the session document's `idle_in_transaction_timeout_s` and the
  `idle_in_transaction` reason (§5.6), nested schemas named by their path in metadata (§10),
  and the C++ SDK's `ServerOptions::app_endpoints`, an application's own endpoints beside the
  protocol's on the same listener with streamed request and response bodies (the web UI's
  relay is one; `GET /ui/v1/app` tells the UI what serves it: `local_server`,
  `remote_servers`, `version`). Protocol version 1 is unchanged.

- Chargewire metadata (`db-schemas`, `tables`, the keys, the per-field
  `ARROW:FLIGHT:SQL:DB_SCHEMA_NAME`) names a nested schema by its path, `sales.payroll`, a part
  quoted when it contains a dot or a double quote (`"sales.payroll"` is a top-level schema of
  that name), and the schema filters match that text (Chargewire spec §10). Top-level schemas
  without a dot in their name are listed as before. `hardcharger_grants()`,
  `hardcharger_policies()` and `hardcharger_effective_privileges()` write `schema_name` the same
  way; `SHOW GRANTS` already did. The CLI's `.tables` reads the new form.

- `parquet_full_metadata()` and `read_single_parquet_file()` read files: under access control
  they go through the storage privileges like `parquet_metadata()`, instead of staying the
  administrator's.

- The refusal of a macro named like a function a view, policy or macro calls now names triggers
  too ("would change what a view, a trigger, a row or masking policy, or a macro one of them uses
  computes"), and `CREATE TEMP TYPE` by a user says "creating temporary types needs an
  administrator" instead of "creating types needs an administrator".

### Fixed

- Desktop app: confirmations and questions in the SQL workspace did nothing. The workspace's
  webview has no `window.confirm`, `prompt` or `alert` (confirm answers "no" at once), so
  deleting a saved query or folder, closing a tab with unsaved text, ending a session with an
  open transaction, and (new in 2.7.0) removing or renaming a remote server were silently
  refused, and "this browser can't keep saved queries" never showed. They now ask in the page,
  with the app's own dialogs (Enter confirms, Esc cancels), in the desktop app and browsers alike.
  ESLint refuses the native dialogs, and the e2e suite makes them throw, so they can't come back.
- Web UI: a remote server the desktop app handed over (its Settings > Remote servers) came back
  after you removed it, at the next load. A removal sticks now (until you add that server again),
  and in the desktop app removing or renaming a server in the workspace changes Settings > Remote
  servers too.
- Web UI: editing a saved connection's address in Add a server made a second entry with the same
  name, one of them "not signed in" beside a tab on the other that worked. The edited connection
  is updated instead, and two servers that do share a name show their addresses.
- **The CLI printed GEOMETRY and BLOB columns as raw bytes
  ([#22](https://github.com/gizmodata/hardcharger/issues/22)).** A `GEOMETRY` value's WKB went
  straight to stdout in every output mode, as `blob`: control characters in the table, raw bytes
  in the CSV, and `--json` output that was neither valid JSON nor valid UTF-8 (the docs' example
  runner crashed decoding it). `GEOMETRY` now prints as Well-Known Text, exactly as DuckDB's
  `ST_AsText` writes it and as the web UI shows it since 2.5.0 (the two share one number
  format: `POINT (1e+20 -1e-07)`, `POINT Z EMPTY`, `MULTIPOINT (1 2, 3 4)`), with the column's
  type named `GEOMETRY` or `GEOMETRY('EPSG:4326')` in the table and box headers and in
  `.describe`. A `BLOB` prints as DuckDB's CLI prints it, printable ASCII as is and every other
  byte as `\xHH`, so every mode's output is valid UTF-8 and the JSON modes valid JSON.
  Geometries and blobs inside lists, structs and maps print the same way (`[POINT (1 2), NULL]`,
  `{'g': POINT (1 2)}`). A value that isn't well-formed WKB prints a marker (`[invalid WKB: ends
  early]`) instead of stopping the result.

- **The CLI printed an ENUM as its Arrow dictionary and index.** An ENUM column arrives as an
  Arrow dictionary, and every output mode printed Arrow's own text for it (`["low","high"][1]`,
  and `dictionary<values=string, ...>` in the headers) instead of the value. It now prints the
  value (`high`), as DuckDB's CLI does, inside lists, structs and maps too (`[low, NULL]`,
  `{'m': low}`), and names the type `ENUM('low', 'high')` as DuckDB's `DESCRIBE` spells it.
  Nested types in the `box` and `table` headers now read as DuckDB writes them (`bigint[]`,
  `struct(m varchar)`, `map(varchar, bigint)`) instead of Arrow's `list<l: ...>`.

- Access control and nested schemas ([#19](https://github.com/gizmodata/hardcharger/issues/19)):
  - `GRANT SELECT ON sales.payroll.salaries TO r` read `sales` as a catalog and failed with
    "does not exist", although `SELECT * FROM sales.payroll.salaries` works. `GRANT`, `REVOKE`,
    the row and masking policy statements, `ALTER ... OWNER TO` and `GRANT USAGE ON SEQUENCE` now
    read a name the way DuckDB binds it (a catalog first, else a schema path of the session's
    catalog), and a name that reads both ways is refused rather than guessed.
  - `duckdb_tables()`, `duckdb_schemas()`, `duckdb_columns()`, `information_schema` and the
    drivers' metadata calls left out the nested objects a user may see: a user holding `SELECT ON
    SCHEMA sales` saw `sales.orders` but not `sales.payroll.salaries`, which it can read. The
    listings now match a schema's whole path (DuckDB's listings carry the leaf name and the
    schema's oid).
  - `hardcharger_grants()` showed the nested `sales.payroll` and the top-level `"sales.payroll"`
    both as `sales.payroll`.
  - The guards that keep a user's macro or sequence from replacing one a view, a policy or a
    table default uses compared a macro in a nested schema by its leaf name only
    (`tools.inner.m` as `inner.m`); they read the whole path now, and the quoted-dot and
    same-leaf twins are tested.

- Web UI: a query that returned no rows failed with "Cannot read properties of undefined
  (reading 'byteLength')" when a column was a LIST (or a LIST of STRUCTs): apache-arrow makes
  one empty batch of a stream with a schema and no record batches, and the byte counts of
  both the client (chargewire-js) and the page's own result limit walked into the LIST's
  missing child. It reads as 0 rows now
  ([#23](https://github.com/gizmodata/hardcharger/issues/23)).

- Web UI: an editor tab whose session the server ended because its transaction sat idle past
  `idle_in_transaction_session_timeout` says so (the transaction was rolled back; the next run
  starts a new session) instead of staying dead: chargewire-js treats `session_ended` with
  reason `idle_in_transaction` like a session the server no longer has.

- Desktop: the local server could outlive the app ([#28](https://github.com/gizmodata/hardcharger/issues/28)).
  Quitting from the Dock, an AppleScript `quit`, a logout or a shutdown end the app through
  macOS's own terminate path, which never reached the app's exit handler, so the server
  kept running (one held port 31337 for 46 minutes after a quit). The app now stops the
  server on that path too, before the termination goes on; its stop waits until the server
  process is actually gone, asking it to stop now after 12 s and ending it after 45 s more,
  with each step noted in Logs; the server is started with `stop_on_stdin_close` on a pipe
  the app holds, so a crash or a kill of the app stops the server as well; and a server an
  earlier run left behind is named on the Local server page with a **Stop it** button, and
  Start's refusal names it instead of "port already in use".

## [2.6.0] - 2026-11-04

### Added

- `hardcharger-server --verify-credentials`: a one-shot decision on a credential, made with the
  server's own sign-in code and configuration and nothing written anywhere. With the server's
  usual configuration (the administrator, the access-control store, the token keys, the secret
  key) it reads one JSON object on stdin, exactly what a client sends to
  `/chargewire/v1/auth/token` (a password grant, a scoped token as the password of user `token`,
  or a `token_exchange` grant), prints one JSON line on stdout (`verified`, `user`, `role`,
  `method`, `would_provision`, or `reason` and `message`) and exits 0 verified, 1 refused, 2 bad
  input, 3 undecided (the store unreachable or not initialized, or belonging to another cluster;
  a configuration problem). The store is opened read-only: never claimed, created, upgraded or
  written, a user `token_auto_provision_users` would create included (`would_provision: true`).
  For a control plane that must know whether a credential would sign in before it starts a
  stopped server (GizmoData Cloud's auto-resume), without holding a copy of the store's
  credentials. Logs go to stderr whatever `log_file` says; the credential is never printed.

### Fixed

- Flaky tests from the 2.5.0 release gate, each fixed rather than re-run:
  - The desktop test `network_listener_credentials_and_tls_with_real_server` (macOS arm64)
    reserved a free port and released it, and a test running alongside took the port before
    the server bound it ("Port 49228 is already in use"). The real-server tests now pick
    another port when that happens.
  - Three iOS UI tests ran into a slow CI simulator:
    - `testShareOnLocalNetworkServesTLSOnTheLAN` gave the web UI 30 s to open, and a passing
      gate measured it at about 25 s; the web UI now gets 90 s.
    - `testSplashThenWebUIRunsSelect42` checked the splash's bull without waiting and found
      the splash already gone; it now waits, and the splash stays up 10 s.
    - `testAccessibilityAudit` fails on any issue the audit finds, but an audit that can't
      finish in time (`Code=-56`) now runs again, twice at most.

## [2.5.0] - 2026-11-03

### Added

- **Macros for users: the `CREATE MACRO` and `DROP MACRO` privileges.** Under access control,
  `GRANT CREATE MACRO, DROP MACRO ON SCHEMA tools TO analyst` (or `ON CATALOG`) lets a role create
  and drop scalar and table macros there; replacing one needs both, and a schema's owner holds
  them. Until now only the administrator could create a macro. Anyone may call one: DuckDB expands
  a macro into the statement that calls it, so its body is checked as part of that statement,
  with the caller's rights. So that a user's macro can't change what anyone else's SQL computes,
  Hardcharger refuses, to everyone but the administrator: temporary macros (a session's macro is
  found first, also inside views that read with their owners' rights); the name of a built-in
  function or of one an extension autoloads (`lower`, `read_csv`, `st_area`); replacing, or
  standing in for, a function that a view, a row or masking policy, or a macro one of them uses
  calls; and a body that calls what its creator may not (`query()`, `query_table()`, files, URLs
  or object storage beyond their system privileges). `GRANT ALL ON SCHEMA` and `ON CATALOG` now
  include both (grants made before keep what they were), and so do a tenant's `tenant_admin`
  grants. Tokens with `catalog_access` rules still create no macros.
- `UPDATE EXTENSIONS` runs for a user with the `MANAGE EXTENSIONS` system privilege; it was
  refused to everyone but the administrator.
- **Sequences: the `USAGE`, `CREATE SEQUENCE` and `DROP SEQUENCE` privileges.** `GRANT USAGE ON
  SEQUENCE app.ids` (or `ON SCHEMA` / `ON CATALOG`) lets a role call `nextval()` and `currval()`;
  `GRANT CREATE SEQUENCE, DROP SEQUENCE ON SCHEMA app` lets it create and drop sequences there
  (replacing one needs both), and `setval()`, which resets a sequence, needs `DROP SEQUENCE`. A
  schema's owner holds all three. A table's own column default is part of writing the table:
  `INSERT` on `app.orders` covers the sequence its `id DEFAULT nextval('app.ids')` advances, also
  through `VALUES (DEFAULT)`, so ordinary inserts need no new grant; writing such a default
  (`CREATE TABLE`, temporary tables included, and `ALTER TABLE ... DEFAULT`) needs `USAGE` on the
  sequence. Inside a view the view owner's `USAGE` counts; inside a macro, the caller's. A user may
  not create (or replace) a sequence whose name a table default, a view or a macro gives
  `nextval()`, since it would hand out that sequence's numbers instead. `duckdb_sequences()` (and
  the views over it) lists only the sequences a user may use or drop. `GRANT ALL ON SCHEMA` and `ON
  CATALOG`, and a tenant's `tenant_admin` grants, include the three; grants made before keep what
  they were.
- **`COMMENT ON` for users.** What may change an object may describe it: a table, a column of one
  or an index on one with `ALTER TABLE` (its owner holds it), a view or a column of one with `ALTER
  VIEW`, a sequence with `DROP SEQUENCE` and a macro with `DROP MACRO` on its schema. Until now only
  the administrator could comment. Types stay the administrator's.
- **`ANALYZE` and `VACUUM` for users: the `MAINTAIN` privilege**, as in PostgreSQL 17. `GRANT
  MAINTAIN ON app.events` (or `ON SCHEMA` / `ON CATALOG`) lets a role run `ANALYZE` and `VACUUM`
  of the table and nothing else (no `SELECT`, no writes); a table's owner holds it, and `GRANT ALL`
  now includes it (grants made before keep what they were). `ANALYZE` or `VACUUM` with no table
  stays the administrator's, since it would touch tables the user can't see. Both were refused to
  every user until now.
- **Web UI: a link can start the browser sign-in (`/ui/?sign_in=browser`).** The sign-in page
  then goes straight to the identity provider, as if **Sign in with <provider>** had been
  clicked, so someone arriving from GizmoData Cloud's **Connect** no longer clicks it first
  (gizmodata/hardcharger#16). It starts once, only when the server offers browser sign-in,
  nobody is signed in and the page isn't the way back from a flow. The parameter leaves the
  address bar before the flow starts, so a reload, Back or a failed sign-in can't loop back to
  the provider, and a failure shows the sign-in page with the reason, as a failed click does.
- Web UI: GEOMETRY columns show as WKT (`POINT (-80.8431 35.2271)`), exactly as DuckDB's
  `ST_AsText` writes it, instead of escaped WKB bytes, and the header names the type and its CRS
  (`GEOMETRY('EPSG:4326')`). The filter, Copy and the CSV, TSV, JSON and Excel downloads use the
  WKT; Parquet and Arrow downloads keep the geometry. Nested geometries (lists, structs) too.
- Web UI: a **Map** view of a result with a GEOMETRY column: the rows shown (the grid's filter and
  sort) on a world basemap, hover for a row, click for its values, and a choice of column when
  there are several. The cell inspector maps a single geometry and gives it as GeoJSON. Web
  Mercator (EPSG:3857) is unprojected onto the basemap; other projected CRSs are drawn as plain
  x, y. The basemap (Natural Earth, public domain) ships with the UI and loads only when a map
  opens: nothing is fetched from another site, and the Content-Security-Policy is unchanged.

### Changed

- **Under access control, `nextval()` and `currval()` need `USAGE` on the sequence.** Until now
  any user could advance (or read) any sequence in a catalog they could see, and `setval()` reset
  one. Inserts that take an id from a table's own column default keep working with `INSERT` on the
  table alone; a statement that calls `nextval()` itself needs `GRANT USAGE ON SEQUENCE` (or `ON
  SCHEMA`). Tokens with `catalog_access` rules are unchanged (the catalog's read or write access).
- Arrow C++ 26.0.1 (Chargewire 2.0.2), Arrow's patch release of 2026-11-03, instead of 26.0.0.
  Among its fixes, reading an invalid map array from an Arrow IPC stream no longer crashes
  (apache/arrow GH-54936): the server reads clients' uploads as IPC streams. Arrow's bundled zstd,
  LZ4, uriparser and xsimd are unchanged.

### Fixed

- Web UI: **Alt+W** pressed straight after typing could close a tab without asking about its
  unsaved text: the check read the tab's text from the last render, which the keystroke could
  beat (seen as a flaky test under load). It now reads the editor's text as it is.
- Under access control, a table macro called with its schema (`FROM tools.first_rows(3)`) was
  refused to every user as an unknown table function: the check looked the macro up by its
  name alone.
- Desktop: the **DESKTOP** caption in the sidebar is centered under the Hardcharger logo; it sat
  at a fixed offset to the left of the logo's center.

## [2.4.1] - 2026-10-29

### Changed

- Chargewire 2.0.1. The startup banner, `versions.json` and every other place that reports the
  Chargewire specification's version now say 2.0.1, the version Chargewire's releases carry,
  instead of 1.0.2: one number everywhere. Protocol version 1 is unchanged.

### Fixed

- Desktop: the updater unpacks Windows updates with zip 9.1.3 (tauri-plugin-updater 2.14.1)
  instead of zip 4.6.1, which has a critical advisory: two headers of one archive could be read
  differently, overwriting files. Updates are signature-checked before they are unpacked, so a
  malicious archive also needed GizmoData's update signing key.

## [2.4.0] - 2026-10-29

### Added

- Init SQL (`init_sql_commands`, `init_sql_commands_file`) runs Hardcharger's access-control
  statements: `CREATE USER`, `CREATE ROLE`, `GRANT` and the rest run as the administrator, in
  order with the DuckDB statements around them, so a grant can name a table the init SQL has
  just created ([#15](https://github.com/gizmodata/hardcharger/issues/15)). Before, they failed
  with DuckDB's syntax error and the server didn't start. The init SQL runs at every start and
  on every replica, so write `CREATE USER IF NOT EXISTS` and `CREATE ROLE IF NOT EXISTS`.
  Without `rbac_store_uri`, such a statement stops the server before any of the init SQL runs,
  with the error a session gets (`access control is not enabled on this server`).

### Fixed

- A credential statement in the init SQL that failed (`CREATE SECRET`, `CREATE USER ... PASSWORD`)
  logged its secret or password: DuckDB's error quotes the failing line. Its error is now
  logged without that excerpt and without the statement's string literals.
- Desktop: when the computer's address changes under a network setup (DHCP handing it a new one, or
  a move to another network), the Local server and Settings pages say so, naming the old address and
  the new one, and its **Use** button switches to the new address in one click: the server
  address, the listen address when it was pinned to the old one, and a new certificate when the
  old one was generated by the app. Before, Start only said that "the server IP address must belong to this computer", and
  Detect listed the new address without saying the saved one was gone. The app checks the computer's
  addresses every 30 seconds and after a failed start.
- Desktop: Start names the address that's missing and the addresses the computer has now, or the
  listen address it must match, instead of one message for both.
- Desktop: a certificate generated by the app that doesn't cover the server address is flagged in
  Settings as soon as the address changes, can't be saved, and stops Start with a message, instead of
  every client failing TLS after the server started.
- Desktop: "Settings saved" disappears once the form changes again, so it no longer shows next to
  "Unsaved changes".

## [2.3.0] - 2026-10-29

The protocol Hardcharger speaks is now named Chargewire. Clients released before the rename keep
working unchanged; read the single sign-on note below before upgrading a server that uses it.

### Changed

- Hardcharger's protocol is now named Chargewire: the server answers at `/chargewire` and
  `/chargewire/v1/...`, with `Chargewire-*` headers and `urn:chargewire:error:*` error types, and the
  web UI, CLI, Python tests and apps use those names. Drivers and clients released before the
  rename keep working unchanged: the server answers them in the spelling they use.

**Upgrading with single sign-on.** When `oauth_redirect_uri` isn't set, the redirect URI the
server sends to the identity provider is now `<oauth_base_url>/chargewire/v1/auth/oauth/callback`.
Before upgrading, add that URL to the application's allowed redirect URIs at the identity provider
(Okta, Microsoft Entra ID and Google all accept several), or set `oauth_redirect_uri` to the URL
registered there today. The server answers its callback at both, so either way sign-in keeps
working through the upgrade.

### Fixed

- The "statement cancelled" log line's `duration` now counts from when the server accepted the
  statement, the instant its timeout counts from. It counted from when the engine took the
  statement up, after the wait for the session and the statement's checks, so a statement its
  1 s timeout stopped could log less than 1 s (0.575 s on a slow build). The time spent waiting
  in the statement queue still counts, and a statement of a script counts from the script's
  submission. The `hardcharger_statement_duration_seconds` and `hardcharger_queue_wait_seconds`
  metrics are unchanged.

## [2.2.0] - 2026-10-28

2.1.5 was tagged but never released: its gate was stopped for this release, which includes all of
it. So 2.2.0 also fixes concurrent DDL under access control failing with "access control store
unavailable" while the store is healthy (a multi-threaded dbt run lost models to it), a
`CHECKPOINT` right after a statement being refused while instrumentation is on, and the web UI
editor's catalog and schema pickers not refreshing (2.1.5's notes, below, have the details).

A customer's security review of catalog isolation (GizmoSQL, October 2026) found ways for one
tenant's token to reach another tenant's DuckLake catalog. Hardcharger already refused all four;
this release adds a test suite that replays them, and closes what the review's paths led to here:
storage privileges that can be narrowed to locations, DuckLake storage that only DuckLake may
touch, and database paths hidden from everyone but the administrator. `GRANT ALL` now means all.

**Upgrading.** Nothing that worked through a grant stops working on its own: roles holding `READ`
or `WRITE FILESYSTEM` keep their reach (below). What changes on purpose:

- an administrator's token with `catalog_access` rules no longer changes server-wide settings
  (`SET GLOBAL`) or reads the settings that hold credentials;
- `duckdb_databases().path` is NULL for everyone but the administrator;
- a file path computed by an expression or a parameter needs `READ` (or `WRITE`) on every kind of
  storage everywhere; write it as a literal instead;
- no store user reads or writes an attached DuckLake catalog's files directly;
- `GRANT ALL` on a schema or catalog from now on includes its DDL privileges (grants made before
  keep what they gave).

### Added

- **Storage privileges by kind of storage: `READ` / `WRITE OBJECT STORAGE` and `READ` / `WRITE
  HTTP`.** `READ` / `WRITE FILESYSTEM` now cover only the server's own files. Object storage
  (`s3://`, `gs://`, `r2://`, `az://`, `abfss://`) and the web (`http://`, `https://`, `hf://`)
  each need their own privilege, so a role that may read one bucket no longer reaches every URL
  from the server's network position. A path with a scheme Hardcharger doesn't know is refused.
- **Storage privileges on locations.** `GRANT READ OBJECT STORAGE ON LOCATION
  's3://bucket/exports/' TO etl` covers that prefix and everything below it, and nothing else; the
  same for the other five (a local location is an absolute directory or file). Paths are compared
  as DuckDB opens them: scheme aliases folded (`s3a://` is `s3://`, `gcs://` is `gs://`), bucket
  and host names in lower case, local paths with symlinks resolved, so no symlink leads out of a
  location. A remote path that could name one object two ways is refused rather than compared:
  `..` or `.` segments, `//`, backslashes, user information in the host, percent-escapes in object
  storage (on the web, escaped `.`, `/` and `\`), and `?` or `#` in object storage (DuckDB reads
  query parameters there as S3 settings, the endpoint and credentials among them). A path computed
  by an expression or a parameter is refused unless the user holds the privilege for every kind of
  storage everywhere, because DuckDB reads a path as it binds it. `WITH ADMIN OPTION` on a
  location lets its holder grant that location or one below it. `SHOW GRANTS` and
  `hardcharger_grants()` list location grants with object type `LOCATION`. Location grants and
  the four new privileges are kept in a store table of their own, so a 2.1 server sharing the
  store never reads them (it denies them); its `READ FILESYSTEM` grants keep working.
- **Tenant-isolation test suite** (`server/tests/test_tenant_isolation.py`): two DuckLake
  catalogs with PostgreSQL metadata and object-storage data, a `user` token and an
  administrator's token each limited to one catalog, and every statement of the review: SQL into
  the other catalog's metadata database (`postgres_query`, `postgres_execute`, `postgres_scan`,
  the `__ducklake_metadata_*` catalog), writes into its storage, its `ducklake_*` functions, and
  outbound HTTP. All refused, while each token keeps full read-write on its own catalog.

### Changed

- **Upgrading: `READ` / `WRITE FILESYSTEM` holders keep their reach, once.** On its first start,
  2.2 gives every role that holds `READ FILESYSTEM` everywhere `READ OBJECT STORAGE` and
  `READ HTTP` everywhere as well (`WRITE FILESYSTEM`: the `WRITE` ones), with the same admin
  option and grantor, because 2.1's privilege covered them. Revoke what a role doesn't need; a
  revoke is not undone at the next start.

- **`GRANT ALL` on a schema or catalog now includes its DDL privileges.** `GRANT ALL PRIVILEGES
  ON SCHEMA analytics TO loader` used to give only `SELECT`, `INSERT`, `UPDATE` and `DELETE` on
  the schema's tables. It now gives every privilege that applies to a schema: those four and
  `CREATE`, `DROP` and `ALTER` `TABLE` and `VIEW`. On a catalog it also gives `CREATE SCHEMA` and
  `DROP SCHEMA`; on a table it is unchanged. `REVOKE ALL` takes back the same set. Grants made
  before this release keep what they gave: `GRANT ALL` has always been stored as the separate
  privileges it stood for.

### Fixed

- **A statement that fails while its rows stream is logged and recorded like any other failure.**
  Once the server has answered `200` and begun a result's Arrow stream, a failure can only end the
  stream early; the statement's document holds the error (Chargewire §6.6), which the `hardcharger`
  CLI and the drivers read. The server's log, though, showed the statement starting and nothing
  else, and its instrumentation record kept the raw error, a connection string's password
  included. It now logs `statement failed` with the statement's id and the error, and records
  that same loggable error.

### Security

- **No user reads, writes, lists or globs an attached DuckLake catalog's storage directly,
  whatever its storage privileges.** Statements on the catalog's tables still read and write
  there (DuckLake does, under the tables' grants), and the administrator still may. Before, a
  user with `WRITE FILESYSTEM` could write a file into any lake's data path (where it could be
  registered as a table's rows), and one with `READ FILESYSTEM` could read and list every lake's
  files around its grants. A data path is compared like a location (aliases, symlinks, Azure's
  two spellings of a container), and a glob or a directory write above it counts as reaching it.
- **A symlink doesn't lead a store user out of its location or into a DuckLake catalog's storage.**
  The plan check compares the paths a statement names, symlinks resolved, but a glob below them
  matches symlinks too: `read_csv('/srv/landing/**/*.csv')` read `/srv/landing/x.csv`, a
  symlink to a file in a directory the user had no grant on. Once any role holds `READ` or `WRITE FILESYSTEM`, the file system's
  guard checks every file a store user's statement opens, lists or globs: one spelled inside its
  location must really be inside a location it holds for that access, and none may resolve into a
  DuckLake catalog's storage unless it is spelled there (as DuckLake spells its own files), even
  for a user holding `READ FILESYSTEM` everywhere. A glob lists the matches that pass only.
- **`duckdb_databases().path` is NULL for everyone but the administrator.** A catalog's path can
  be its connection string, password included (`ATTACH 'postgres:... password=...'`), and every
  user who could see the catalog could read it; it also showed the server's own file paths.
- **`COPY ... TO` with a `FILENAME_PATTERN` that names a directory is refused under access
  control**, so partition files can't be written outside the directory the statement was checked
  for.
- **An administrator's token with `catalog_access` rules changes no setting for the whole
  server.** It could `SET GLOBAL` (and `SET` a global-only setting such as `threads`), as in
  GizmoSQL 1.x, and so starve every other tenant (`threads = 1`, `memory_limit`), cut every
  catalog off its object storage until a restart (`enable_external_access = false`), or point
  extension installs at a repository of its choosing; `SET GLOBAL hardcharger.*` went through
  too. Now it holds `CHECKPOINT` only of the system privileges: global settings, and reading the
  settings that hold credentials, are the unrestricted administrator's. Its own session's
  settings still work.

## [2.1.5] - 2026-10-28

2.1.3 and 2.1.4 were tagged but never released. 2.1.3's release gate found a `CHECKPOINT` racing
the instrumentation writer (fixed below) and a test timeout too short for the thread-sanitizer
build; 2.1.4 was withdrawn before its gate finished, to include the fix.

Concurrent DDL under access control no longer fails with "access control store unavailable"
while the store is healthy: a multi-threaded dbt run lost models to it. `CREATE` and `DROP`
under access control are also several times faster, more so the more objects the store holds.

### Fixed

- **Concurrent DDL no longer fails with "access control store unavailable" while the store is
  healthy.** Under access control, every `CREATE` and `DROP` records its object's owner in the
  store. In a dbt run with several threads, some models failed with `the owner of what it
  creates could not be recorded (Hardcharger access control store unavailable: timed out after
  10 s (rbac_store_timeout_seconds))`, and the server logged the store as down, although the
  store answered at once. Three causes, all fixed:
  - Statements took turns at the store's connection under a mutex, which let callers barge
    ahead; one that waited longer than `rbac_store_timeout_seconds` gave up with the outage
    error. They now take turns in the order they asked, and one waiting its turn fails only
    when a store statement has been outstanding for the timeout (a store that really doesn't
    answer still fails statements in about the timeout, as before).
  - Reading the store was quadratic in its rows (DuckDB rebuilds a view of every row of a
    result for each value read), and every `CREATE` and `DROP` read the whole store twice:
    with 5,000 owner records, one read of an in-memory store took 1.5 s; it now takes 6 ms.
  - An owner change no longer rereads the store: it is applied to the grants the server
    holds in memory when no other change came in between. A `CREATE TABLE` under access
    control took 60 ms with 300 tables in the store and now takes 7 ms; 16 sessions creating
    and dropping tables against PostgreSQL ran 5,800 statements in 30 s instead of 458, the
    slowest in 0.16 s instead of six failing after 10 s.
- **Web UI: the schema browser's Refresh also lists the editor's catalogs and schemas again.**
  The Catalog and Schema pickers of every editor tab kept what they had first listed, so a
  catalog attached or a schema created elsewhere (another session, a dbt run) appeared in the
  schema browser after Refresh but not in the pickers. An upload into a new table now refreshes
  them too.
- **A `CHECKPOINT` right after a statement is no longer refused while instrumentation is on.**
  The instrumentation writer records each statement on a connection of its own just after it
  ends. That connection's current database was the server's, and DuckDB counts a write from
  such a connection to another attached file (the instrumentation database) against the
  current one, so a client's `CHECKPOINT` issued right after a statement failed with `Cannot
  CHECKPOINT: there are other write transactions active` about half the time (2.1.2 included).
  The instrumentation and catalog-log writers now work from their own catalogs.

## [2.1.2] - 2026-10-27

Hardcharger Desktop now updates itself. 2.1.0 and 2.1.1 can't, so desktop users install 2.1.2
once from the [release](https://github.com/gizmodata/hardcharger/releases/tag/v2.1.2) (its
first launch moves the app's data to the final app identifier); every later release then
arrives in-app. The tray shows whether the server is running, and the macOS installer shows
where to drag the app.

### Added

- **Hardcharger Desktop updates itself** ([#7](https://github.com/gizmodata/hardcharger/issues/7)).
  It checks for a newer release at launch and every six hours, shows **Update available** with
  the release notes, and with one click downloads, installs and restarts. If the server is
  running, it asks first, as **Stop** does. Updates are signed with GizmoData's update key and
  bound to their version; About has **Check for updates**, automatic checks (on) and release
  candidates (off). Releases publish `latest.json` beside the installers.

### Changed

- **The desktop app's identifier is now `com.gizmodata.hardcharger.desktop`** (it was
  `…desktop.preview`). The first launch moves the app's data folder (database, settings,
  certificates, logs) to the new name and leaves a link at the old one, so paths in your own
  settings keep working; saved credentials stay where they are. Install this release once by
  hand; later releases update in-app.

- **The desktop tray shows the server's state.** The tray icon carries a green dot while the
  server runs and a red one while it's stopped (drawn for light and dark menu bars on macOS),
  and the tray and Server menus enable only what applies: Start while the server is stopped,
  Stop, Restart and Open SQL Workspace while it runs. A server that exits on its own turns the
  dot red within a second.

- **The macOS installer shows where to drag the app.** The disk image's window now has an arrow
  from Hardcharger to the Applications shortcut, with "Drag Hardcharger to Applications"
  underneath, in the app's own font and colours (Retina and standard resolutions).

- **Releases publish the Python package and the ADBC images themselves.** Once a release's
  GitHub Release is published, its run publishes the matching `hardcharger` package to PyPI
  and the `:X.Y.Z-adbc` images, each after its own tests on the release tag, and fails if
  either doesn't publish. See "After the release" in `docs/releasing.md`.

### Fixed

- **Desktop: blue buttons no longer go blank under the pointer.** Hovering a primary button
  (Open SQL workspace, Trust CA and open workspace, the update dialogs) turned it white, text
  included; it now darkens to the hover blue.

### Security

- **The web UI's SQL editor uses DOMPurify 3.4.17.** Monaco Editor 0.57.0 (the newest) pins
  3.4.15, which has five published advisories (GHSA, one rated critical); an npm override in
  `ui/package.json` lifts it. None of them could be reached: each needs a DOMPurify option
  Monaco doesn't use (`SAFE_FOR_TEMPLATES`, `IN_PLACE` or the XHTML parser).

## [2.1.1] - 2026-10-27

A patch release that fixes "Too many open files" on DuckLake tables with many partition files.

### Fixed

- **"Too many open files" reading a partitioned DuckLake table** ([#8](https://github.com/gizmodata/hardcharger/issues/8)). A scan of a DuckLake
  table holds many of its data files open at once, and a table with thousands of partition
  files went past the 1024-file soft limit that Docker, systemd and Kubernetes start
  processes with, so queries failed with `IO Error: Cannot open file ...: Too many open files`.
  The server now raises its soft open-file limit to the hard limit at startup (as Go programs
  and most servers do), logs `raised the open-file limit` with the old and new values, and
  warns when even the hard limit is below 8192. Windows has no such limit and is unchanged.

## [2.1.0] - 2026-10-26

Hardcharger 2.1 introduces a desktop app for macOS and Windows, SQL monitoring and
server configuration in the SQL workspace, and fixes for bulk ingest and VARIANT results.
The existing server and command-line packages remain available.

### Added

- **Hardcharger Desktop** for macOS 15+ on Apple silicon and Windows on x64 and Arm64.
  The app bundles the server and CLI with a dashboard and the SQL workspace. Manage
  the server from the menu bar or system tray, keep it running after closing the
  dashboard, and optionally launch it at login. macOS downloads are signed and
  notarized `.dmg` installers; Windows downloads are signed `.msi` installers.
- **Desktop server management:** searchable settings with appropriate boolean/enum
  controls, reviewed YAML imports and exports that omit secrets, live server logs,
  and confirmation before stopping or restarting the server.
- **Guided network connections:** opt-in network access, local IP/hostname detection,
  generated TLS certificates, explicit certificate-trust setup, OS-protected saved
  credentials, and copyable Web UI, Python/ADBC, JDBC, CLI and JavaScript connection
  examples using the server's real address and `hardcharger://` URIs.
- **SQL Monitor** in both the desktop workspace and the server's `--web-ui`, for
  unrestricted administrators when instrumentation is enabled. See queued, executing,
  fetching, succeeded, failed, cancelled and timed-out queries; filter recent history
  (10 minutes by default) while active work remains visible. View statement slots and
  queue capacity, cancel work, or end a session with confirmation.
- **Query details and captured profiles:** open details inline or in a separate window,
  follow live status and elapsed time for each phase, scroll and copy the SQL, and inspect
  captured DuckDB metrics, operator trees and profile JSON without rerunning the query.
- **Server Configuration** for unrestricted administrators: inspect session and global
  values, change or reset supported runtime settings at either scope, and inspect
  read-only startup settings. The Sessions tab also shows client IP addresses and
  identifies connections from this computer.

### Changed

- **Runtime extensions on non-iOS platforms:** httpfs, PostgreSQL, DuckLake, tpch and
  autocomplete are no longer statically included. Known extensions install and load
  automatically by default, matching GizmoSQL, and administrators can choose their
  versions and repositories. Extension-signature verification remains enabled. iOS
  retains its built-in extensions because dynamic loading is unavailable there.
- **DuckLake follows upstream metadata compatibility.** The project-specific metadata
  storage-version patch is removed. Check compatibility before using older readers
  after newer-server writes to an existing DuckLake catalog.
- **Python package versions match the server:** `hardcharger==2.1.0` installs server
  2.1.0. Subsequent Python-only fixes use `.postN` releases with the same server pin.

### Fixed

- **Bulk-ingest column ordering:** `append` and `create_append` into an existing table
  bind uploaded columns by name. Different column order no longer causes incorrect
  casts or silently swaps values between columns of the same type. Omitted columns
  use table defaults; unknown columns fail without writing rows. This server fix
  resolves [hardcharger-adbc#1](https://github.com/gizmodata/hardcharger-adbc/issues/1)
  without requiring a new ADBC driver release.
- **Readable VARIANT values** in the web UI and CLI, including scalars, objects, arrays
  and nulls ([#2](https://github.com/gizmodata/hardcharger/issues/2)). The web UI identifies
  the logical VARIANT type; copy and text exports preserve decoded values and exact
  numbers, while Arrow/Parquet downloads preserve typed data. Ordinary structs are
  still displayed as structs.
- **Oversized ingest allocations:** reject Arrow IPC messages and expanded compressed
  buffers before allocating beyond the configured limit. `max_ingest_message_bytes`
  defaults to 64 MiB per message and covers ordinary/partitioned ingest, dictionaries
  and Arrow prepared parameters. Oversized input returns HTTP 413 `payload_too_large`;
  larger uploads can be split into smaller record batches.
- **Timeout reporting:** instrumentation distinguishes statement and queue-wait timeouts
  from other failures, including the reason a queued statement timed out.

### Known limitations

- Slow readers and uploaders can still occupy shared engine workers; resumable transfer
  scheduling is tracked in [#4](https://github.com/gizmodata/hardcharger/issues/4).
- Server-wide retained and streaming-buffer budgets remain follow-up work in
  [#5](https://github.com/gizmodata/hardcharger/issues/5). The ingest-message limit is not
  a whole-server memory ceiling.

## [2.0.0] - 2026-10-20

The first general release of Hardcharger: a SQL server on DuckDB 2.0.0 that speaks Chargewire
1.0.1 over plain HTTP, with access control (users, roles, grants, catalog access, scoped
tokens, sign-in through an identity provider or a client certificate), a web UI embedded in
the server (query editor, results, schema browser, uploads, sessions, API page), the
`hardcharger` command-line client, the Python package, Docker images, builds for Linux, macOS
and Windows, and the app for iPhone and iPad. This section lists what changed since
2.0.0-rc.1; the rc.1 section below has everything since 0.3.0.

### Added

- Docker: multi-architecture `:2.0.0-adbc` / `:latest-adbc` variants on GHCR and Docker
  Hub, with GizmoSQL's ten dbc-managed drivers and the native GizmoSQL, Oracle, Db2 and
  Quack drivers, plus the Hardcharger ADBC driver. System-wide manifests, stable library
  paths, version/digest inventories and notices are included. The separate `ADBC images`
  workflow checks every driver loads and queries Hardcharger by manifest on both native
  architectures before publishing the multi-architecture tags.
- Server: a startup banner in a text log: the "Hardcharger" wordmark (plain ASCII), the
  server's, Chargewire's and DuckDB's versions, the web UI's address (or the Chargewire endpoint's
  without `--web-ui`) and the documentation's, within 80 columns. Never in a JSON log.
  `--no-banner`, `--banner=false`, `HARDCHARGER_NO_BANNER=true`, `HARDCHARGER_BANNER=false` or
  `banner: false` leaves it out; every boolean option now takes `--no-NAME`. The Chargewire
  version is the specification's (`info.version` of its OpenAPI document, read at configure
  time). Tests: `test_startup_log.py` (the art byte for byte against
  `tests/fixtures/banner-art.txt`, each way to turn it off, JSON), `startup_banner_test.cc`.
- Server: `log_emoji` (`--log-emoji`, `HARDCHARGER_LOG_EMOJI`): `auto` (the default) marks
  text log lines' levels with emoji only when the log goes to a terminal and the locale is
  UTF-8 (on Windows, a UTF-8 console code page), `always`, or `never`; JSON lines never have
  them. ✅ marks an outcome (ready, stopped), ⚠️ a warning, ❌ an error, 💥 the error that stops
  the server; info and debug lines get none. Tests at a pty (auto with a UTF-8 locale, with
  `C`, `never`, JSON) and in a file.
- Client: `--no-tls` connects without TLS (plain HTTP), as `--tls=false` does; `--tls false`
  (with a space) works too, as do `true`/`false`, `1`/`0`, `yes`/`no` and `on`/`off` after
  `--tls` and `--tls=`. Only those words are taken after a space; anything else stays the
  positional URI, and the error then names it (`--uri cannot be combined with --tls (the
  argument 'maybe' is read as the URI)`). `--help` starts with examples, the TLS-off one among
  them. In the shell, `.connect HOST PORT USERNAME [PASSWORD]` takes `--no-tls`, `--tls`,
  `--tls=BOOL` or `--tls BOOL` (a URI says it itself and refuses them), and `.help` and the
  "not connected" hint say so. Tests: `test_client_cli.py` (each spelling against a plain
  server, and each spelling of on as its twin).

- **Upload data** in the web UI: a CSV, TSV, Excel (.xlsx, .xls, .xlsb), Parquet, JSON lines /
  JSON array or Arrow IPC file into a new or existing table, from the query toolbar's **Upload
  data** button, the schema browser (its toolbar, and **Upload data…** on a catalog's or
  schema's menu), or a file dropped anywhere on the page. The dialog follows GizmoData Cloud's
  SQL editor (the same fields, labels, modes, table-name derivation and result message): File,
  Catalog, Schema (or a new one), Table, **If the table…** (create, which fails if it exists;
  append, with the file's columns matched to the table's by name and NULL for the ones it
  lacks; replace, the table's columns and rows), Header row, and the CSV delimiter or the Excel
  worksheet (a picker of the workbook's sheets). **Preview & column types**, folded away until
  opened, shows the first 100 rows as they will load, with each column's inferred type to
  change (VARCHAR, BIGINT, DOUBLE, DECIMAL(p,s), BOOLEAN, DATE, TIMESTAMP, TIMESTAMPTZ, TIME),
  rename or skip; a value that wouldn't fit shows in red. An append warns where the file's
  types differ from the table's, and stops before it starts when the file has a column the
  table hasn't. The file is read and converted to Arrow in the browser, in a Web Worker (a
  large or malformed file can't freeze the page), and sent over Chargewire's bulk ingest in
  pieces of about 8 MB, one request each, in one transaction of the upload's own session (as
  the tab's **Run as** role): the server never stores the raw file, a progress bar counts
  rows and bytes, **Cancel upload** rolls everything back, and a failed upload leaves the
  table as it was. CSV, JSON lines, Parquet (row group by row group, with parquet-wasm) and
  Arrow streams are read as they upload, at any size; Excel workbooks and JSON arrays are read
  whole, up to 100 MB. CSV: the delimiter (`,` `;` tab `|`, or one typed, up to 4 characters),
  quotes, line breaks inside quotes and the header row are detected; UTF-8, UTF-16 with a byte
  order mark, and otherwise Windows-1252 with a note. A whole number with a leading zero
  (`00123`) stays text. Excel: dates and times from the cells' number formats and the
  workbook's own date system (1900 or 1904), a formula's saved value (none is calculated),
  numbers, booleans, text (a "number stored as text" stays text), error cells as NULL, empty
  rows left out and merged ranges' values in their first cell, each said in a note. A value
  that doesn't convert fails the upload with its line or cell and column (`Cell C12, column
  "amount": "n/a" is not a whole number`); the server's permission errors (CREATE, INSERT,
  row policies) are shown as it words them. The result says the rows, mode, format and time,
  lists the table's columns, refreshes the schema browser and autocomplete, and **Query this
  table** opens a tab with `SELECT * … LIMIT 100`. Excel is read with SheetJS Community
  Edition 0.20.3 (Apache-2.0), vendored from SheetJS's own CDN at a pinned SHA-256
  (`ui/vendor/sheetjs.json`, checked by `npm run vendor:verify`), not npm's abandoned `xlsx`
  0.18.5 (CVE-2023-30533, CVE-2024-22363): it reads .xlsx, .xls and .xlsb without running
  macros or formulas and needs no change to the UI's Content-Security-Policy (no `eval`, no
  workers of its own, nothing fetched). It and the converters load only when a file is read,
  in the upload worker (SheetJS about 490 KB, the worker 230 KB, the dialog 33 KB; the main
  bundle grows by about 3 KB).

- `default_catalog` and `default_schema`: where every new session starts, unless the client's
  own `catalog` / `schema` session options say otherwise. With neither set, an init SQL that
  ends in `USE x.y` sets it, as in GizmoSQL 1.x (on rc.1 sessions ignored it and started in
  the database's catalog), and the server logs that it did. Both are checked after the init
  SQL: a catalog that isn't attached, a missing schema or one of the server's own catalogs
  stops the server (exit 1). Under access control a session moves there only if its user's own
  `USE` could; otherwise it starts where it would have, and a tenant's default catalog wins.
  `hardcharger_server_info()` shows the administrator the effective defaults.
- `rbac_store_timeout_seconds` (default 10): every access-control store round trip is
  bounded. With PostgreSQL paused, a `CREATE TABLE` waited 152 s for the store; it now fails
  with `access control store unavailable: timed out after 10 s`, and what it was doing is
  rolled back once the store answers. PostgreSQL connection strings get libpq's
  `connect_timeout`, TCP keepalives, `tcp_user_timeout` and a `statement_timeout`, each
  unless they set it.
- Store outages are visible: a warning when the store stops answering (then every 30 s,
  with the snapshot's age), a line when it answers again, and the metrics
  `hardcharger_rbac_store_up` and `hardcharger_rbac_snapshot_age_seconds`.
  `rbac_max_snapshot_age_seconds` (default 0, no limit) refuses every principal but the
  administrator once the store has not answered for longer (fail closed).
- The access-control store belongs to one cluster: it records the first `cluster_id` that
  opens it and refuses a server of another cluster (`the access control store belongs to
  cluster ...`); `rbac_store_shared: true` shares users, roles and grants between clusters
  on purpose. The store's schema version is checked too: a store a later version upgraded
  is refused.

- The engine, host and process gauges GizmoData Cloud's Engine Metrics page reads from
  GizmoSQL 1.x, under `hardcharger_*` names with 1.x's meanings and units, in `/metrics` and
  `hardcharger_metrics()`: `hardcharger_duckdb_threads`, `hardcharger_duckdb_temp_storage_bytes`
  (from `duckdb_memory()`), `hardcharger_duckdb_spill_files` and `hardcharger_duckdb_spill_bytes`
  (live files in `duckdb_temporary_files()`), `hardcharger_database_file_bytes` and
  `hardcharger_wal_bytes` (the main database file DuckDB opened and its `.wal`; attached catalogs
  don't count), `hardcharger_health_check_duration_seconds`,
  `hardcharger_tls_certificate_expiry_seconds` (the serving certificate's notAfter as Unix time,
  read again whenever a client CRL reload rebuilds the TLS context),
  `hardcharger_metrics_collection_duration_seconds`, `hardcharger_host_memory_bytes`,
  `hardcharger_host_cpus`, `hardcharger_cgroup_memory_limit_bytes` and
  `hardcharger_cgroup_cpu_quota_cores` (cgroup v2, else v1, read on every collection so an
  in-place pod resize shows), and the standard `process_start_time_seconds`, `process_open_fds`
  and `process_threads` (Linux, macOS and Windows; Windows has no `process_open_fds`). As in 1.x,
  a measurement that can't be taken is left out rather than reported as 0: no file sizes for an
  in-memory or remote database, no certificate expiry without TLS, no cgroup gauges without a
  limit.

- **`trusted_proxies`** (`--trusted-proxies`, `HARDCHARGER_TRUSTED_PROXIES`): CIDRs or single
  addresses (IPv4 and IPv6) of the reverse proxies whose `X-Forwarded-For` or RFC 7239
  `Forwarded: for=` header names the client. From them, the client's address in the log, the
  audit records, `hardcharger_active_connections()` and the per-address bound on browser
  sign-ins is the rightmost forwarded hop that is not itself a trusted proxy (all trusted: the
  leftmost); `X-Forwarded-For` wins over `Forwarded`, and an unknown, obfuscated or malformed
  hop leaves the proxy's address. Behind an ingress these all showed the ingress's address
  before. The default (empty) trusts no one, and another peer's headers are ignored. A bad CIDR stops the server at startup (exit 2) naming it. The forwarded address
  is never used for authentication or TLS: client certificates and certificate-bound tokens
  stay tied to the connection. `hardcharger_active_connections()` has a new `proxy_address`
  column (the proxy's own `address:port` when the address was forwarded), and security log
  and audit lines a `proxy` field. Chargewire C++ SDK `ServerOptions::trusted_proxies`. Tests:
  `test_trusted_proxies.py`, the SDK's `forwarded_test.cc`.

- **Users from the identity provider are created on first sign-in**, when asked:
  `token_auto_provision_users` (off by default; `token_auto_provision_issuer`, default
  `token_allowed_issuer`). Under access control, a verified sign-in token from that issuer
  (not an administrator's) whose user the store lacks creates the user, with no password and
  no grants, and keeps the token's role in its `provisioned_role` attribute: a user
  provisioned from a `readonly` token signs in readonly from then on until an administrator
  removes the attribute. Existing users are never changed, so a disabled user stays disabled.
  First sign-ins of one user on several replicas at once all succeed, and each creation is an
  access-control audit record with the user, the issuer and the role. Startup refuses the
  option without `rbac_store_uri`, without a way to verify tokens, or with an issuer other
  than `token_allowed_issuer`. Off, nothing changes: such a sign-in is refused, saying an
  administrator creates the user.

- One `info` log line for each cancelled statement, `statement cancelled`, with its
  `session_id`, `statement_id` (`q_…`), `user`, `reason` (Chargewire's `cancel_reason`:
  `client`, `timeout`, `killed`, `cancelled`, `session_closed`, `server_shutdown`) and
  `duration` in seconds, whatever `print_queries` and `query_log_level` say (GizmoSQL 1.x
  logged `SQL Statement was successfully canceled.`). A statement that ends on its own or
  fails logs none. Tests: `test_statement_cancel_log.py`.

- **Hardcharger™ for iPhone and iPad** (`ios/`, iOS 18 and later): the Hardcharger server
  running on the device itself, its web UI and a native SQL console, and a client for
  Hardcharger servers anywhere. The server is `hardcharger-server` itself, built into the
  app as a library (`HARDCHARGER_EMBEDDED`, `server/embedded/hardcharger_embedded.h`) and
  cross-compiled for iOS devices and the simulator with the same recipes, pins and patches
  as every other platform (`ios/scripts/build-server-ios.sh`). The web UI opens signed in
  (an administrator password and token key made on first launch, kept in the Keychain); the
  console is the `hardcharger` client's own statement splitting, dot commands and output
  formatting. Import CSV, TSV, JSON and Parquet from Files, the share sheet or a drop;
  **Share on Local Network** (off by default) serves the database and web UI to computers on
  the same Wi-Fi over TLS with a certificate the device makes, shown with a QR code and its
  fingerprint; saved remote servers sign in with a password or the server's single sign-on.
  Sidebar, keyboard shortcuts and multiple windows on iPad. See `ios/README.md`.
- Web UI: on a touch-first device (a phone, a tablet without a mouse) the editor no longer
  takes the focus by itself when a tab shows, which brought up the keyboard over the results
  at the next tap; a tap on the editor still focuses it.
- The `hardcharger` client reads dollar-quoted strings (`$$ … $$`, `$tag$ … $tag$`): a `;`
  inside a function body no longer ends the statement.

### Changed

- An IPv6 client's address is written `[2001:db8::7]:51234` (it was `2001:db8::7:51234`,
  which can't be told apart from an address without a port), in
  `hardcharger_active_connections().client_address` and security events.

- **The idle rule is documented exactly** (README, `--help` for `session_idle_timeout`): a
  session is evicted within 5 s after `session_idle_timeout` seconds without a request, unless
  a statement of it is running, an ingest is in progress, a result is being read, or it holds a
  retained result that hasn't expired. That last one is Chargewire §5.7's rule, kept: a session
  whose statement ran in JSON mode lives up to `result_retention_seconds` after it ended. Set
  `result_retention_seconds` no higher than `session_idle_timeout` to bound sessions by the idle
  timeout alone.

- CI (`server.yml`): an `ios` job (the app built for the simulator, its smoke test inside a
  simulator, unit and UI tests) on `v*` tags and on manual runs with `ios: true` only; on
  `v*` tags, `ios-archive` builds the signed App Store `.ipa` as the run's artifact and
  uploads it to TestFlight (App Store Connect API key; the build number is the run number).
- The server's log file is closed when logging is configured again (a server started again
  in the same process, as in the app).

### Fixed

- Web UI: update the embedded Chargewire client so queries finishing during sign-out do not
  send statement-cleanup requests after their session has ended. Connection close releases
  those statements, avoiding spurious 404 errors while background queries finish.

- Web UI: pasted SQL reaches the editor in Linux WebKit as well as Chromium and Safari.
  The SQL editor uses the plain-text clipboard path instead of optional Paste As providers,
  keeping the pasted text and its indentation intact.
- Release CI now gates container publishing and the GitHub Release on the iOS simulator
  tests, signed device build and TestFlight upload. A manual run with `ios` and `sign`
  proves the signed device build before tagging, without uploading it. Trusted-proxy
  parsing also refuses abbreviated IPv4 addresses and ports on Windows consistently
  with Unix (Chargewire SDK update).
- Server: a text log line leaves out a field with no value (`health check passing` printed
  an empty `error=`); JSON lines keep every key, and the passing health check's has no
  `error` at all. A health check that fails from the start is now logged too (only changes
  were). Tests: `test_startup_log.py`.
- Server: the startup log printed `url=http://0.0.0.0:31337/ui/`, which a browser can't
  open. On a wildcard bind (`0.0.0.0`, `::`) the `Hardcharger is ready` and `the web UI is
  on` lines (and the banner) now give `http://localhost:<port>` as `url` and
  `http://<host name>:<port>` as `also`; with TLS, the certificate's first DNS name that
  isn't a wildcard (else the host name), and localhost too when the certificate names it.
  `listen=` keeps the bind address. Unit tests for each case; `test_startup_log.py` for the
  log text.
- Client: a connection that fails says why. `--tls=false --port 9 -c "SELECT 1"` said only
  "not connected to a server" (a port or TLS on the command line didn't count as asking for a
  connection, so none was tried); it now connects and says `Could not connect to
  http://localhost:9: connection refused. Is the server running on that port?`. A script run
  without any connection options connects to the default at its first statement that needs
  the server (a script that only runs `.connect` or `.help` still needs none). Plain HTTP to a
  TLS server says to drop `--no-tls`; TLS to a plain-HTTP server names `--no-tls` (and
  `--tls=false`, `?tls=false`, `.connect … --no-tls`).
- Web UI: the editor's suggestion list showed empty rows (only the kind icons, no names) in
  every browser. The app's stylesheet had a rule for a class named `main` (the page's main
  area, `flex-direction: column`), and Monaco's suggestion rows have an element of that class
  too, so each row's name and detail were laid out below its icon, outside the 20 px row, and
  clipped. The app's generic class names that Monaco also uses (`main`, `tree`, `messages`,
  `message`) are renamed (`app-main`, `side-tree`, `run-messages`, `run-message`), and a unit
  test (`css-isolation.test.ts`) fails when a global rule names any class Monaco's stylesheets
  use, unless the rule is a deliberate Monaco override. The e2e test types a table's and a
  function's prefix and checks that each suggestion's label is drawn inside its row, is what
  the browser shows at its place, and has a colour other than its background, in Chromium and
  WebKit, before and after a visit to the API page. (The old tests checked only that rows
  were there and held the text.)
- Web UI: the API page's Swagger UI, with its stylesheet, now lives in a shadow root, so its
  rules (for generic names such as `.main`, `.info`, `.btn`, `.tab`) can't reach the rest of
  the app, and the app's (its `.btn`) don't reach Swagger UI. Before, Swagger UI's stylesheet
  stayed in the page for good after the first visit to the API page. Its dark theme follows
  the shadow host instead of a class on `<html>`. e2e: no rule of Swagger UI's in the page's
  stylesheets, and Swagger UI's buttons don't take the app's button style.
- Web UI: fast typing in the editor lost keys in Chromium (and moved the cursor to the start).
  The editor's own text came back to it as its value after React rendered, and when a key was
  pressed between that render and its effect, the older text was put back. The editor now
  tells its own text coming back from a value set from outside (opening a saved query, Preview
  data). e2e: a 93-character statement typed at script speed arrives whole (it lost keys in
  every Chromium run before).
- README: the web UI screenshots (the query view and the API page, light and dark) are
  retaken with the new logo and the API page in the header (`ui/test/e2e/screenshots.spec.ts`).
- Web UI: in a narrow side panel, a column's type now gives up its width before the column's
  name (`l_orderkey  BIG…`, not `l_or…  BIGINT NOT NULL`); a name is shortened only once its
  type is down to a few letters, and the row's tooltip has the whole name and type. A long
  type no longer runs under the row's **…** button, and the button keeps clear of a scroll bar
  drawn over the content (macOS). e2e in Chromium and WebKit at a narrow, scrolling panel.
- Web UI, **About**: capabilities are chips that wrap between names, never inside one
  (`ipc_compression_` / `zstd`); values wrap at spaces, and only one with none (an id) breaks
  inside a word. Each fact is listed once: the summary, then only the server-info keys it
  doesn't show (no second `server_name`, `server_version` or instance id), under a collapsed
  **All server info**. The dialog fits the window: the logo and title stay at the top and the
  notices at the bottom, and the details scroll between them (it was taller than a 900 px
  window). e2e in Chromium and WebKit at 1280×800 and phone width, light and dark.
- Web UI: SQL typed into the editor line by line was indented once more on every line (Enter
  kept the line's indentation, and the text's own spaces went on top). Enter still keeps the
  line's indentation (`autoIndent: "keep"`, no language rules), but indentation typed or
  pasted right after it replaces it; pasted text goes in as it is (no format or re-indent on
  paste). Enter after a word typed out in full is a new line, not that word's suggestion taken
  again (`acceptSuggestionOnEnter: "smart"`; WebKit lost the line break). e2e in Chromium and
  WebKit: a 4-line indented statement typed and pasted arrives byte for byte.
- Web UI: closing, reloading or leaving the page left its Chargewire sessions open on the server
  until their idle timeout. It now ends them on `pagehide` (and on `beforeunload`, which some
  browsers send alone) with keepalive `DELETE`s carrying the token; with a transaction open the
  browser asks first, and the sessions stay if the user does. A page brought back from the
  back/forward cache loads again, with new sessions. e2e in Chromium and WebKit: the server
  lists none of the page's sessions within seconds of a close or a navigation, Back works, and
  staying at the transaction prompt keeps them.
- README: the `curl` example printed the statement's JSON metadata (`jq .result`), not the
  answer. It now asks for the Arrow stream and reads it with pyarrow (`[{'answer': 42}]`, run
  against a server), and says what the JSON document holds.
- Docs: benchmark results follow the TPC's fair-use policy. The runs are described as derived
  from TPC-H ("the 22 queries derived from TPC-H, SF10", "TPC-H-derived data"), never as TPC-H
  results; README's Performance section, `docs/benchmarks.md` (which also lists how the runs
  deviate from the specification), this changelog's benchmark entry and `bench/tpch.py` carry
  the disclaimer once: derived from the TPC-H benchmark, not an official TPC-H result and not
  comparable to published TPC-H results, and TPC-H™ a trademark of the Transaction Processing
  Performance Council (TPC).

- The web UI's JavaScript client (`ui/vendor`, gizmodata/chargewire-js) moves to cb563f9, which
  fixes two things the first browser upload found: bulk ingest (and Arrow parameters) failed in
  any bundled app with `"throughDOM" not available in this environment` (apache-arrow installs
  that only as a side effect its `"sideEffects": false` lets bundlers drop), and `close()` could
  end a session before a statement's delete reached it, which the browser logged as a 404.

- `LOAD iceberg` without the avro extension installed now says first what to run
  (`INSTALL avro;`, then `LOAD iceberg` again); iceberg loads avro itself once it is
  installed. The server never installs or loads extensions by itself, so DuckDB's own
  reason was buried in a long initialization error. The same hint is given when init SQL
  fails this way.

- A DuckLake with a DuckDB metadata file stays readable by the DuckDB release that created
  it. The bundled DuckLake extension attached an existing metadata file with
  `STORAGE_VERSION 'latest'`, so the first write from Hardcharger upgraded the file, and
  DuckDB 1.5 then refused it (`cannot initialize database with storage version 7 - which is
  lower than what the database itself uses`). Our build of the extension now attaches an
  existing file without a storage version, so it keeps its own; `META_STORAGE_VERSION
  'latest'` in the `ATTACH` still upgrades it on purpose (it used to fail with a duplicate
  option). A new metadata file gets `--storage-version` when that is set, and the latest
  format otherwise, as before. `--storage-version` is now also the format of new files a
  plain `ATTACH` creates, not just of the `--database` file. The patch is Hardcharger's own
  (`server/scripts/extension-patches/ducklake/`), applied by the DuckDB build after DuckDB's
  patches for the extension (`server/scripts/patch-duckdb-extensions.cmake`), and the build
  fails if it didn't reach the extension's source. PostgreSQL metadata was never affected.

- **A readonly session can't leave readonly through a scoped token.** Under access control, a
  session signed in with a `readonly` token could run `CREATE SCOPED TOKEN`, and the token it
  got signs in as a user, so it could write with the user's grants. A readonly session now runs
  no access-control statement but `SHOW …` and `SET ROLE` (`permission_denied`, "has a readonly
  session and cannot run CREATE SCOPED TOKEN").
- **A slow download keeps its session.** The idle sweep evicted a session whose statement had
  finished while the client was still reading its unretained result (up to 32 MB of it is
  sent after the statement finishes), cutting the stream mid-body; a reader slower than
  `session_idle_timeout` plus 5 s for that tail lost it. A read in progress now keeps the
  session (the Chargewire SDK; spec §5.7 says a request in progress counts as one).

- A `readonly` session could write through a data-modifying CTE
  (`WITH c AS (INSERT … RETURNING *) SELECT * FROM c`, also `UPDATE` / `DELETE`), which
  DuckDB reports as a `SELECT`. DuckDB's own analysis of every statement a readonly session
  prepares now decides, as in GizmoSQL 1.x: one that modifies any database (temp included)
  or writes a file is refused before it runs, also inside a transaction, in a batch, under
  `EXPLAIN ANALYZE` or as a prepared statement.
- A `readonly` session can change its own session again, as in GizmoSQL 1.x: `BEGIN` /
  `START TRANSACTION`, `COMMIT` / `END`, `ROLLBACK` / `ABORT`, `SET VARIABLE` /
  `RESET VARIABLE`, `USE`, `SET` / `RESET` of a setting DuckDB keeps for the session
  (`SET SESSION …`, or a plain `SET` of a session-scoped setting such as `TimeZone`), and the
  `PRAGMA`s that read (`table_info`, `database_list`, `version`, ...). They were refused as
  modifying state. `SET GLOBAL`, a plain `SET` of a setting whose default scope is global,
  settings that reach the server (resources, extensions, secrets, files, the profiler, the
  grammar), temporary tables, views and macros, and every other write stay refused. README:
  "Read-only sessions". Tests: `test_readonly_session.py`.

### Security

- A session can no longer be used by a weaker token of the same user. Sessions (and their
  statements, retained results, prepared statements and ingests) were bound to the user
  name only, while a session's DuckDB connection is bound to the token that opened it. So
  any token of that name could run statements through a stronger token's session, with
  that token's privileges, by naming its id (as the ADBC driver's session attach does): a
  readonly token through its user's session, a scoped token (`CREATE SCOPED TOKEN`)
  through the session of the user who minted it, a token with `catalog_access` rules
  through an unrestricted one's, an identity-provider token with other groups (and so
  other mapped roles). Every request now also compares the token's authority, a SHA-256
  of its role, scoped token, `catalog_access` rules, identity-provider issuer and groups,
  and its store user and tenant (`AuthorityKey`, `server/src/auth.hpp`): any difference
  gets `404 session_not_found` on every route, as another user's token would. A new
  token of the same authority (signing in again, also after a password change, or
  exchanging the same scoped token again) still reaches the session; the token's id,
  times, password fingerprint and sign-in method are not part of it, and the certificate
  binding is checked as before. A store user dropped and created again under the same
  name no longer reaches the old user's sessions either. Chargewire SDK
  `Principal::authority_key` (chargewire §9.2). Tests:
  `server/tests/test_session_authority.py`, `server/unit/authority_key_test.cc`.
- Access-control store errors no longer carry the store's connection string. While a
  PostgreSQL store was unreachable, `CREATE USER`, `GRANT`, `REVOKE` and every other
  access-control write answered the client, and logged, DuckDB's "Unable to connect to
  Postgres at ..." with the full `postgresql://user:password@...` string. Every store error
  is now redacted (the string as given and as the server rewrites it, a URL's
  `user:password@`, libpq's `password=` and URL parameters such as `password=` and
  `sslpassword=`), and so is a failing init SQL `ATTACH`, which stopped startup with the
  password in its log line. One helper (`server/src/redact.cc`) does it for the store, init
  SQL, the logs and the last-resort fatal line that stops the server (`main.cc`), which may
  quote a database path or an `ATTACH` string. Test: `test_startup_log.py` (a `password=`
  in a database path that DuckDB's open error quotes back).
- DDL no longer runs when its owner can't be recorded. During a store outage an
  administrator's (or a user's) `CREATE TABLE` / `CREATE VIEW` succeeded while its
  ownership record was silently dropped, leaving an object with no owner (and any stale
  record of an earlier object of that name in force). The owner is now recorded before the
  statement runs; when the store can't take it, the statement fails with the store's error
  and creates nothing, and a statement that fails after its owner was recorded puts the
  previous record back.

## [2.0.0-rc.1] - 2026-10-20

### Added

- Third-party notices in everything that ships. `THIRD_PARTY_NOTICES.md` lists the 49
  third-party components the binaries link statically, each with its version, licence, the
  binaries and platforms it is in, and its full licence and NOTICE texts: DuckDB, the 31
  libraries and data sets it vendors (Mbed TLS, RE2, Thrift, the Unicode data, jemalloc on
  Linux, the TPC-H generator, ...), the httpfs, DuckLake and PostgreSQL extensions, Arrow and
  what it bundles (zstd, LZ4, uriparser, xsimd), Boost, OpenSSL, jwt-cpp, yaml-cpp, zlib,
  replxx, CRoaring, libpq and libcurl. It is generated
  (`server/scripts/third-party-notices.py`) from `server/third-party-notices/`: each
  component's reviewed version and its texts, fetched from the source at that version. CI
  (`--check`, in every build job) fails when a recipe pins another version than the one the
  notices were made for, when the build declares a dependency (FetchContent, a DuckDB
  extension, an extension library, a vcpkg package) no component covers, or when the file is
  stale. The web UI's build writes `third-party-notices.txt` (served at
  `/ui/third-party-notices.txt`, linked from **About** as **Open-source licences**) from the
  packages actually in the bundle, lazy chunks and the editor's worker included (15 today:
  React, Monaco, Swagger UI, Apache Arrow, parquet-wasm, ...), with every licence and notice
  file each ships (Monaco's `ThirdPartyNotices.txt`, Swagger UI's NOTICE and its bundle's
  `swagger-ui-es-bundle.js.LICENSE.txt`), and fails when a bundled package declares no
  licence, has no licence file, or has a licence outside the allow-list (MIT, ISC, BSD-2/3,
  Apache-2.0, 0BSD, BlueOak, CC0, Unlicense, Python-2.0, MPL-2.0; Inter's OFL-1.1 by name).
  The tarballs, the Windows zips (whose `THIRD_PARTY_NOTICES.md` ends with the versions and
  copyright files of the libraries the Windows build links from vcpkg), the MSIs (installed
  under Program Files\Hardcharger) and the container image (`/opt/hardcharger/` and
  `/usr/share/doc/hardcharger/`) carry `THIRD_PARTY_NOTICES.md` and
  `THIRD_PARTY_NOTICES-web-ui.txt`, and `hardcharger-server --licenses` and
  `hardcharger --licenses` print them from the binary itself (the server's followed by its
  embedded UI's). Tests: `test_server_cli.py`, `test_client_cli.py`, the unit test of the UI
  file reader, `third-party-notices.test.ts` (the allow-list, module-to-package mapping, the
  file's contents and its failures), `about.spec.ts` (Chromium and WebKit), the tarball smoke
  test and the image smoke test.
- Web UI, **API** page (`/ui/api`, next to Query and Sessions): the server's Chargewire API in
  Swagger UI (swagger-ui-dist 5.33.3, in the build, loaded only when the page is opened:
  +1.7 MB, +435 KiB gzipped in the binary), from the OpenAPI 3.1 document the server now serves
  at `GET /chargewire/v1/openapi.json` (no sign-in; discovery lists capability `openapi` and
  `links.openapi`). Every request goes to the server's own origin (no server switcher, no
  Authorize dialog); **Try it out** carries the signed-in user's token, added to each request
  to this origin as it leaves and never to another origin, stored, or shown in the Curl box.
  Arrow answers are offered as a download (`result.arrows`); the dark theme applies; a server
  without the document gets a note. No change to the Content-Security-Policy. e2e:
  `api.spec.ts` in Chromium and WebKit; unit: `apiDocs.test.ts`.
- Web UI, the rest of the editor's behavior: **How the editor works** (the ? in the tab bar):
  sessions, with this server's idle timeout (the session document's `idle_timeout_s`),
  transactions, statements, results, and what stays in this browser; the Saved queries panel
  says they're kept in this browser. On a screen 760 px wide or less the side panel sits above
  the editor at full width (it was hidden) and the page scrolls, with a note, hidden for good
  by its ×, that a larger screen is easier. After a save, the cursor goes back to the editor
  (it was left on the page, so the next shortcut went nowhere). e2e: `idle.spec.ts` against a
  second server whose sessions end after 2 s idle (a new session takes over and says so; with
  a transaction open the run is refused and nothing of it executes; the schema browser carries
  on), `layout.spec.ts`, and every editor shortcut (Run, Run all, Save, close) acting on the
  shown tab rather than the tab opened last (`tabs.spec.ts`).
- Web UI: the README's screenshots show the editor's tabs, a script's result tabs and an open
  transaction; tests for a script's 64 MiB cap (unit) and for a browser that blocks IndexedDB
  (`saved-blocked.spec.ts`: the panel says it can't keep saved queries, Save says so, queries
  still run).
- Web UI, saved queries, Run as and downloads: saved queries in folders, kept in this
  browser (IndexedDB, per user; the page works without it), with Save (Ctrl/⌘+S; the same
  query after the first time), Save as…, the unsaved dot, new folder, rename, move by drag,
  delete (asking, with counts), import .sql files, a query's .sql or a folder's .zip, opening
  a query (or going to its tab), and the whole library exported to a file and imported in
  another browser. Run as: under access control a user's tab acts with one of their roles
  (SET ROLE) or all of them, the schema browser and autocomplete listing what that role sees;
  locked in a transaction; no picker for an administrator or without access control.
  Downloads: CSV, TSV, JSON and Excel (.xlsx, written here) of the rows as shown (the grid's
  filter and sort), Parquet and Arrow IPC (.arrows) of the whole result with its exact types.
  e2e `saved.spec.ts`, `roles.spec.ts`, `export.spec.ts` (Excel, Arrow, as shown); unit tests of
  the zip and xlsx writers (a workbook also read back with openpyxl).
- Web UI, the schema browser and autocomplete: Tables and Views groups, column type icons,
  double-click or drag a fully qualified, quoted-where-needed name into the editor, a menu
  (insert or copy a name, preview data in a new tab on that catalog and schema, insert column
  names or a SELECT, a view's definition, use this catalog and schema; not during a
  transaction), search of every table and view the user may see (two or more characters, up
  to 100), re-listing after a run that changes the catalog, Retry on a failed listing, and a
  hideable, resizable side panel (kept in this browser). Autocomplete of catalogs, schemas,
  tables, views, columns (through aliases), functions and keywords from the server's
  metadata, as access control filters it; nothing inside strings or comments. e2e
  `explorer.spec.ts`, `autocomplete.spec.ts` (an RBAC user is offered only what they may see),
  unit tests of the completion parser and quoting.

- Web UI, the results grid: sort by a column (asc, desc, off; NULLs last, typed: exact
  decimals and 64-bit integers, byte-order text), a filter across every column, column
  resizing (drag, double-click to fit, arrow keys), the spreadsheet selection with its whole
  keyboard (arrows, Home/End, Page Up/Down, Ctrl/⌘ jumps, Shift ranges, drag with edge
  scrolling, row numbers, Ctrl/⌘+A, Esc), a copy that pastes into Excel and Google Sheets as
  cells (text plus an HTML table: full values, NULL empty, line breaks inside a cell,
  `00123` kept as text; one cell as its bare value; through the copy command, so Safari
  copies), a cell inspector (double-click or Enter; nested values and JSON text
  pretty-printed with exact numbers; Copy value), Copy of the rows shown, and Expand /
  Restore. e2e `grid.spec.ts` (Chromium and WebKit; with the copy command taken out, its
  WebKit copy test fails); unit tests for the selection moves, the clipboard forms, sorting
  and the JSON printer.

- Web UI, the SQL editor's tabs, runs and sessions:
  up to 20 tabs (Alt+N, Alt+W asking first about an open transaction or unsaved text, rename,
  drag to reorder, running/failed/transaction markers), each its own Chargewire session; Run
  runs the statement at the cursor (margin bar) or exactly the selection, and Run all
  (⇧+Ctrl/⌘+Enter) every statement, stopping at the first error, with a result tab per result
  set and Messages (at most 50 result sets and 64 MiB kept in the browser); Cancel notes how
  far a script got and an aborted transaction; In transaction / Transaction failed badges with
  Commit and Rollback, from the session document's `transaction`; Catalog and Schema pickers
  (session options, locked in a transaction, following `USE`); row limits 100 to 1,000,000
  (default 1,000) with "truncated at … rows"; the session chip (the server's session id, copied
  on click); New session; a session the server lost is replaced with a note, or, with a
  transaction open, nothing runs and the message says it was rolled back; leaving the page
  with a transaction open asks first; a resizable editor (drag, keys, double-click, kept).
  The editor's tab connections no longer replace a lost session silently. e2e (Chromium and
  WebKit): `tabs.spec.ts`, `run.spec.ts`, `session.spec.ts`; unit tests for the tab store,
  the script runner and the session's loss handling.

- Introspection without instrumentation or metrics (README, Introspection; chargewire 64eb65c):
  `hardcharger_active_connections()`, a row per open session from the server's own session
  tables: session_id (the Chargewire `s_...` id), instance_id, cluster_id, username, role,
  tenant, auth_method; the latest request's client_address and client_info (User-Agent);
  session_tags (`MAP(VARCHAR, VARCHAR)`, the Chargewire `session_tag` option's keys, then
  `SET hardcharger.session_tag`'s); tls, tls_version, certificate_identity,
  certificate_thumbprint, token_certificate_bound; state (`idle`, `queued`, `running`,
  `streaming`, `idle_in_transaction`, `idle_in_transaction_aborted`) and transaction; the
  statement_id and statement (redacted by the statement log's own code), statement_started_at,
  queued_since, session_started_at, last_activity_at; cancel_reason while a cancelled
  statement unwinds; result_partitions, open_result_streams, open_ingest_parts,
  retained_results, retained_rows; is_current. `hardcharger_cancel(session_id)` stops what a
  session runs and keeps it: its statement ends cancelled (`cancel_reason` `cancelled`, also
  in instrumentation), its result readers get an incomplete stream, partitioned results and
  ingest uploads in flight are aborted, and its next statement works; it returns whether
  there was anything to stop. `hardcharger_server_info()`: versions, instance and cluster
  ids, the instance tag, start time and uptime for everyone; the host (hostname, OS, CPU
  model and count, total and resident memory), database path, listen address and ports, TLS
  and mutual TLS, the server certificate's SHA-256 fingerprint, the web UI, the
  access-control store type and the session count for an administrator without
  `catalog_access` rules (NULL for everyone else). It and the instrumentation `instances`
  row come from one collection at startup, which now also records the CPU model (on ARM
  Linux, whose /proc/cpuinfo names none, from the CPU implementer and part: "ARM
  Neoverse-V1").
  Who sees and cancels what: an administrator without `catalog_access` rules, every
  session; anyone else, a restricted administrator included, its own principal's (the same
  user name and tenant), never a more privileged session. `hardcharger_sessions()` follows
  the same rule (a user used to see only the calling session). `test_introspection.py`.

- `result_retention_seconds` (default 3600, from 1 to 2592000): how long a retained
  (resumable) result is kept after its statement ends; the statement document's
  `expires_at` follows it. Flag, `HARDCHARGER_RESULT_RETENTION_SECONDS`, YAML, `--help` and
  `--print-options-json`.

- Instrumentation: `sql_executions.cancel_reason` (and in `execution_details` and
  `session_activity`): why a cancelled execution stopped (`client`, `timeout`, `killed`,
  `cancelled`, `session_closed`, `server_shutdown`). Tables from before get the column at
  startup.

- The session document says where the session's transaction stands (Chargewire §5.2,
  chargewire 6afe76d): `GET /chargewire/v1/sessions/{id}` and the session's creation answer carry
  `transaction`, `none`, `open` or `aborted`, as the engine has it, read after every
  statement, ingest, option change, commit and rollback. `test_rbac_set_role.py` checks it
  for a store user through an allowed, a refused and a failed statement; the conformance
  suite's ten new session tests pass on this server.
- Access-control introspection: table functions `hardcharger_grants()`,
  `hardcharger_role_members()`, `hardcharger_roles()`, `hardcharger_users()`,
  `hardcharger_policies()` and `hardcharger_effective_privileges([user_name])`, read from the
  store snapshot the server holds (no store query per call), and the SQL standard's
  `table_privileges`, `column_privileges`, `role_table_grants`, `applicable_roles` and
  `enabled_roles` with the standard's columns, in
  `_hardcharger_system.hardcharger_information_schema` (DuckDB's `information_schema` can't be
  extended, and this name shadows nothing). The administrator sees everything; a store user
  only grants to itself and the roles it holds, those memberships and roles, its own user
  row and policies on tables it can see; a tenant admin also everything of its own tenant
  (users, roles, memberships, grants, policies, its users' effective privileges) and nothing
  of another's; an administrator token with `catalog_access` rules
  only grants, ownerships and policies inside the catalogs its rules reach. Without an
  access-control store, every function returns no rows. The store records no grant times, so
  there is no `granted_at`. `test_rbac_introspection.py` (23 tests, PostgreSQL and DuckDB
  stores) covers each visibility rule with its positive twin, counting and filtering for
  another user's or another tenant's grants, and the standard views against the table functions.
- Code-signed macOS and Windows releases. In `hardcharger-macos-arm64.tar.gz`,
  `hardcharger-server` and `hardcharger` are signed with GizmoData's Developer ID (hardened
  runtime, secure timestamp) and notarized by Apple, so Gatekeeper accepts them; the server's
  only entitlement turns library validation off, so DuckDB can still load extensions a user
  `INSTALL`s. On Windows, `hardcharger-server.exe` and `hardcharger.exe` in both zips, and both
  MSIs, carry an Authenticode signature (SHA-256, RFC 3161 timestamp) from GizmoData's
  code-signing certificate in Azure Key Vault. Every `v*` tag signs, and a manual
  `server.yml` run with `sign` signs without publishing; the tests run on the unsigned
  binaries, which are signed before they are packed, so the tarball, the zips, the MSIs and
  `SHA256SUMS` all hold the signed files. Two jobs check the artifacts the release takes
  (`codesign`, the notarization ticket and `spctl` on macOS; `Get-AuthenticodeSignature` and
  `signtool verify /pa` on Windows on Arm, which also runs both platforms' signed
  executables), each first shown to refuse a modified binary, and a tag publishes nothing,
  and its release job fails, unless both pass. See "Code signing" in `docs/releasing.md`.

### Changed

- **Instrumentation keeps up**: the writer records tens of thousands of statements a second
  and stays as fast however large its tables grow. It wrote three statements per execution
  (insert the statement, insert the execution, update it at the end), each its own
  transaction, and each update scanned the whole `sql_executions` table, which has no index
  in the DuckDB file: on a laptop it managed ~580 statements a second into an empty file and
  ~250 with 5 million rows (a 100,000-statement run took 169 s after the clients finished),
  and PostgreSQL, through the postgres extension, ~130 a second, ~24 with 2 million rows
  (the extension read the table to find each row). Now it writes in
  batches, one transaction each: every event queued since the last write, with an
  execution that starts and ends within a batch folded into one row, rows of earlier
  batches updated by one statement per table, and the rows travelling as one JSON literal.
  In the DuckDB file each update reads only recent row groups (bounded by the start time);
  PostgreSQL gets native SQL, one round trip per batch, that its keys serve. Measured with
  `server/tests/bench_instrumentation.py` (16 sessions): the DuckDB file records every
  statement as fast as the clients run them (~22,000 a second) with 5 million rows already
  in the tables, and its writer alone does ~120,000 a second; PostgreSQL ~20,000 a second
  with 2 million rows, also as fast as the clients ran (~29,000 for the writer alone); the
  backlog is written within 0.2 s of the clients stopping. The DuckDB file gets no indexes: an ART key made inserts 2.5x
  slower and holds memory, for no faster update.
- Instrumentation's queue is bounded (128 MiB of records): past it, new records are dropped
  rather than held, counted in `hardcharger_server_info()` (`instrumentation_queued`,
  `instrumentation_dropped`, `instrumentation_failed`, administrators without
  `catalog_access` rules) and on `/metrics` (`hardcharger_instrumentation_queue_depth`,
  `hardcharger_instrumentation_dropped_total`, `hardcharger_instrumentation_failed_total`),
  and logged at most once a minute. A statement never waits for its record. At shutdown
  the backlog is written for up to 30 seconds; what is left then is dropped and counted,
  and the instance's sessions and executions are closed in the tables all the same.
- A batch that fails is retried in halves, so one bad record loses only itself; text that
  isn't valid UTF-8 (a statement cut at 4,000 bytes can split a character) is stored with
  U+FFFD instead of failing its row. In PostgreSQL, a statement or execution whose parent
  row was never written (dropped from a full queue) is left out instead of failing its
  batch on the foreign key.
- A session's `stop_time` is when it ended, taken by the server, not when its row was
  updated.

- **One id everywhere, for statements too**: instrumentation keys statements and executions
  by the Chargewire ids clients hold, not by UUIDs of the server's own, so a `q_...` from
  `Chargewire-Statement-Id`, an error response or `hardcharger_active_connections()` finds the
  statement in `_hardcharger_instr`. `sql_executions.execution_id` is the id of the request
  that ran it (`q_...`); `sql_statements.statement_id` is that same `q_...` for a submitted
  statement (statement and execution share it) or the prepared statement's `p_...` (one row,
  with an execution per execute request, each under its own `q_...`). A request carrying
  several statements is one statement row (`q_...`) whose executions are numbered by place in
  the script: `q_....1`, `q_....2`, ... (a `SET hardcharger.*` or `KILL SESSION` among them
  takes its number but runs no execution); one statement alone has no suffix. Statements the
  server runs for itself (init SQL, access-control internals, bookkeeping) are still not
  recorded. The columns are `VARCHAR` (`instance_id` and `cluster_id` stay UUIDs), in the
  DuckDB file, DuckLake and PostgreSQL schemas alike; a table with UUID statement or
  execution ids is refused at startup with what to do (drop or rename the instrumentation
  tables, or use a new instrumentation database). The query log's lines carry the same ids:
  `statement_id` (`q_...`, or `q_....N`) on statement, success and failure lines, and
  `prepared_id` (`p_...`) on prepare lines and on a prepared statement's executions. The SDK
  tells the engine these ids (chargewire `feat/instrumentation-chargewire-ids`:
  `EngineSession::SetStatementId()`, and the prepared id is chosen before preparing).
  `test_instrumentation.py` looks up a submitted statement, a prepared statement's three
  executions, a three-statement script, failed, refused and cancelled statements and the log
  lines by the ids the client got, and checks that both kinds of old table are refused; the
  same tests fail against the previous server.

- **Browser sign-in moved into the Chargewire protocol, on the main port** (Chargewire §4.3,
  capability `oauth_browser`; the SDK at chargewire `feat/oauth-in-protocol`). Clients create a
  flow (`POST /chargewire/v1/auth/oauth/flows`), the person signs in with the identity provider,
  which redirects to `GET /chargewire/v1/auth/oauth/callback`, and the client collects
  Hardcharger's own access token once with the flow's poll secret (never in a URL); the
  provider's ID token no longer reaches clients. The server sends the provider `state`, PKCE
  (S256) and a `nonce` (checked in the ID token), exchanges the code as before, and signs the
  user in as `token_exchange` does (JWKS, issuer, audience, `token_authorized_emails`, role,
  store users); the session's `auth_method` is `oauth_browser`. **The redirect URI to register
  with the identity provider is now `<oauth_base_url>/chargewire/v1/auth/oauth/callback`**:
  `oauth_base_url` is the server's public URL (default `http(s)://localhost:PORT`), and
  `oauth_redirect_uri` still overrides it. `oauth_instance_id` still prefixes the state for a
  shared callback proxy, and with `oauth_base_url` set the redirect back to a web page is
  absolute on it. New: `oauth_provider_name` (discovery's `auth.oauth_browser.provider`, the
  UI's "Sign in with NAME") and `oauth_max_flows` (sign-ins in progress at once, default
  10000, and at most 100 per client address; beyond, `429 rate_limited`).
  `hardcharger_server_info()` has `oauth_enabled` (BOOLEAN) for `oauth_port`.
- `hardcharger --auth-type external` uses that flow on the server's own port and says which
  provider it waits for; it refuses a server without `oauth_browser`.
- Web UI: **Sign in with <provider>** (or "single sign-on") beside the user name and password
  when the server offers browser sign-in: the page starts a flow with `return_to` set to
  itself, keeps the poll secret in the tab, and on its return (the flow id in the URL
  fragment, removed at once) collects the token or shows why the sign-in failed.
- **Chargewire 1.0.0** (chargewire `spec/v1.0`). The protocol's shape fixed for its first stable
  version, with no fallbacks for the drafts:
  - A statement that fails while running is `422 execution_error` (was `500`); `500` is now
    `internal_error`, for the server's own faults (an engine internal error, a result
    Hardcharger itself could not build). `statement_cancelled` and `statement_timeout` are
    `409`, and a statement cancelled before its submit is answered (a `KILL SESSION`,
    `hardcharger_cancel()`, its timeout, a session cancel) answers with that error and its
    `cancel_reason`, no longer a `200`/`201` document.
  - Server-info keys of Hardcharger's own take its prefix: `hardcharger_instance_id` and
    `hardcharger_access_control` (were `instance_id` and `access_control`), `duckdb_version`
    (was `engine` and `engine_version`), and `server_read_only` says whether the server
    runs read-only; `protocol` and `protocol_version` are gone (discovery has them). The
    client's `.info` reads `duckdb_version`.
  - The Chargewire session option is `duckdb_arrow_lossless_conversion` (was
    `arrow_lossless_conversion`; the SQL `SET SESSION arrow_lossless_conversion` is DuckDB's
    and keeps its name).
  - Discovery has no `draft` field, and no `result_retention` capability (retention is core);
    a partitioned ingest commits with `{"part_count": n}`; a partition the result doesn't have
    is `partition_not_found`; `client_certificate_required` is `certificate_required`.
  - `Chargewire-Query-Tag` (an ASCII JSON object, at most 4 KiB) is recorded as a submitted
    statement's query tag in the instrumentation tables, ahead of `SET hardcharger.query_tag`;
    a malformed one is refused with `400`.
  - The command-line client's own error codes take the protocol's `client_` prefix
    (`client_connection_failed`, `client_tls_failed`, `client_protocol_error`, …), and so do
    the web UI's (`client_transport_error`, `client_protocol_error`, `client_sign_in_failed`).
  - Web UI: the vendored JavaScript client moves to chargewire-js `4a27d4d` (Chargewire 1.0.0, on
    browser sign-in); browser sign-in's own failures take the `client_` codes too, and a flow
    state the page doesn't know is polled on (Chargewire §12) rather than refused; the
    About dialog drops the draft label, an `invalid_token` or `session_ended` with
    `token_revoked` says the sign-in was revoked, a reason the UI doesn't know reads as an
    expired sign-in, and a statement timeout says so.
  - Without a signing key, `CREATE SCOPED TOKEN` is `501 not_implemented` (was
    `execution_error`).
  - CI: the conformance suite's new one-signal drain and access-control tests run against
    Hardcharger (`--shutdown-grace-period-seconds`, the DuckDB access-control store).

- `KILL SESSION` runs `hardcharger_cancel()`'s cancel first (one implementation), then ends
  the session: what it runs stops (within milliseconds for a CPU-bound statement), its
  statement ends cancelled with `cancel_reason` `killed` (it used to fail with
  `session_ended`), its result streams are cut off, its partitioned ingests and uploads are
  aborted, and then every request naming it, a statement's status or result included, gets
  `session_ended` (`killed`); a DELETE of it answers 204. Ending alone never stopped the
  work: tests fail with the cancel taken out of KILL's path.

- An error a function raises while the rows are read, when it is DuckDB's `Permission
  Error`, is `permission_denied` (403), not `execution_error`.

- Store users (tenant users included) read the views in `_hardcharger_system`
  (`hardcharger_index_info`, `hardcharger_view_definition` and the new ones) without a grant:
  the catalog is read-only and its views read with the reader's rights, so each lists only
  what that user may see. They used to be refused (no SELECT privilege on the view), while
  `catalog_access` principals could already read them.
- The transaction a session reports (the session document, and the
  `hardcharger_sessions` metric's `idle_in_transaction` and `idle_in_transaction_aborted`
  states) is the one DuckDB has: a syntax error inside a transaction leaves it open
  (DuckDB forgives it), where any failure used to count as aborted. The server's own
  tracking is gone; it reads the Chargewire SDK's (`test_metrics.py` covers the syntax
  error).

- With `autocommit` false, a SQL `COMMIT` or `ROLLBACK` starts the next transaction, as
  `POST .../commit` and `.../rollback` do (chargewire §5.5); the session used to drop out of
  manual-commit mode after one.

- Web UI: the vendored `@gizmodata/chargewire` is chargewire-js d2fb3b7 (was 2b96f0a), with
  `transactionState()` and the session document's `transaction`, plus the client's changes
  in between: an explicit port 443 kept on plain HTTP, exact wide integers in JSON
  parameters, and client-certificate sign-in through the client.
- Releases take release-candidate tags, `vX.Y.Z-rc.N` (the next is `v2.0.0-rc.1`), as well as
  `vX.Y.Z`. `server/CMakeLists.txt` holds the suffix in `HARDCHARGER_VERSION_SUFFIX`, and every
  reported version (`--version` of the server and the client, `HARDCHARGER_VERSION()`, discovery,
  server-info, instrumentation, the web UI and its tarball's name, the Windows version strings)
  is the full `2.0.0-rc.1`; the MSI's numeric ProductVersion is `2.0.0.1`. A candidate is a GitHub
  pre-release and pushes images `:X.Y.Z-rc.N` and `:sha-<short>`, never `:latest`; a release
  still pushes `:X.Y.Z` and `:latest`. The release notes come from the CHANGELOG heading matched
  as text, not as a regex (its dots used to match any character), and a tag whose version or
  CHANGELOG section is wrong now fails in the workflow's first job instead of after the matrix.
  The version arithmetic is `.github/scripts/release.sh`, tested by `test-release.sh` on every
  run; docs/releasing.md describes the process.

- Faster remote throughput (chargewire d25f797, chargewire-adbc da6b4a6; docs/benchmarks.md,
  2026-10-19): compressed results compress only the buffers a sample shows are worth it
  and send the rest by reference; a split result's partition count follows its size; the
  Go/Python driver decompresses batches in parallel, defaults to `auto` compression
  (lz4_frame near, zstd far), up to 32 result partitions and `auto` ingest parts, and
  uploads in 16,384-row slices.

- Connections set TCP_NODELAY (chargewire 58082fa): every small request (discovery, a status
  poll, `SELECT 1`) waited ~40 ms on Linux for the client's delayed ACK.

- `bench/remote/serve.sh` stops each server by the PID it recorded, never by pattern.
  New: `run_cases.sh` (a list of cases against one system), `build-from-source.sh` (build
  the server or driver on a benchmark VM), `midsize.py` (partition overhead on mid-sized
  results).

- The Hardcharger™ bull logo. The brand kit (logos, wordmark, icons, social images; light and
  dark variants) is in `docs/assets/brand/`. The README's banner is the horizontal mascot
  lockup, light or dark to match the reader's GitHub theme (it was a drawn SVG card), and its
  web UI screenshots are refreshed. The web UI shows the head lockup in its header and the
  stacked mascot on the sign-in page and at the top of About (the original raster art, as
  WebP; the server now serves `.webp` as `image/webp`), each in its light or dark variant to
  match the theme; About also says "© <year> GizmoData LLC. All rights reserved.", with the
  year of the build. Its icons are new (`favicon.ico`, `favicon.svg`, `apple-touch-icon.png`)
  with a web app manifest (`manifest.json`, 192 and 512 px icons), in place of `favicon.png`.
  The embedded UI grows by about 300 KiB gzipped. On Windows, `hardcharger-server.exe` and
  `hardcharger.exe` carry the bull's head as their icon, and the MSI shows it in Installed apps
  and in its dialogs' banner and welcome panel.

- `KILL SESSION` naming the session that runs it is still refused, now with SQLSTATE `55000`
  (object not in prerequisite state; it was `42P01`, undefined table) and "A session can't
  kill itself; disconnect (or close the connection) instead." (it was "Cannot kill your own
  session"). `test_admin_cannot_kill_own_session` checks both, and that the session still works.

### Removed

- **DuckLake as an instrumentation backend.** Instrumentation has two backends: the DuckDB
  file next to the database (the default, for development or a single server) and
  PostgreSQL, recommended in production and for any cluster of more than one replica. An
  `instrumentation_catalog` that names a DuckLake catalog (or any catalog but PostgreSQL)
  now stops the server at startup with what to use instead. Catalog logging still writes to
  DuckLake.

- The separate browser sign-in server and its port (`oauth_port`, default 31339), its
  GizmoSQL 1.x routes (`/oauth/initiate`, `/oauth/start`, `/oauth/callback`,
  `/oauth/token/<uuid>`) and `oauth_disable_tls` (`--oauth-port`, `--oauth-disable-tls`,
  `HARDCHARGER_OAUTH_PORT`, `HARDCHARGER_OAUTH_DISABLE_TLS`). The client's `--oauth-port`,
  `--oauth-base-url`, `HARDCHARGER_OAUTH_PORT` and `HARDCHARGER_OAUTH_BASE_URL` are gone too.
  A redirect URI registered for the old port must be replaced (see above).

### Fixed

- `--licenses` on Windows prints the notices byte for byte, as on Linux and macOS: the Windows
  checkout had turned `THIRD_PARTY_NOTICES.md` to CRLF line ends (git's `core.autocrlf`), so
  the binaries embedded those, and stdout in text mode then wrote `\r\r\n`. A
  `.gitattributes` keeps the file LF in every checkout, and both binaries write the notices
  with stdout in binary mode.
- The server builds with clang against libstdc++ 14 (Ubuntu 24.04's): chargewire's build-time
  OpenAPI tool instantiated a `std::pair` of an incomplete type, which libstdc++ 14 refuses
  (chargewire `0e8dc87`; the served document is unchanged).
- From the chargewire 1.0.0 release branch (`third_party/chargewire` at `release/v1.0.0`): a
  retained result is expired from its `expires_at` on (Chargewire §6.5), where the SDK refused
  new reads only after its next sweep, up to 5 seconds later; and an idempotent replay of a
  submit or execute (§6.7) carries `Chargewire-Statement-Id`, as every statement response does.
- Web UI: once the editor's tabs no longer fit, clicks on them and on **New tab** work in
  Safari. The tab bar scrolled as a whole, and Safari's overlay scrollbar sat over the bottom
  of the tabs and the bottom-aligned **New tab** button and took their clicks (the e2e "at most
  20 tabs" test lost 1 or 2 tabs in about 40% of WebKit runs). Only the tabs scroll now, with
  no visible scrollbar (a mouse wheel, a sideways swipe or keyboard focus scrolls them), the
  shown tab is always scrolled into view, and **New tab** and the help button stay put after
  them, outside the scrolling part (and outside the `tablist`, which now holds only tabs).
- The Windows zips no longer carry jwt-cpp's headers (`include/jwt-cpp/`) and CMake package
  files (`cmake/`): the package step took the whole `cmake --install` tree, which jwt-cpp's
  install rules add to; it now copies the two executables, and checks the zip's top level.
- A retained result that expires (`result_retention_seconds`) while a client is reading it
  no longer cuts that read: the read gets every batch and the end of the stream, and only
  reads that start afterwards get `410 result_expired`. The expiry sweep (every 5 s)
  dropped the batches at once, so a read in progress ended without the end-of-stream
  marker ("incomplete chunked read") for a statement that had succeeded; Windows CI hit it
  in `test_result_retention_seconds_sets_expires_at_and_the_expiry`. The batches are now
  freed when the last read that started before the expiry ends. Chargewire SDK fix (the
  `third_party/chargewire` bump); `test_a_read_in_progress_when_the_result_expires_runs_to_the_end`
  stalls a 64 MB read across the expiry.

- The sensitive-path guard no longer refuses harmless string literals. It used to scan the
  SQL text for literals that looked like paths, and a literal with no directory part is
  relative to the working directory, so a server whose working directory holds a protected
  path (the Docker image's is its home, with `~/.ssh` in it) refused, as "user credential
  store", every literal with a `{` (JSON, regex quantifiers such as `'^[0-9]{3}$'` or
  `'(\d{2})'`, `format('{:,}', n)`), `'*'` and `'.*'`, in queries, views and masking
  policies alike. SQL text is no longer scanned for paths at all (see Security), so
  literals, `'~/.ssh/id_rsa'` used as a value included, work as anywhere else.
  `test_sensitive_path_fs_layer.py` and `test_sensitive_path_guard.py` cover them, with the
  server's working directory a home holding `~/.ssh`.

- The `hardcharger` CLI exits when a script starts it in the background
  (`hardcharger ... -c 'SELECT 1' &`). A non-interactive shell starts background jobs
  with SIGINT ignored, and the client's Ctrl-C watcher was woken at exit by a SIGINT to
  its own thread, which an ignored SIGINT never delivers: the client printed its result
  and then waited forever. With SIGINT ignored from the start the client starts no
  watcher (there is no Ctrl-C to take); if it is ignored later, shutdown restores the
  default action for its one wake signal and then puts the ignore back. Ctrl-C still
  cancels a running statement. `test_client_cli.py` runs a background job four ways
  (plain, stdin from /dev/null, from a closed pipe, a script on a pipe), and two client
  unit tests cover the watcher with SIGINT ignored.

- CREATE VIEW in catalog `x` over a schema also named `x` (`CREATE VIEW x.x.v AS SELECT *
  FROM x.x.t`) fails, as it does on plain DuckDB 2.0 (DuckDB 1.5 creates it): DuckDB drops
  the view's own catalog from the names in its query and then finds `x.t` ambiguous.
  Hardcharger's error now says what happens and what works (create the view in another
  catalog, or rename the schema), where DuckDB's message said to qualify a name that
  already was; `docs/migrating-from-gizmosql.md` documents it.
  `test_view_catalog_schema_same_name.py` covers it with access control on and off.

### Security

- A failed instrumentation or catalog-log write no longer logs the password of the
  catalog's connection string: PostgreSQL's connection errors quote it
  (`Unable to connect to Postgres at "host=... password=..."`), and the warning now masks
  it as the query log does (`password=***`).
- The private-file guard now also covers extensions that open files outside DuckDB's file
  system. `sqlite_scanner` opens the file with SQLite's own library, so `ATTACH '<path>'
  (TYPE sqlite)`, the `sqlite:` path prefix, and the `sqlite_scan` / `sqlite_query` /
  `sqlite_attach` table functions bypassed the file-system guard; a SQLite file created
  where the database's WAL goes made a committed INSERT vanish after a crash and restart.
  These are refused at plan time, once the path is resolved, whenever it names one of the
  server's own files or a sibling (the store, database, instrumentation and log files, with
  their WAL and temporary siblings), by every spelling (computed, `..`, relative, symlink,
  hard link, case, Windows 8.3). Attaching an unrelated SQLite file still works. DuckDB-
  storage attaches are unchanged (the file-system guard already covers them). Tested as the
  administrator and as a file-system-privileged user, each with a positive twin.
- The sensitive-path guard (`block_sensitive_paths`, on by default) now checks every path
  in DuckDB's file system, as GizmoSQL 1.x's does, instead of scanning the SQL text for
  path literals. The text scan missed every path the statement computes: `query('…')`, a
  table macro's or view's argument, a prepared statement's parameter, a variable, a
  concatenation, `file_search_path`. So an administrator, whom the guard holds too, could
  read `~/.ssh`, cloud CLI credentials, `/etc/shadow` or `/proc` by spelling the path
  indirectly. Now every open, stat, listing, glob, copy, move, remove and
  directory change is checked by the path DuckDB resolved, for every principal, after
  `..`, `~`, symlinks, second hard links and case folding: a glob reaching into a protected
  directory from above leaves those matches out, and one whose fixed part is protected is
  refused. The `sqlite_scanner` plan-time guard also refuses protected paths (`ATTACH …
  (TYPE sqlite)`, `sqlite:`, `sqlite_scan`, `sqlite_query`, `sqlite_attach`). `SET
  secret_directory` stays refused after startup. Not checked, as before: the server's
  startup and the operator's init SQL, and files `postgres_scanner`'s libpq reads itself
  (`~/.pgpass`, `passfile=`, `sslkey=`); the README says so.
  `test_sensitive_path_fs_layer.py` runs against a fake home of dummy credential files:
  each way of reaching a file, as the administrator and as a file-system-privileged user,
  is refused, and each has a twin on a server with the guard off that reads the file.

### Documentation

- README: "Why Hardcharger instead of Quack?", a feature comparison with DuckDB's Quack
  extension (`e7a9be3f8c`, the commit DuckDB 2.0 pins), and docs/hardcharger-vs-quack.md with
  the versions and the checks behind each row, run against live Quack and Hardcharger 0.3.0
  servers. Features only, no throughput figures. The doc also shows DuckDB attaching
  Hardcharger through an ADBC extension (Columnar's `adbc` or Query.Farm's `adbc_scanner`) with
  hardcharger-adbc's driver library, with examples run against Hardcharger 0.3.0.
- README: "Where Hardcharger is faster", under "Why Hardcharger instead of Quack?": the five
  shapes of the 2026-10-19 benchmark where Hardcharger beat Quack (SF1 fetch and load over the
  LAN and the WAN, SF10 fetch over plaintext), with the conditions, and a link to the full
  results, including the shapes where Quack is faster. Each median recomputed from
  `bench/remote/results/2026-10-19-throughput-2/`.

- Bulk ingest answers `415 unsupported_arrow_type` (Chargewire §8.1) for an Arrow type
  DuckDB can't keep, where `decimal256` (any precision) and dense unions, also nested in a
  list, struct or dictionary, were a `400 sql_error` from inside DuckDB. chargewire e354e97:
  the DuckDB backend lets through only the types DuckDB's Arrow scan reads and refuses
  any other before a table is touched. `test_bulk_ingest.py` and the conformance suite's
  two new ingest tests cover it.

- `--metrics-port N` (or `HARDCHARGER_METRICS_PORT`, or `metrics_port` in the file)
  without `--enable-metrics` served nothing, and the ready line said `metrics_port=`.
  Saying where `/metrics` listens now turns metrics on: a `metrics_port` other than 0, or
  a `metrics_bind_address`, sets `enable_metrics` unless it is set itself. An explicit
  `enable_metrics` false still wins, and the startup log says the port is unused. The
  ready line says `metrics_port=off` when metrics are off and `none` for metrics in SQL
  only (`metrics_port` 0), and `oauth_port=off` without the OAuth server.
  `test_metrics_configuration.py` covers each source and case.

- A session has one id: the Chargewire session id its client holds (`s_...`, from the
  session document). `KILL SESSION '<id>'` with that id said "not found", because the
  server kept a UUID of its own, which only `HARDCHARGER_CURRENT_SESSION()` showed.
  `HARDCHARGER_CURRENT_SESSION()`, `hardcharger_sessions()`, `KILL SESSION`, the log
  lines' `session_id`, the instrumentation tables (`sessions`, `sql_statements` and the
  views over them) and the catalog log's `session_id` all carry the Chargewire id now
  (chargewire e1775b3: the SDK hands it to the engine). Those `session_id` columns are
  `VARCHAR`; an instrumentation or log table that Hardcharger 0.3.0 created with UUIDs is
  refused at startup, saying to drop it or use a new database (its rows' ids match no
  session anyone holds). `test_kill_session.py` checks one session's id in the session
  document, `HARDCHARGER_CURRENT_SESSION()`, `hardcharger_sessions()`, the instrumentation
  tables, the log and `KILL SESSION`.

- No GizmoSQL-era (Flight SQL) names in logs or instrumentation: bulk-ingest log lines
  carried `flight_method=ingest` beside `kind=ingest` (now only `kind`), and the
  instrumentation table `sql_statements` named its column `flight_method`; it is
  `statement_kind` (`statement` or `prepared`, the Chargewire endpoint a statement came by).
  A 0.3.0 instrumentation table is refused at startup in any case, as its session ids are
  UUIDs (above: drop it); so is one whose `session_id` is already `VARCHAR` but still has
  `flight_method`, as its statement ids are UUIDs (Changed: one id everywhere). No
  metric label had the name. `test_instrumentation.py`
  and `test_bulk_ingest.py` cover it.

- `INSTALL` works without `HOME` (services, containers): DuckDB keeps extensions and
  persistent secrets under `HOME` and, without it, refused every `INSTALL` ("Can't find the
  home directory at ''", a 500) and kept persistent secrets relative to the working
  directory. With `HOME` unset, DuckDB's `home_directory` is now the account's home (the
  password database, the home the sensitive-path guard already protects); with no
  writable home at all (also `HOME=/` for a container run as a user the image has no
  account for), `extension_directory` and `secret_directory` are `.duckdb/extensions` and
  `.duckdb/stored_secrets` in the database file's directory (the working directory for an
  in-memory database). The startup log says which, and warns when neither is writable.
  `test_extension_directory.py` covers both cases with `HOME` unset or unusable.

- `hardcharger`: after a `KILL SESSION` (or another `session_ended`), the statement it caught
  printed the server's "Sign in again and open a new session to re-authenticate" right below
  the client's "a new session is open". The client has done both by then; it now says "The
  statement did not complete: its session ended (killed). It was not run again; run it again
  to run it in the new session." `test_client_cli.py` checks the whole message.

- Tests now pick listen ports collision-free across concurrent runs on one machine. Each
  server's port was taken from a fixed range (20000+) split only between one run's
  pytest-xdist workers, so a second run (another checkout, a non-xdist run) reused the same
  ports: a bind failed with "Address already in use", or a client signed in to the other
  run's server and got `invalid_credentials`. `free_port()` now holds a machine-wide
  advisory lock on each port it hands out (a lock file named after the port, released when
  the process exits) and still probes that nothing is bound, so two full suites run at once.
  (The server also logs its bound port in its ready line, for a run that lets the OS choose.)

- `lz4_frame` Arrow buffer compression beside `zstd` (Chargewire §8.2, capability
  `ipc_compression_lz4_frame`), with the client's codec preference list in
  `Chargewire-IPC-Compression` (chargewire d25f797).

## [0.3.0] - 2026-10-18

A built-in web UI, client certificates as identity (mutual TLS), a DuckDB-file
access-control store for single servers, faster remote transfer (split results and
partitioned uploads by default), Windows builds, and the `hardcharger` command-line client,
TLS by default. Security fixes from adversarial reviews: metadata follows privileges,
`CREATE VIEW` needs SELECT on what a view reads, `catalog_access` holes, and SQL can no
longer reach the server's own files (see Fixed).

### Added

- A refused token says why (Chargewire §4.2): after `ALTER USER ... WITH PASSWORD`, `ALTER
  USER ... DISABLE`, `DROP USER` or `DROP SCOPED TOKEN`, the session's own token gets `401
  invalid_token` with a `reason` (`credentials_changed`, `principal_dropped`,
  `token_revoked`), and an expired token `token_expired`. Before, only a token from a new
  sign-in, used on the old session, learned the reason (from `session_ended`). Only a
  token this server signed and that nobody altered gets a reason; one signed with another
  key or with a changed signature gets none, whatever user it names. A session opened with
  a scoped token now ends when the scope expires (`session_ended`, `token_expired`)
  instead of refusing each statement. `test_token_refusal_reasons.py` (8 tests), and the
  conformance suite's expired-token case.

- `hardcharger`: when the server refuses the sign-in's token it says why, from the reason,
  e.g. "The server no longer accepts this sign-in: the user's password or credentials
  changed (credentials_changed). Sign in again (.connect)."; a session the server ended
  reads "the server ended this session: an administrator ended it (killed)".

- `hardcharger`: HUGEINT and UHUGEINT print as exact integers with
  `arrow_lossless_conversion` on (DuckDB's lossless form, Arrow's opaque 16-byte type), in
  every output mode (unquoted numbers in JSON, right-aligned in boxes, type
  `hugeint`/`uhugeint`); they printed as raw bytes.

- Allowed CORS origins (`cors_origins`) get `Access-Control-Allow-Credentials: true`, preflights
  included (Chargewire §9.5), so a page on another origin can sign in with the user's client
  certificate (`credentials: "include"`). Other origins still get no CORS headers. The README's
  mTLS section says such pages need `mtls_require_client_cert: false` (a preflight carries no
  certificate). From chargewire `ec318ff`; CI runs the conformance suite's credentials tests with
  `CHARGEWIRE_TEST_SERVER_CORS_FLAG=--cors-origins`.

- Client certificates as identity (Chargewire §4.4): with `mtls_ca_cert`, the
  `client_certificate` grant signs a client in with its verified certificate and no
  password. `mtls_identity_source` (`san_email`, the default; `san_uri`; `subject_cn`) says
  where the identity comes from; a certificate with none or several values is refused.
  `mtls_admin_identities` sign in as the administrator; under access control any other
  identity must be an enabled store user (`CREATE USER "joe@example.com"`, no password
  needed), and grants decide what it may do; without access control nothing else signs in.
  The tokens carry RFC 8705's `cnf` (`x5t#S256`) and work only on connections presenting the
  same certificate. `mtls_crl_file` refuses revoked certificates at the handshake, is reloaded
  when the file changes (looked at every 5 s), and reaches open connections at their next
  request. `mtls_require_client_cert` (default true) and `mtls_require_identity_match`
  (default false: a password or token sign-in over a certificate must be for its identity).
  Certificate sign-ins, allowed and refused, are audit records (`kind: authentication`,
  `method: client_certificate`, the identity, subject, issuer, serial and thumbprint).
  A session opened with a bound token is used only with tokens bound to the same certificate,
  and a scoped token (`CREATE SCOPED TOKEN`) minted over a bound token carries its `cnf` too.
  `hardcharger_sessions()` shows `client_certificate` as the auth method. Tests:
  `test_mtls_identity.py` (42), and the conformance suite's `test_mtls.py` (41).
- From the security review: certificate sign-in is opt-in (`mtls_certificate_sign_in`,
  default false; `mtls_admin_identities` needs it), so `mtls_ca_cert` alone keeps mTLS a
  transport check. CRLs cover every certificate of the chain, and a CA without one is refused
  unless `mtls_crl_allow_missing_ca_crls`; open connections are re-checked when a CRL passes
  its nextUpdate. Identities are printable ASCII. A session takes only tokens bound as its
  opener's was, so a scoped token always carries the binding of the request that minted it,
  and a bound session can't mint `FOR USER` another user. Certificate refusals are security
  warnings and audit records (user, token id, thumbprint, peer), and a token is logged as
  validated only after its certificate checks.
- Second review: SPIFFE IDs (`spiffe://…`, any URI-form name) can be access-control users;
  they are always system scope, a tenant admin can't create or drop one, and a role can't be
  named like one. Certificate refusals are rate-limited per source by the SDK (summaries carry
  `suppressed`), and nothing else logs them per request; the handshake refusing a client
  certificate is an audit record (`the TLS handshake refused a client certificate`). CRL
  files: the newest CRL per CA, a CA's CRL must be signed by it, no delta CRLs (the SDK).
- Third review: handshake refusals are rate-limited by the client's address (IPv6 /64), not
  by the unverified certificate, and every client-supplied field of a refusal record is cut
  at 512 bytes; a refused password sign-in logs at most 256 bytes of the user name. A failed
  CRL reload is retried. A scoped token bound to a certificate can't be exchanged (as user
  `token`'s password) over another one. URI identities (SPIFFE IDs) must match a user name
  exactly, case included; e-mail and CN identities still ignore ASCII case. CI runs
  `chargewire-sdk-tests` (the limiter's unit tests), under TSan too.
- The `hardcharger` client: `--auth-type mtls` (or `authType=mtls` in a URI) signs in with
  the `--mtls-cert` certificate, and signs in again with it when the server ends the session.
- The built-in web UI: `web_ui` (`--web-ui`, `HARDCHARGER_WEB_UI`, off by default) serves a
  browser UI at `/ui` on the server's own listener (same port, origin and TLS certificate as
  Chargewire): a SQL editor with tabs and cancel, a results grid that copies in every browser,
  a schema browser that follows access control, CSV/TSV/JSON/Parquet exports, the session
  list, and sign-in with a password or, under mutual TLS, a client certificate. Its source is
  in `ui/` (folded in from the hardcharger-ui repository with its history), styled in
  GizmoData's brand with Inter embedded (SIL Open Font License 1.1), with Hardcharger™ and
  GizmoData™ marked on the wordmark, the badge and a trademark notice in its footers. CI builds it once per
  run and every server build in that run embeds it (`-DHARDCHARGER_WEB_UI`): CMake checks each
  file against the tarball's manifest, embeds it gzipped and logs the content SHA-256. The
  server answers gzip to clients that accept it and inflates (zlib 1.3.2) for those that
  don't, with an ETag per representation and `304` for `If-None-Match`. Answers follow the
  UI's serving contract: `index.html` for the app's routes under `/ui/`, hashed assets
  immutable, everything else revalidated, 404 (never cached) for missing files, and a strict
  Content-Security-Policy and security headers on every answer; nothing at all when off.
  A build without the UI refuses `web_ui`. The Chargewire SDK gained `plain_handler`, through
  which the server answers GET and HEAD outside `/chargewire`, with the request's headers. Under
  mutual TLS the page needs a client certificate like any client, and offers certificate
  sign-in when `mtls_certificate_sign_in` is on. Tests: `test_web_ui.py` and
  `web_ui_test.cc` on the server; the UI's lint, typecheck, unit tests and Playwright e2e in
  Chromium and WebKit against the server built in the same run. Releases attach the UI's
  own tarball (`hardcharger-ui-<version>.tar.gz`) and its content SHA-256. The Windows
  builds embed it too.

- `hardcharger`, the command-line SQL client: GizmoSQL 1.x's `gizmosql_client` on Chargewire
  SQL, with the same options (in Hardcharger's names: `HARDCHARGER_HOST`, `_PORT`, `_USER`,
  `_PASSWORD`, `_TLS`, `_TLS_ROOTS`, `_OAUTH_PORT`, `_SESSION_TAG`, `_QUERY_TAG`;
  `hardcharger://` URIs; `~/.hardchargerrc`, `~/.hardcharger_history`), dot commands, output
  modes, heredoc/pipe/`-c`/`-f` scripting and exit codes, the pager, history, completion,
  syntax highlighting, query and session tags, TLS and mutual TLS, and the server's
  browser sign-in (`--auth-type external`). Ctrl-C cancels the running statement through
  Chargewire's cancel and the shell goes on. It ships in the tarballs' `bin/` next to
  `hardcharger-server`, and the image has both on `PATH` (the entrypoint stays the server).
  docs/migrating-from-gizmosql.md maps the names and lists what behaves differently.
- GizmoSQL 1.x's client tests, ported: `test_interactive_client.cpp` (115 cases, as C++
  against the client's classes), `test_client_cli.cpp` (18), `test_client_config.cpp` (5),
  the 4 client cases of `test_instance_session_query_tags.cpp`, and `test_client_shell.sh`
  (64 assertions), all against a real hardcharger-server; plus the shell at a terminal
  (pexpect), TLS, mutual TLS, browser sign-in and session-recovery cases.
- replxx (release-0.0.4), the client's line editor, built by `scripts/build-deps.sh` and
  cached with DuckDB and Arrow.
- Results split into partitions that a client reads at once over separate connections
  (Chargewire §6.10, capability `result_partitions`): `max_result_partitions` (default 32,
  1 never splits) caps the split. With Chargewire's drivers' `result_partitions` option,
  one large result uses several network flows and client cores.

- `hardcharger-server --print-options-json`: every option with its group, flag,
  `HARDCHARGER_*` variable, YAML key, type, default and description, as JSON. The
  documentation's configuration reference is generated from it, so it can't drift from the
  server (`test_server_cli.py` checks it lists exactly what `--help` lists).

- `hardcharger --result-partitions N` (`HARDCHARGER_RESULT_PARTITIONS`): the command-line
  client reads a large result over up to N connections at once, in the same order.
- Partitioned ingest (Chargewire §8.3, capability `partitioned_ingest`): one bulk load sent
  over several connections at once and inserted from all of them in parallel, in one
  transaction, all or nothing. Access control checks it like any ingest, and every part is
  bound to its session. Chargewire's drivers use it for large uploads by default.
- `session_ended` errors carry their `reason` (Chargewire §5.6): `killed` (KILL SESSION),
  `principal_dropped` (the user was dropped or disabled), `token_revoked` (a scoped token
  revoked), `token_expired` (a scoped token expired), `credentials_changed` (anything else
  access control revoked).
- DuckDB's httpfs, ducklake, postgres scanner, autocomplete and tpch extensions are built
  into the server, next to parquet, json and icu, at the commits DuckDB's own build of
  the pinned DuckDB uses. They work offline and in air-gapped deployments, with no
  extension repository (the pinned DuckDB is a pre-release, which the repository may not
  serve), and their libraries (libcurl, libpq, CRoaring) are linked in statically. `LOAD`
  of a built-in extension is a no-op; `INSTALL` is DuckDB's download, so offline it fails
  and is not needed.
- Each GitHub Release carries a `SHA256SUMS` file (`sha256sum -c` format) for its
  tarballs.
- `ghcr.io/gizmodata/hardcharger:main` and `:sha-<commit>`: the development image, pushed
  for each commit on `main` that passes every CI gate (ghcr.io only).

- Windows x64 and arm64 builds (MSVC): `hardcharger-windows-{amd64,arm64}.zip` (bin\
  with `hardcharger-server.exe` and the `hardcharger.exe` client, LICENSE,
  CHANGELOG.md) and an MSI of each that installs under Program Files and puts `bin\` on
  the PATH (unsigned for now). On Windows the console's Ctrl+C and Ctrl+Break stop the
  server as SIGINT and SIGTERM do elsewhere (drain first when `graceful_shutdown` is on, a second one stops at
  once); closing the console or shutting Windows down stops it at once. Outbound HTTPS
  (OpenID discovery, JWKS, OPA) trusts the Windows certificate store unless
  `SSL_CERT_FILE` names a bundle. The executables are single files: DuckDB and its
  built-in extensions, Arrow, OpenSSL, Boost, yaml-cpp, zstd, replxx and the C++ runtime
  (/MT) are linked in, so they import only Windows' own DLLs (CI checks the list) and
  need no Visual C++ Redistributable.
- The `hardcharger` client on Windows: Ctrl+C cancels the running statement (a console
  control handler hands it to a thread of the client's own), Ctrl+Break exits as SIGTERM
  does, colors and the pager use the console's ANSI mode, the password prompt doesn't
  echo, browser sign-in opens the default browser (or runs `HARDCHARGER_BROWSER`, a
  command line there, with the URL appended as its last argument, never through
  cmd.exe), and TLS trusts the Windows certificate store. Its cases at a terminal
  (pexpect, a pty) are marked `pty` and deselected on Windows, which has no pty.
- The sensitive-path guard on Windows: the account database and registry hives
  (`System32\config`), installer answer files, DPAPI keys, Credential Manager and the
  vaults, machine and user private keys, `%APPDATA%` credential files (gcloud,
  PostgreSQL's `pgpass.conf`, GnuPG), `_netrc`, the `\\.\` and `\\?\` device namespace,
  administrative shares (`\\host\C$`) and Kubernetes' `C:\var\run\secrets`, across
  Windows' spellings of a path (either separator, any case, `\\?\C:\`, trailing dots and
  spaces, `::$DATA` streams, 8.3 names, `file:` URLs).
- A DuckDB file as the access-control store, for development or a server that will only
  ever run one replica: `rbac_store_uri: duckdb:/path/to/rbac.duckdb` (or any path ending in
  `.duckdb`). PostgreSQL stays the store for production and for several replicas. The
  file (and its WAL) is created `0600`; an existing one other users can read or write is
  refused at startup (`chmod 600`), as is a store file that is also the database, the
  instrumentation or the log file. One server per file: a second one on the same file stops
  at startup, saying the DuckDB store serves a single server and to use PostgreSQL for
  several replicas. The file holds password hashes and grants, so no SQL reaches it, the
  administrator's included, however the path is written or computed (`'…/rb' || 'ac.duckdb'`,
  globs, `..`, relative, symlinks, hard links, `file:` URLs, case, `file_search_path`, `~`
  under another `home_directory`), its WAL included, through any reader (`read_blob`,
  `read_csv`, `read_json`, `read_duckdb`, ...), `ATTACH`, `COPY` (also its `tmp_` file renamed
  onto the target) and `EXPORT DATABASE`: a guard in the serving instance's DuckDB file
  system refuses every open, listing, move and removal of it, and a statement naming it is
  refused before it runs. Each change is checkpointed into the file at once: DuckDB skips a
  WAL it can't read, and every change in it (a REVOKE would come undone), so nothing is
  left to depend on the WAL. An extension with file I/O of its own (`sqlite_scanner`) goes
  past the file-system guard: for the store only a path written in the statement is refused (a
  computed one finds no SQLite database there), and the database, instrumentation and log
  files, which keep DuckDB's usual checkpoints, can lose their changes since the last one after
  a crash if the administrator writes a SQLite database where their WAL goes (README, Access
  control). Every access-control test file runs on both stores in CI.
  Tests: `test_rbac_duckdb_store.py` (124 on macOS, 134 on Windows with its 8.3 names,
  114 on Linux, which has no case-insensitive spelling to try).

### Changed

- `hardcharger` (the client) uses TLS by default, with a URI or without, as the drivers do
  (1.x's client, and Hardcharger's until now, were plaintext unless `--tls`). `--tls` is a
  boolean: `--tls=false` (or `HARDCHARGER_TLS=false`, or a URI's `?tls=false`) is plain HTTP;
  `--tls` on the command line wins over the variable, and a variable that isn't `true` or
  `false` keeps TLS on. A TLS handshake that meets a plain-HTTP server fails with "The server
  at HOST:PORT speaks plain HTTP, not TLS. Add --tls=false (or ?tls=false in a hardcharger://
  URI) to connect without encryption.": the client tells it from other TLS failures by sending
  one more ClientHello and seeing `HTTP/` where a ServerHello belongs, and never falls back to
  plaintext. The README, the migration guide, `--help`, the tarball smoke test and the image
  and Windows checks pass `--tls=false` to their plain-HTTP servers. Tests:
  `ClientTlsDefaultTest`; `test_client_cli.py` checks on the wire that the default sends a
  ClientHello, that against a plain server the client prints exactly that hint and sends only
  ClientHellos (no HTTP request, no password), and that `--tls=false`, `HARDCHARGER_TLS=false`
  and `?tls=false` connect.
- The refusal of a HUGEINT or UHUGEINT value decimal128(38, 0) can't hold says to run `SET
  SESSION arrow_lossless_conversion = true` (was "set the session option
  arrow_lossless_conversion to true"): a plain `SET` of that setting is DuckDB's `SET
  GLOBAL`, which only an administrator may run and which changes every session without a
  value of its own. The README and docs/migrating-from-gizmosql.md say so;
  `test_wide_integers.py` checks both scopes. (`scripts/patch-duckdb-arrow-hugeint.cmake`
  changed, so DuckDB is rebuilt.)

- `hardcharger` reads large results over up to 8 connections by default (was 1);
  `--result-partitions 1` reads over one.
- `mtls_ca_cert` without `tls_cert` and `tls_key` is refused at startup; it used to be
  ignored, so a server that seemed to require client certificates took plain HTTP. The other
  `mtls_*` options need `mtls_ca_cert`.

- `result_batch_rows` defaults to 122,880 (one DuckDB row group) instead of 2,048:
  SF10 lineitem over TLS 4.6 s -> 3.5 s, with zstd 26.4 s -> 6.3 s; small results are
  unchanged (one batch), a full scan's first batch takes 21 ms instead of 2 ms.
- Data transfer, from the Chargewire SDK: TLS result streams encrypt whole gathered writes
  and overlap encrypting, encoding and producing (a TLS stream went from about a third
  of plaintext to the same speed on one AWS connection); uploads are read in 1 MiB pieces (plaintext
  ingest was slower than TLS); bulk ingest inserts on many DuckDB threads in one
  transaction, keeping the upload's row order. See docs/benchmarks.md.
- The server no longer installs or loads DuckDB extensions by itself
  (`autoinstall_known_extensions` and `autoload_known_extensions` are off): the ones it
  needs are built in, and any other takes an explicit `INSTALL` and `LOAD`.
- The Linux release tarballs (and the container image made from them) are built in
  manylinux_2_28 for a glibc 2.28 baseline, with OpenSSL 3 linked in statically: they run
  on any Linux distribution with glibc 2.28 or newer (Oracle/RHEL/Rocky/Alma Linux 8,
  Debian 10+, Ubuntu 20.04+, Amazon Linux 2023), not only on Ubuntu 24.04. CI checks the
  highest glibc symbol version of every shipped file and runs each tarball on Oracle
  Linux 8.

### Fixed

- Security: `hardcharger` (the client) connected in plaintext to a URI that asked for TLS. Its
  URI parser took 1.x's parameters (`useEncryption`, `username`, ...), ignored any other, and
  used plain HTTP unless `useEncryption=true`, so `hardcharger://host?tls=true`, and every
  `hardcharger://` URI without `useEncryption`, sent the sign-in (password included) as plain
  HTTP. The client's URIs now follow the Hardcharger ADBC driver's exactly:
  `hardcharger://HOST[:PORT][/PREFIX][?tls=false]` is HTTPS unless it says `?tls=false` (or
  `tls=0`), to port 31337 unless it names one, under `/chargewire` unless it names a path; `chargewire://`
  (port 443), `https://` and `http://` are accepted as the ADBC driver accepts them. `tls` is the
  only parameter: `useEncryption`, `username`, `tlsRoots`, `disableCertificateVerification`,
  `authType` and any other are refused by name (the message names the flag that does it now),
  and so are credentials in the URI, `hardcharger+http://` and bad ports. With a URI, the user
  and the other TLS and sign-in settings come from `--username`, `-W`, `--tls-roots`,
  `--tls-skip-verify`, `--mtls-cert`, `--mtls-key` and `--auth-type`; only `--host`, `--port`
  and `--tls` conflict with it, and `HARDCHARGER_HOST`, `HARDCHARGER_PORT` and `HARDCHARGER_TLS`
  no longer change what a URI names (`HARDCHARGER_HOST` replaced `hardcharger://localhost`'s
  host). `.connect URI [USERNAME [PASSWORD]]` takes the same URIs, and `.show` prints one.
  Tests: every
  form, in `client_config_test.cc` (`ClientConnectionUriTest`, 7 cases); end to end in
  `test_client_cli.py`, including that `?tls=true` (or no `tls` at all) to a listener puts a TLS
  ClientHello on the wire and never an HTTP request or the password, which the old client did.
- Preparing a query no longer runs it (chargewire: the DuckDB backend learned a prepared
  SELECT's result schema by executing it, and now and then the dropped execution waited for
  the whole query: a JDBC, ADBC, JS or CLI prepare of an expensive query could hang for
  minutes). The schema now comes from binding the statement; access control lets the
  backend's `chargewire_result_schema()` through (it converts only the statement's own columns),
  so store users' prepares still describe their results. Tests:
  `test_a_prepare_describes_its_result_without_running_it` (enforcement) and
  `test_a_masked_columns_described_type_is_the_one_sent` (policies).
  `test_graceful_shutdown.py`'s in-flight prepared statement prepares the long query itself
  again (it passed the row count as a parameter so that the prepare stayed short).
- A prepared `INSERT`/`UPDATE`/`DELETE`/`MERGE` with `RETURNING` describes its rows'
  schema too (chargewire 088d03e: bound and converted, the write never executed); it
  answered rows with no schema.
- `hardcharger`: a client certificate the server's handshake refused (revoked, or none
  sent where one is required) was reported as "Could not connect to ... is the server
  running?". It now says "The server at https://... refused the client certificate:
  certificate revoked", or that the server requires a client certificate (from chargewire's
  client library, which reports these TLS alerts as Chargewire §4.4's `certificate_revoked`
  and `client_certificate_required`).

- `hardcharger`: "OK, 1 rows affected" is "OK, 1 row affected".

- The session option `arrow_lossless_conversion` reported `false` after SQL had turned it
  on (`SET SESSION arrow_lossless_conversion = true`, or an administrator's plain `SET`);
  it reports what the session's results use (from the Chargewire SDK).

- The answer to an ingest part or one-request upload sent again (same `Idempotency-Key`)
  reaches the client on Linux and macOS: the server answers it from the first upload without
  reading the body, and then reset the connection with the body unread, so the client saw a
  broken pipe or a reset and sent it again (chargewire-adbc's `TestIntegrationIngestPartAnswerLost`
  counted a part sent three times). The connection now closes lingering, reading and dropping
  what the client still sends (up to 2 s, 256 MiB), as it already did on Windows. No row was
  ever written twice. From chargewire `2dbcd84`; its conformance tests
  `test_the_answer_to_a_part_sent_again_arrives` and `test_the_answer_to_an_upload_sent_again_arrives`.

- A query that failed within about 5 s, after it had produced some rows, could be answered
  `200` with a `failed` statement document instead of its error (chargewire: the SDK did so
  for a statement with buffered rows, and a request for partitions, which every driver
  sends by default, waits up to 5 s for the split decision). Every client shipped treats
  such a document as an error (Go ADBC, JDBC, JS, the C++ client), so no failure was
  reported as a success, but the answer was not the spec's. It is now the error response
  (`500 execution_error`), on submission and on prepared execution. That includes a
  HUGEINT/UHUGEINT value too wide for decimal128(38, 0), whose refusal came back as `201`
  with a `failed` document (`test_wide_integers.py` now asserts the error response).
  `server.yml`'s `failure_repro` dispatch input runs those conformance cases 200 times
  against both servers on every platform.
- The release binaries are self-contained, as GizmoSQL's: DuckDB (with its built-in
  extensions), OpenSSL 3, Arrow, Boost, yaml-cpp and replxx are linked in statically, so
  the tarballs hold just `bin/hardcharger-server`, `bin/hardcharger`, the licence and the
  changelog (no `lib/libduckdb`, no rpath). On Linux they need only glibc and the GCC
  runtime (0.2.0's needed the system's libssl.so.3); on macOS only the OS's own libraries
  and frameworks (0.2.0's linked Homebrew's openssl@3). CI fails a build that links
  anything else, and runs each tarball on a clean system.
- The access-control Open Policy Agent client verifies HTTPS against the system's CA
  bundle, as the server's other outbound calls do, rather than OpenSSL's compiled-in
  certificate directory (a build-time path in a portable build).
- A forced stop (a second stop signal during a drain) now and then aborted the server
  (SIGABRT) instead of exiting 0: the grace-period watcher read the drain's start time by
  reference from the signal thread's stack, after that thread had stopped the server and
  returned. AddressSanitizer caught it as a read of the freed stack frame (CI's ASan job,
  intermittently); a release build read whatever was left there. The watcher keeps its own
  copy.
- A stop (a forced one, or the first signal with `graceful_shutdown` off) during a bulk
  ingest whose body was still arriving never finished: the server waited for the engine
  thread, which waited for bytes from the connection the stop had already shut. Closing a
  session (a stop closes them all) now aborts its uploads, and the load rolls back.
- The graceful-shutdown tests show the end of the server's log when it exits non-zero or
  hangs, and cover a forced stop with a stalled result stream, an ingest upload (one
  request, or a part of a partitioned one), and prepared statements in flight, with
  `graceful_shutdown` on and off, and all of them at once over TLS with a client
  certificate.

- Security: `CREATE VIEW` (and `CREATE OR REPLACE VIEW`, temporary views, views created
  `WITH (defer_binding = true)`) needed only CREATE VIEW on the schema, so a user could
  create a view over a table or columns it can't read; the view failed only when read, but
  its creator owns it, and since metadata follows privileges it could list the view's
  columns, and so the column names of a table it holds nothing on. A view's query is now
  checked when the view is created, as the creator's own SELECT of it would be: SELECT on
  every table and view it reads and on each column it reads of them, through CTEs,
  subqueries, set operations and table macros, views it reads with their owners' rights,
  under SET ROLE, scoped tokens and `catalog_access` rules (also through a view over a
  denied catalog). The refusal says why with the SELECT's own reason ("user bob may create
  a view only over what it can SELECT itself, and the query of view c.main.v reads more:
  user bob has no SELECT privilege on table c.main.secrets"), so it tells no more than that
  SELECT would. Views still read with their owner's rights, so one granted to others keeps
  working, and a later REVOKE still closes it. Administrators, and servers without access
  control, are unchanged. `test_rbac_views.py` expects the refusal (see BATTERY.md and
  docs/migrating-from-gizmosql.md).
  `test_rbac_view_creation.py`, and a `catalog_access` case in `test_catalog_access_admin.py`.
- A view created by a `catalog_access` principal (a token on a rules-only server, or an
  administrator's token with rules under access control) could not be read by anyone, its
  creator included ("its owner is disabled or was dropped"): its owner was recorded as a
  store user that doesn't exist. Such a principal's rights are its token's rules, for its
  own sessions only, so what it creates now gets no owner (and clears any record an earlier
  object of that name left; dropping an object clears it too): its views read with each
  reader's own rights, the creator's rules included, and are refused when those don't reach
  what the view reads. `test_catalog_access_admin.py` (5 cases).
- Security: the server's own DuckDB files were readable and writable through SQL. An
  administrator, and under access control any user with `READ FILESYSTEM`, could read the
  instrumentation file (every user's statement text), the log file and the database file
  itself (every table, whatever the grants) with `read_blob()` and the other readers, and
  with `WRITE FILESYSTEM` (or as the administrator) write their `.wal`, which DuckDB replays
  into them at the next start. The instrumentation and log catalogs stay the only way in
  (administrators only, read-only), and the database is read through its catalog, under
  grants: the same file-system guard as the DuckDB store's lets only the instance's own
  storage open these files, under the path it attached them by.
- Security: metadata follows authorization object by object (Chargewire §9.4). Inside a
  catalog a user could see, the metadata calls and SQL's catalog listings showed every
  schema, table, view (with its definition) and column, whatever the user's privileges;
  only other tenants' catalogs were hidden. Now the db-schemas, tables (and their `table_schema`), primary-keys,
  imported-/exported-keys and cross-reference calls, and `duckdb_tables()`,
  `duckdb_views()`, `duckdb_columns()`, `duckdb_schemas()`, `duckdb_constraints()`,
  `duckdb_indexes()`, `information_schema`, `SHOW TABLES`, `SHOW ALL TABLES`,
  `pragma_table_info()` and `pragma_show()` list a table or view only when the user holds
  SELECT on it or on any of its columns, or INSERT, UPDATE or DELETE on it (owning it
  holds them all); a column only when the user may SELECT it (or holds INSERT, UPDATE or
  DELETE on its table); a schema only when the user holds a grant on or in it or owns
  something in it; keys only when every table and column they name is listed. The rules
  ask the same `Check()` a SELECT does, so scoped tokens, SET ROLE, tenants and
  `catalog_access` rules (which grant whole catalogs) hold. `DESCRIBE`, `SHOW <table>`,
  `pragma_table_info()` and `pragma_show()` of a table the user holds no privilege on are
  refused ("user joe holds no privilege on table c.s.t, so it cannot describe it"), and
  `DESCRIBE` of a table the user may read only some columns of is refused too (it shows
  them all; `pragma_table_info()` lists the readable ones). DuckDB's own views (catalog
  `system`) and the session's temporary objects stay listed. A grant or revoke applies to
  the next listing, prepared ones included. `test_metadata_privileges.py`.
- HUGEINT and UHUGEINT values that Arrow's decimal128(38, 0) can't hold were sent wrong:
  DuckDB copies the 16 bytes as they are, so a UHUGEINT of 2^127 or more arrived negative
  (its maximum as -1) and any value of 10^38 or more as an invalid decimal128(38, 0).
  DuckDB is now patched (`scripts/patch-duckdb-arrow-hugeint.cmake`) to fail such a
  statement with a conversion error naming the value and the two ways around it (CAST to
  VARCHAR, or the `arrow_lossless_conversion` session option, DuckDB's 16-byte types,
  which hold every value); every value that fits is sent exactly as before, nested ones
  included. `test_wide_integers.py` round-trips every boundary value.
- JSON bind parameters outside the 64-bit range were bound as rounded doubles
  (10^38 - 1 as 1e38); they now bind exactly as HUGEINT or UHUGEINT, and wider ones are
  refused (from the Chargewire SDK; Chargewire §6.1 now requires it).
- The `arrow_lossless_conversion` session option changed the instance-wide default, so
  any user switching it changed every other session's HUGEINT, UUID and JSON results; it
  is now the session's own (from the Chargewire SDK).
- `GET /chargewire/v1/sessions/{id}` of a session that `KILL SESSION` or access control ended
  answers `401` `session_ended` with its `reason` (Chargewire §5.6), as every other request
  for it does; it answered `200`, so a liveness probe saw the dead session as alive. (The
  structured `reason` field itself is on main since after 0.2.0, which sent the reason
  only in the detail text.)
- Security: a `SET VARIABLE v = (SELECT ... FROM c.t)` whose subquery read a catalog the
  session's `catalog_access` rules deny was not checked, so `getvariable('v')` then handed
  back the result. Any rules principal was affected: a rules-only user, a restricted
  administrator, an RBAC administrator with rules. The value query is now plan-checked
  against the rules like any read. (GizmoSQL 1.x was not affected: its `catalog_access`
  check reads DuckDB's `StatementProperties.read_databases`, which already includes the
  subquery's catalog.) The same plan check already covered the other embedded-query forms
  (CTAS, INSERT ... SELECT, CTEs, scalar subqueries, EXISTS, COPY (SELECT ...), CREATE VIEW,
  DELETE/UPDATE with a subquery); each has a regression test.
- Security: a rules-restricted administrator could read the instrumentation and log
  catalogs, exposing every session's `sql_text` (with literals from catalogs its rules
  deny), and saw every session in `hardcharger_sessions()`. A restricted administrator now
  does not read those catalogs at all (hidden, as for a non-administrator) and sees only its
  own session; `KILL SESSION` needs an administrator without rules. An administrator without
  rules is unchanged (reads the catalogs, sees and kills every session). This is stricter
  than 1.x, where an administrator's token kept that access whatever its rules.
- Security: an administrator's token (`role: admin`) that carries `catalog_access` rules was
  not restricted by them; GizmoSQL 1.x applies a token's rules whatever its role. It now is,
  without and with RBAC: reads and writes per catalog (temp included) and what it sees
  (SHOW DATABASES, `information_schema`, `duckdb_*()`, the `_hardcharger_system` views,
  metadata requests), with 1.x's refusals ("Access denied: You do not have write access to
  catalog ..."). An administrator without rules (the password administrator, or a token
  without the claim) is unrestricted, as before. Like 1.x, a restricted administrator still
  reads the instrumentation and log catalogs (never writes them) and keeps SET GLOBAL,
  CHECKPOINT, KILL SESSION and every session in `hardcharger_sessions()`. Unlike 1.x, on
  purpose, it holds no privilege that reaches data around its rules: no ATTACH/DETACH (it
  could detach a denied catalog and attach its file under a name the rules allow), file
  reads and writes, INSTALL/LOAD, secrets or EXPORT/IMPORT DATABASE; no macros or types;
  only the table functions other rules principals get; sequences by the rules; and under
  RBAC it runs no access-control statements (CREATE USER, GRANT, ...). docs/migrating-from-gizmosql.md
  lists the differences.
- Security: a `catalog_access` claim that is present but isn't a list (a string, an object,
  `null`) was ignored, so the token kept full access (non-administrators: everything but the
  server's own catalogs). It now grants nothing, as an empty list does (1.x treats both as
  no rules).
- `hardcharger` (the client): a script whose last line is a comment after the final statement
  failed with "no SQL statement given" (exit 1). Comments after a statement, on lines of their
  own and before a statement (`--` and `/* */`) are no-ops in `-c`, `-f`, a pipe and a heredoc,
  as is a statement of comments alone (`/* note */;`).
- `hardcharger`: errors, the prompt and `.tables` were colored into pipes and files, and
  `NO_COLOR` was ignored. Color goes only to a terminal, never with `NO_COLOR` set to a
  non-empty value (https://no-color.org), line-editor hints and highlighting included.
  (GizmoSQL's `gizmosql_client` had no `--color` option, so there is none here either.)
- `hardcharger`: `.help` ran long command names into their descriptions
  (`.connect URI | HOST PORT USERConnect ...`). The description column starts after the
  longest command, and descriptions wrap at the terminal's width (80 into a pipe or file).
- `hardcharger`: a refused sign-in showed a generic message. It shows the server's problem code
  and detail, e.g. "Authentication failed for http://localhost:31337: invalid_credentials (the
  user name or password is not correct)", and still exits 1.
- `hardcharger_settings()` listed `max_queued_statements` with default `0`; the option's
  default is `-1` (8 x `max_concurrent_statements`). Every setting's default now comes from
  the configuration's own defaults, so on a server started without options each live value
  is its reported default. `max_queued_statements` reports the value as set (`-1` included),
  `SET GLOBAL` accepts `-1`, `-1` follows a later `SET GLOBAL max_concurrent_statements`, and
  `RESET` returns it (and `max_queue_wait`) to the startup value instead of a fixed `0`/`300`.
- `HARDCHARGER_VERSION()`, `hardcharger.version` in `hardcharger_settings()`, the
  `hardcharger_build_info` metric's `version` label and the instrumentation `instances` table
  said `v0.2.0` while `--version` printed `0.2.0`. All say `0.2.0` (the CHANGELOG's semantic
  version); `/chargewire` discovery and `server-info` already did (`0.2.0 (DuckDB ...)`).
- The `hardcharger_build_info` metric's help text still mentioned an edition. Hardcharger has
  none; no other user-visible server string mentions editions or licenses.
- The server's table functions (`hardcharger_settings()`, `hardcharger_sessions()`, ...) in a
  prepared statement returned no rows from the second execution on, and every execution showed
  the rows of the moment it was prepared: the rows were built when the statement was bound.
  They are now read again for each execution.
- The sensitive-path guard missed `file:/path` (one slash), which DuckDB opens as `/path`:
  `read_text('file:/etc/passwd')` read the file. Every file URL form DuckDB accepts is now
  checked as the path it opens.
- chargewire 3aefd27: a request that reached a session just as the idle sweep closed it no
  longer runs in the closed session (its streamed result was cut mid-body: a Windows
  conformance run's `incomplete chunked read`). The request now keeps the session or gets
  `404 session_not_found`.
- Flaky tests, each named, counted and fixed rather than re-run (CI, 2026-10-16 to 10-18):
  `test_queued_execution_records_enqueue_time` (2, TSan) and
  `test_expired_queued_write_never_executes_after_slot_release` held the queue's slots for a
  fixed 1.5 s / 2.5 s, which a slow build's setup could outlast (both holders never active
  at once, or the probe never queued: "nothing recorded ... status = 'queued'"); the slots
  are now held until the test releases them. `test_no_answer_means_no` (3: `[not_a_bool]` on TSan,
  `[error500]` and `[not_a_bool]` on Windows amd64): a healthy exchange with the mock
  policy service sometimes outlasted the test server's 800 ms deadline, so a session was
  refused before the service misbehaved. The deadline is now 5 s (stretched on sanitizer
  builds), and the "slow" service answers only when released. A CI run measured the
  healthy exchange at under 150 ms on every platform (Windows p99 149 ms, TSan 95 ms), so
  the failures were stalls, not steady latency: a refusal of a healthy service now reports
  the service's latest requests (arrived or not, and how long each took). The TSan job's data race in
  `ExtensionCallbackManager::Register` / `Optimizer::Optimize` (2) came from `LOAD spatial`
  (a prebuilt, uninstrumented download) while another thread planned a query:
  `test_geoarrow.py` now loads it in the init SQL, before anything else runs
  (`server/tests/tsan.supp` explains why it is not suppressed). A TSan race in libpq's
  `pqSaveParameterStatus` (two threads opening PostgreSQL connections at once write the
  process-wide statics that only the deprecated `PQescapeString`/`PQescapeBytea` read,
  which nothing here calls) is suppressed by that function name, with the source lines.
- `test_client_shell.py` (1, linux-arm64 on cadc02e): the script's `run_test` checked with
  `echo "$actual" | grep -qF` under `set -o pipefail`. `grep -q` exits at its first match, and
  an `echo` still writing then dies of SIGPIPE, so the pipeline returned 141 and a match read
  as a failure ("Verify INSERT result", with `Frank` in the output it printed);
  `run_test_not_contains` could pass in the same way. Both now use a here-string. Reproduced
  with the same output: 1 in 20,000 under CPU load on Linux arm64, and nearly every time with
  output beyond a pipe's buffer; never with the here-string.

### Documentation

- README: the JavaScript example uses `@gizmodata/hardcharger` (gizmodata/hardcharger-js:
  `import { connect } from "@gizmodata/hardcharger"`, `hardcharger://` URLs), the Hardcharger
  client on `@gizmodata/chargewire`, as the Python example uses `adbc-driver-hardcharger`.
- Access control is described as Hardcharger's own (GizmoSQL 1.x has none);
  docs/migrating-from-gizmosql.md maps no 1.x option to `--rbac-*`, `--token-groups-claim`
  or `--audit-chain-key`.
- README: hardcharger-adbc is a native Go driver whose library every ADBC driver manager loads
  as `driver = "hardcharger"` with `hardcharger://` URIs.
- README: the client examples use the Hardcharger drivers, `adbc-driver-hardcharger`
  (`from adbc_driver_hardcharger import dbapi as hardcharger`, `hardcharger://` URIs) and
  `hardcharger-jdbc` (`jdbc:hardcharger://`); a Python quick start with `pip install hardcharger`
  (the server) beside `pip install adbc-driver-hardcharger` (the client); badges for both.

## [0.2.0] - 2026-10-17

Role-based access control and GizmoSQL 1.x's server features (instrumentation, catalog
logging, catalog access rules, statement queue, metrics, KILL SESSION, the OAuth server,
JWKS tokens and more), checked against 404 of the 423 server-side cases of GizmoSQL's
test battery, plus two security reviews of the result (see Fixed).

### Added

- Role-based access control: `CREATE USER/ROLE`,
  `GRANT`/`REVOKE` (roles, table, view, column, schema and catalog privileges, `WITH GRANT OPTION`, `WITH ADMIN OPTION`, cascading revokes),
  `SHOW GRANTS`, ownership (`ALTER ... OWNER TO`), views that read with their owner's
  rights, system privileges (`READ FILESYSTEM`, `MANAGE CATALOGS`, ...), row and masking
  policies, tenants, `SET ROLE`, identity-provider group mappings, scoped tokens and an
  Open Policy Agent service. Every statement is checked inside DuckDB against its own
  plan, when it is bound and again before it is optimized; anything the check cannot
  classify is refused. Turned on by `rbac_store_uri` (a PostgreSQL database every replica
  shares, reached through DuckDB's `postgres` extension); `rbac_opa_url`,
  `rbac_opa_timeout_ms` and `token_groups_claim` too.
- Store users sign in with their password; their access tokens are checked against the
  store on every request, so dropping or disabling a user, changing their password or
  revoking a scoped token ends their sessions and tokens at once, on every replica, and a
  revoke stops a statement that is running.
- Statements that reach outside the database (files and URLs, `ATTACH`, extensions,
  secrets, instance-wide settings, `query()`, table functions not on the allow-list) are
  refused for store users before DuckDB binds them, unless they hold the system privilege
  that opens them. Settings that write files (`log_query_path`, `profiling_output`) need
  WRITE FILESYSTEM, and settings that hold credentials (`http_proxy_password`, ...) need
  MANAGE CONFIG to read.
- A tenant's user is told about another tenant's objects exactly what it is told about
  missing ones, in errors, metadata, `DESCRIBE`, `CREATE VIEW` and session options.
- Access-control audit records form a tamper-evident hash chain (HMAC-SHA256 with
  `audit_chain_key`, SHA-256 without); `hardcharger
  --verify-audit-log FILE` checks a JSON log.
- DuckDB is built with a small binder patch (`server/scripts/patch-duckdb.cmake`) that
  lets access control see which part of a plan came from which view.
- Tests for access control (`server/tests/test_rbac_*.py`, 262), including two replicas on
  one store and a gate that access control costs no concurrency. They need PostgreSQL.
- SQL functions for the session's context: `HARDCHARGER_USER()`, `_ROLE()`, `_VERSION()`,
  `_CURRENT_SESSION()` (a UUID), `_CURRENT_INSTANCE()`, `_CURRENT_CLUSTER()`,
  `_INSTRUMENTATION_ENABLED()`, `_INSTRUMENTATION_CATALOG()`, `_INSTRUMENTATION_SCHEMA()`;
  table functions `hardcharger_settings()`, `hardcharger_sessions()` and
  `hardcharger_metrics()`.
- Server settings in SQL: `SET [SESSION|GLOBAL] hardcharger.<name>` and `RESET`, with
  1.x's scopes: `query_timeout`, `query_log_level`, `graceful_shutdown`,
  `shutdown_grace_period_seconds`, the statement queue's limits, `bypass_queue`, the
  session and query tags; startup settings say where to change them. `SET GLOBAL` needs
  an admin.
- `KILL SESSION '<uuid>'`: ends another session at once,
  frees its `max_sessions` place, and its next request gets `session_ended`.
- `max_sessions` (admins are never capped; `too_many_sessions`), `session_idle_timeout`.
- The admin command guard (servers without access control): users without the admin role can't ATTACH/DETACH, INSTALL or
  LOAD, SET GLOBAL (or instance-wide settings), CHECKPOINT, COPY to or from local files,
  read local files (`read_csv('/x')`, `FROM 'x.csv'`), EXPORT/IMPORT DATABASE, CONNECT,
  manage secrets, or use `quack_*()`; only literal remote URLs pass where a path decides.
- The sensitive path guard (`block_sensitive_paths`, `sensitive_paths`): no statement may
  name credential or system files (`~/.ssh`, `/etc/shadow`, the server's TLS key, ...), however spelled; `secret_directory` can't change after startup. And
  `allow_unredacted_secrets` can't be turned on (`block_unredacted_secrets`); SQL with a
  NUL byte is refused.
- `_hardcharger_system`, a read-only catalog with `hardcharger_index_info` and
  `hardcharger_view_definition`.
- The statement queue: `max_concurrent_statements`, `max_queued_statements`,
  `max_queue_wait`, `admin_bypass_queue_default`.
- Metrics: `enable_metrics`, `GET /metrics` on `metrics_port` (`hardcharger_*` metrics),
  `hardcharger_metrics()`, the unclean-exit marker.
- The health check runs `health_check_query` in the background every
  `health_check_interval_seconds`; a probe answers from the last outcome, which goes stale
  after `health_check_staleness_seconds`.
- Graceful shutdown: `graceful_shutdown` (off: the first signal stops at once) and
  `shutdown_grace_period_seconds` (0: wait forever), both adjustable live with
  `SET GLOBAL`; a second signal stops at once.
- `token_authorized_emails`: which users a sign-in token may name.
- `auth_log_level`, `query_log_level`, `session_log_level`, `log_file`; a bearer token's
  first use logs at INFO, its repeats at DEBUG; JSON lines carry `instance_id` and
  `cluster_id`.
- `cluster_id`, `max_header_bytes` (what 1.x's `--max-metadata-size` capped),
  `result_batch_rows` (default 2048, as 1.x streamed).
- Instrumentation: `enable_instrumentation` records instances, sessions, statements and
  executions (with their queue wait, fetch timeline and status) in `_hardcharger_instr`,
  with 1.x's tables, views and columns (the version column is `hardcharger_version`), in a DuckDB
  file next to the database (`instrumentation_db_path`) or in a DuckLake or PostgreSQL
  catalog the init SQL attaches (`instrumentation_catalog`, `instrumentation_schema`). A
  killed server's open rows are closed at the next start. Queued statements show as `queued` while they wait.
- `instance_tag`, `SET hardcharger.session_tag` and `SET hardcharger.query_tag`, recorded with
  the instance, the session and each statement; `capture_query_profile` (`off`,
  `standard`, `detailed`; also `SET [GLOBAL]`) stores DuckDB's JSON query profile with
  each execution.
- Catalog logging: `enable_catalog_logging` also writes every log line to
  `_hardcharger_logs.logs` (1.x's columns), in its own file
  (`log_catalog_db_path`) or a DuckLake or PostgreSQL catalog (`log_catalog`,
  `log_schema`), in batches from a background writer.
- The instrumentation and log catalogs are the server's: admins may read them, nobody may
  write, detach or `USE` them, and non-admins don't see them in metadata.
- Identity provider sign-in: ID tokens verified with the
  provider's JWKS (`token_jwks_uri`, or the one `token_allowed_issuer`'s OpenID
  configuration names), RS256/384/512 and ES256/384/512, through `token_exchange` or as
  the password of user `token`.
- Browser sign-in: `oauth_client_id` runs GizmoSQL 1.x's OAuth server on `oauth_port`
  (default 31339) with its routes (`/oauth/initiate`,
  `/oauth/start`, `/oauth/callback`, `/oauth/token/<uuid>`), as a confidential client
  (`oauth_client_secret`, `oauth_scopes`, `oauth_base_url`, `oauth_redirect_uri`,
  `oauth_instance_id` for a shared callback proxy, `oauth_disable_tls` behind a TLS proxy).
- `--verify-tls URL`: fetches a URL with the system's CA bundle (`SSL_CERT_FILE`, else the
  first well-known bundle), as outbound HTTPS does, and exits 0 or 1.
- The GizmoSQL 1.x test battery, ported (`server/tests`, scoreboard in
  `server/tests/BATTERY.md`), with C++ unit tests (`server/unit`, googletest 1.18.0), on
  the one build that ships.
- Per-catalog permissions: a sign-in token's
  `catalog_access` rules (`read`, `write`, `none` per catalog name or glob, first match
  wins, no match is no access) are enforced on every statement's plan by access control,
  without a store: reads and writes per catalog (temp included), and what the user sees
  in SHOW DATABASES, `information_schema`, `duckdb_*()`, the `_hardcharger_system` views and
  the metadata requests; refusals read as in GizmoSQL 1.x ("Access denied: You do not have
  write access to catalog ..."). Under RBAC the rules grant nothing.
- The instrumentation and log catalogs are now also left out of SQL's own catalog
  functions (`duckdb_databases()`, `information_schema`, SHOW ...) for non-administrators.
- Instrumentation writes to a shared DuckLake catalog that lose a commit race to another
  server are tried again (a few times, backing off) instead of being dropped.
- `PIVOT` without an `IN` list runs (it expands into several statements), also for
  read-only principals.
- Access control and the battery's features work together: store users never see or
  write the instrumentation and log catalogs (admins read them, nobody writes them), may
  call the server's SQL functions (`hardcharger_settings()`, ...), and are refused files,
  URLs, ATTACH and the like by access control's system privileges rather than by the
  admin command guard, which stays for servers without access control. Access-control
  statements are counted, logged and recorded like other statements
  (`test_rbac_battery.py`).

### Changed

- The server's executable is `hardcharger-server` (the Docker image's entrypoint too); the
  plain `hardcharger` name is kept for a command-line client.
- No license: every feature that was Enterprise in GizmoSQL 1.x is available to everyone,
  each turned on by its own option. The license options (`license_key`,
  `license_key_file`) and their environment variables are gone: a license flag is an
  unknown option like any other. There is one build, and it has everything: no
  test-license build, no Enterprise/Core build switch, no edition (`EDITION()`, the
  `edition` setting, server-info and metrics label, and the instances table's
  `gizmosql_edition` column are gone).
- Hardcharger takes no GizmoSQL 1.x names: no `GIZMOSQL_*` environment variables, no 1.x
  flags (`--readonly`, `-D`, `--tls CERT KEY`, ...) or unprefixed environment names
  (`TLS_CERT`, `SECRET_KEY`, `INIT_SQL_COMMANDS`, ...), no `SET gizmosql.*`, no
  `GIZMOSQL_*()` or `gizmosql_*()` functions, no `_gizmosql_*` catalogs, no `gizmosql_*`
  metrics, no `GIZMOSQL:COLUMN_DEFAULT` metadata key,
  and no server tokens with `iss=gizmosql`. Every option is its `--flag`, its
  `HARDCHARGER_*` variable or its YAML key; leftover GizmoSQL variables are not read. The
  1.x-only options `backend` and `reject_unknown_sessions` are gone. See
  `docs/migrating-from-gizmosql.md` for the name mapping.
- The administrator's credentials are `--admin-username` / `--admin-password`
  (`HARDCHARGER_ADMIN_USERNAME` / `HARDCHARGER_ADMIN_PASSWORD`, YAML `admin_username` /
  `admin_password`); 0.1.x's `--username` / `--password` and `HARDCHARGER_USERNAME` /
  `HARDCHARGER_PASSWORD` are no longer read.
- Release images also go to Docker Hub (`gizmodata/hardcharger`), with the same tags as
  ghcr, signed in by OIDC (no stored token); the release refuses to push to, and fails
  after pushing to, a repository anyone can pull.

- `drain_seconds` is now `shutdown_grace_period_seconds` (default 300, as in 1.x).
- Table schemas from `metadata/tables?include_schema=true` carry nullability, column
  comments, auto-increment and defaults (`CHARGEWIRE:SQL:COLUMN_DEFAULT`).
- Chargewire never recreates a session implicitly: an unknown session id is
  `session_not_found`.

### Fixed

- Security review of rules-only access control (catalog_access rules without an RBAC
  store): a non-administrator principal no longer holds every system privilege. It is
  held to a GizmoSQL 1.x non-administrator's limits, checked on each statement's own
  plan, so nested SQL is caught where it runs: no file or URL reads (also through
  `query('...')`), no secrets, no extensions, no table function outside the allow-list
  (`destroy_external_resource`, `pragma_storage_info`, ...), no server-wide or credential
  settings, and no reading a credential setting. Creating a macro or type (temporary
  ones included, except PIVOT's own enum) needs an administrator, since a macro's or
  type's body runs unchecked when it is used; nested SQL through `query()`,
  `query_table()` and `json_execute_serialized_sql()` is refused because those table
  functions are off the non-administrator allow-list. Sequence functions (`nextval`, `setval`,
  `currval`) need write (currval: read) access to their catalog. `DESCRIBE` of a catalog
  the user may not see is refused. A plain server (no store) now routes every non-admin
  token principal through the same plan check.
- Credential redaction: SQL comments
  (`CREATE /* */ SECRET`), string literals and dollar-quoting no longer hide the keyword,
  so `CREATE [OR REPLACE] [PERSISTENT|TEMP] SECRET`, `CREATE`/`ALTER USER` and
  `SET`/`PRAGMA` of a credential setting are redacted wherever they appear, with a
  raw-word backstop. DuckDB parse errors that echo such a statement are dropped, ATTACH
  connection strings and credential-setting values are masked (idempotently, the 1.x key
  list plus `x-amz-*` and `user:***@` URLs), and all of it reaches the log output,
  `_hardcharger_instr` (`sql_text`, `prepare_error`, `error_message`), the `_hardcharger_logs`
  catalog and the access-control audit records, which are redacted before they are sealed
  so the hash chain still verifies.
- Statement logs, instrumentation's `sql_statements` and the catalog logs no longer keep
  `CREATE SECRET` or `CREATE`/`ALTER USER` text, which can carry credentials.
- The server could crash while stopping: a thread finishing after OpenSSL's exit cleanup
  touched freed state. OpenSSL no longer frees its global state at exit.
- A NULL bound through an Arrow parameter keeps its Arrow column's type when DuckDB can't
  infer the parameter's (`SELECT ? + 1`); LIST and interval Arrow parameters bind (an
  interval with sub-microsecond precision is refused, not truncated); prepared
  statements describe DECIMAL, UUID, LIST and INTERVAL parameters.
- Opening a session with an unknown option says `unknown_option`.
- Metadata `type-info` (JDBC `getTypeInfo`, Flight SQL `GetXdbcTypeInfo`) answered 404; it
  lists DuckDB's types, and a tenant's users see all of them.
- Bulk ingest of a column with no values (Arrow null type) creates a VARCHAR column;
  half floats and nested day-time intervals are refused with the reason; dictionary-
  encoded parameters bind; listing catalogs no longer opens every attached catalog; a
  stop with a request in flight no longer crashes.
- Table schemas from metadata give PRECISION in decimal digits for every numeric type,
  column comments (REMARKS) and defaults (`CHARGEWIRE:SQL:COLUMN_DEFAULT`).
- (Chargewire SDK) A server stopped with a request in flight no longer crashes;
  dictionary-encoded parameters bind; ingest turns null-typed columns into VARCHAR,
  converts day_time intervals and refuses types DuckDB can't store; parameter schemas
  carry DuckDB's own Arrow types (VARIANT, GEOMETRY and UUID extensions); listing
  catalogs no longer opens every attached catalog.
- The `hardcharger_*()` table functions no longer destroy a column type DuckDB only lent them.
- (Chargewire SDK) Cancelling a statement just after submitting it no longer leaves it running:
  an interrupt that reached DuckDB before its query began was forgotten, so the cancel is
  now repeated until the statement ends.

### Known gaps

- Not yet ported from GizmoSQL 1.x: OpenTelemetry export.
- Browser sign-in has only 1.x's routes on `oauth_port`; Chargewire's `oauth_browser` flow
  (`/chargewire/v1/auth/oauth/flows`) needs the Chargewire SDK to offer it.
- Instrumentation's fetch times are when the server took each batch from DuckDB, not when
  the client received it (the Chargewire SDK has no delivery callback); its `peer` column
  is empty (the SDK's principal carries no peer address).
- Listing the schemas or tables of one catalog still opens every attached catalog: the v2
  C API has no catalog-scoped listing.
- VARIANT (and other struct or extension) Arrow parameters can't be bound yet.
- `glob()` over a directory holding a protected file is refused, not filtered; a path an
  admin computes at run time is not checked (no file-system hook in the v2 C API).

## [0.1.2] - 2026-10-17

0.1.1 was tagged but never released: its release gate failed on a race in deleting a
running write (fixed here). 0.1.2 carries everything listed for it.

### Fixed

- A use-after-free: prepared statements kept parameter types that DuckDB had lent
  them, so closing a prepared statement or ending its session could crash the server or
  corrupt its heap (found by the JDBC driver's tests). Bulk ingest freed borrowed column
  types the same way. Both are fixed, and CI now runs the server tests and the
  conformance suite on an AddressSanitizer build that gates every release.
- Deleting a statement before the engine had said whether it writes could cancel a
  write; such a delete is now settled once it does (a write finishes, a read stops).
- A long poll on a finished statement answered only after its whole wait; it answers at
  once.
- A streamed query sent its Arrow schema only with its first batch, so an aggregate's
  response stayed silent until the query ended and proxies' idle timeouts could cut it;
  the schema now goes first.
- A client that hung up while a query's stream waited for its next batch went unnoticed
  until the query ended; the query is cancelled within a second. A statement that
  changes data (`INSERT … RETURNING`) is never undone because its reader left or deleted
  it: it runs to the end.
- Finished statements stayed in their session forever; they are forgotten 10 minutes
  after they finish (once any retained result has expired), or beyond 1,000 a session.
- Prepared statements describe their result (`result_schema`, `result_kind`) without
  running; executing a query for zero parameter rows returns no rows instead of a count.
- Table schemas from metadata report nullability, precision and scale; the session
  document follows SQL `USE`; a missing or existing table is SQLSTATE 42P01 / 42P07.

### Added

- `POST /chargewire/v1/sessions/{id}/cancel` stops whatever the session is running.
- Primary and imported keys of every table in one metadata request.

## [0.1.1] - 2026-10-17 [not released]

See 0.1.2.

## [0.1.0] - 2026-10-17

### Added

- The Hardcharger server (`server/`): DuckDB 2.0 behind the Chargewire protocol, built on
  the Chargewire server SDK (`third_party/chargewire`). It passes the Chargewire conformance
  suite.
- Configuration from flags, environment variables (`HARDCHARGER_*`, plus GizmoSQL 1.x's
  names, so GizmoData Cloud's settings work unchanged) and a YAML file
  (`--config`/`HARDCHARGER_CONFIG`), in that order of precedence; unknown keys are refused.
- Access tokens as JWTs signed with `secret_key` (HS256): valid across restarts and, with
  `allow_cross_instance_tokens`, across replicas. GizmoSQL 1.x-issued server tokens are
  accepted.
- Sign-in with RS256 tokens from a trusted issuer (`token_exchange`, or as the password of
  user `token` as in 1.x), with issuer and audience checks and the `admin`, `user` and
  `readonly` roles; `catalog_access` needs the `catalog_permissions` license feature.
- GizmoData Enterprise license keys, verified exactly as GizmoSQL 1.x does; a bad key
  stops the server.
- Init SQL (commands, then file; any failure stops the server), read-only databases,
  memory limit, storage version, unsigned extensions, a plaintext health port, a default
  statement timeout, statement logging, text or JSON logs, TLS and mTLS, graceful drain.
- Tests (`server/tests`, 27) for all of the above.
- Release artifacts: `hardcharger-linux-amd64`, `-linux-arm64` and `-macos-arm64`
  tarballs (server plus `libduckdb`), and the image `ghcr.io/gizmodata/hardcharger`.
- A benchmark derived from TPC-H, the 22 queries at SF10 (`bench/tpch.py`, results in
  `docs/benchmarks.md`): 1.44× faster than GizmoSQL 1.41 over the 22 queries, and 1.6× faster
  at moving 10M rows. Derived from the TPC-H benchmark; not an official TPC-H result and not
  comparable to published TPC-H results, as these results do not comply with the TPC-H
  specification. TPC-H™ is a trademark of the Transaction Processing Performance Council (TPC).

### Known gaps

- The `readonly` role allows only SELECT and EXPLAIN until the authorization module
  brings DuckDB's own read-only analysis.
- Not yet: access control (users, roles, grants). Not yet ported from GizmoSQL 1.x:
  instrumentation, metrics, the statement queue, KILL SESSION, OAuth sign-in, the admin
  and sensitive-path guards.
