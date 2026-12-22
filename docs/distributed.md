# Distributed query

Hardcharger 2.15 adds distributed query execution. Several Hardcharger servers can act as
one cluster and run a statement across their nodes over shared data (DuckLake and Iceberg
tables, Parquet, CSV and JSON files every node can read), with the same answer one node
would give.

Every node runs [Hardcharger Engine](https://github.com/gizmodata/hardcharger-engine),
GizmoData's performance fork of [DuckDB](https://duckdb.org). DuckDB does the real work on
each node: the parsing, the optimizer and the execution. Hardcharger adds a planner that
splits DuckDB's optimized plan into stages, runs those stages on the nodes, and moves Arrow
batches between them.

A server you don't configure as a cluster node runs exactly as before: no new port opens,
no cluster thread starts, and no new setting is required.

## Run it on GizmoData Cloud

<a href="https://gizmodata.com/cloud"><img src="assets/gizmodata-cloud-badge.png" alt="Run it on GizmoData Cloud" height="48"></a>

GizmoData Cloud is the easiest way to run Hardcharger, and for a cluster even more so:
certificates, membership, shared storage and upgrades are taken care of. When you create a
cluster there, choose **Distributed**, a machine size, 2 to 64 workers of that size, and a mode:

- **Fast** (the default): nodes exchange rows directly, within one zone.
- **Resilient:** nodes exchange rows through object storage, and can run in different zones.

You connect to one endpoint, as with a single server. The rest of this page shows how to run
a cluster yourself.

## When to use a cluster

A cluster pays off when a statement reads more data than one machine scans quickly, or
needs more memory for its joins and aggregates than one machine has. Typical cases are
large scans, joins and aggregations over a lake (DuckLake, Iceberg or Parquet on object
storage), and large `INSERT ... SELECT` or `CREATE TABLE ... AS SELECT` into a DuckLake.

One node is often the better choice: small and interactive queries, data that fits one
machine comfortably, and anything that needs a single node's session state. You don't have
to choose by hand: in its default mode (`auto`) the planner keeps a statement on one node
when that is cheaper, and can race one node against the cluster for statements that might
go either way.

## Try it on one machine

`--local-cluster N` (2 to 8) starts the server and N-1 worker copies of the same binary on
this machine, joined as one cluster. It mints a throwaway cluster CA and node certificates at
every start, the workers listen on 127.0.0.1 only, each node gets an even share of the
threads and memory, and the workers stop when the server stops. All nodes share one
machine, so a local cluster shows that distributed queries work, not how fast they run.

```bash
export HARDCHARGER_ADMIN_PASSWORD='choose-a-password'
hardcharger-server --database ./demo.db --local-cluster 3
```

Then connect as the administrator and write a TPC-H sample to a DuckLake that every node
attaches read-only. The scale factor is `'0.01'`, `'0.1'`, `'1'` or `'10'`, and the catalog
is named after it (`tpch_sf0_1`, `tpch_sf1`, ...):

```bash
hardcharger --no-tls --username hardcharger
```

```sql
SELECT * FROM hardcharger_local_cluster_sample('1');
SELECT node_name, role, state, alive FROM hardcharger_cluster_members();

SET hardcharger.distribution = 'force';   -- distribute even what auto would keep on one node
SELECT l_returnflag, l_linestatus, sum(l_quantity) AS sum_qty, count(*) AS count_order
FROM tpch_sf1.lineitem
WHERE l_shipdate <= DATE '1998-09-02'
GROUP BY ALL
ORDER BY ALL;
```

`hardcharger_local_cluster()` lists the node processes, and
`hardcharger_local_cluster_stop('node-3')` and `hardcharger_local_cluster_start('node-3')`
stop and start a worker (add `'kill'` to the stop to end it as a crash would). The web UI's
**Cluster** page has the same controls, and the [desktop app](desktop-app.md#try-a-local-cluster-on-this-computer)
starts a local cluster of 2, 3 or 4 nodes from **Settings → Join a cluster**. These functions
are for unrestricted administrators.

To see each statement's timeline and profiles in SQL Monitor, add `--enable-instrumentation`:
the workers then record their statements too, each in `hardcharger_instrumentation.db` in its
own `node-K` directory under the local cluster directory.

## Set up a cluster yourself

### What a cluster needs

- **The same Hardcharger version on every node.** Nodes of different releases refuse to
  exchange rows (the error names both formats) rather than misread them, so upgrade the
  nodes together.
- **Shared data.** Every node reads the same lake or files: a DuckLake (its metadata in
  PostgreSQL, its data on object storage or a shared file system), an Iceberg catalog, or
  files on object storage. Each node attaches it in its init SQL.
- **A cluster id and a secret key** shared by every node: a UUID, and a key that signs the
  tokens any node accepts (`openssl rand -hex 32`).
- **Node certificates** from a cluster CA. Nodes talk to each other only over mutual TLS.
- **Membership:** either the PostgreSQL access-control store (`rbac_store_uri`), where each
  node records itself and finds the others, or a static peer list (`cluster_peers`) on each
  node. Use the PostgreSQL store when you use access control (users, roles and grants beyond
  the administrator): every node must enforce the same grants, and a DuckDB-file store
  serves one server only. The store also holds the cluster's object log, which makes a
  persistent secret, `ATTACH`, `INSTALL`/`LOAD`, and macros, views and types in node-local
  catalogs made on one node on every node, each as the user who made it (in the schema and
  search path of their session, checked by each node's access control); a peer-list cluster
  has no object log.
- **Two ports open between the nodes, and never to the public:** the cluster port
  (`cluster_port`) and the exchange port (`cluster_exchange_port`), unless the nodes
  exchange rows through object storage (see [Exchanges](#exchanges)).

### Step by step

These steps set up two nodes, `node-a` and `node-b`. Repeat the node-specific parts for
more.

1. **Make the cluster's id, key and certificates.** The `hardcharger` command-line client
   mints them. Keep `cluster-ca.key` off the nodes: it only mints node certificates.

   ```bash
   CLUSTER_ID=$(uuidgen | tr A-Z a-z)
   openssl rand -hex 32 > secret_key.txt
   hardcharger cluster-cert create-ca --cluster-id "$CLUSTER_ID" --out-dir pki
   hardcharger cluster-cert create-node --cluster-id "$CLUSTER_ID" --node node-a \
     --ca-cert pki/cluster-ca.pem --ca-key pki/cluster-ca.key --out-dir pki \
     --dns node-a.internal --ip 10.0.0.11
   hardcharger cluster-cert create-node --cluster-id "$CLUSTER_ID" --node node-b \
     --ca-cert pki/cluster-ca.pem --ca-key pki/cluster-ca.key --out-dir pki \
     --dns node-b.internal --ip 10.0.0.12
   ```

   Each node certificate carries the identity `hardcharger://<cluster id>/<node name>` and
   the names and addresses its peers reach it under. Copy `cluster-ca.pem`, and each node's
   own `.pem` and `.key`, to that node.

2. **Write each node's configuration.** `node-a.yaml`:

   ```yaml
   port: 31337                       # the client port, as on any server
   database: ":memory:"              # each node's own; the cluster's data lives in the lake
   cluster_id: 5f4a3a1e-7f0e-4c9f-9a7e-2f0c7a5a1d11   # the same UUID on every node
   cluster_node_name: node-a         # as its certificate names it
   cluster_port: 31339               # node-to-node requests
   cluster_exchange_port: 31340      # node-to-node rows
   cluster_advertise_url: https://node-a.internal:31339
   cluster_ca_cert: /etc/hardcharger/cluster-ca.pem
   cluster_cert: /etc/hardcharger/node-a.pem
   cluster_key: /etc/hardcharger/node-a.key
   cluster_peers:                    # or rbac_store_uri: postgresql://... (then no peer list)
     - https://node-b.internal:31339
   init_sql_commands: "ATTACH 'ducklake:postgres:host=db dbname=lake' AS lake (DATA_PATH 's3://my-bucket/lake/'); USE lake"
   ```

   `node-b.yaml` is the same with its own name, URL, certificate and key, and `node-a` as
   its peer. Give the client port TLS (`tls_cert`, `tls_key`) as on any server, and put the
   object storage credentials in the init SQL as DuckDB secrets, or use an instance role.

3. **Start every node** with the shared administrator password and secret key in the
   environment:

   ```bash
   export HARDCHARGER_ADMIN_PASSWORD='...'
   export HARDCHARGER_SECRET_KEY="$(cat secret_key.txt)"
   hardcharger-server --config node-a.yaml
   ```

4. **Check the cluster** from any node, as the administrator:

   ```sql
   SELECT node_name, role, state, alive, source FROM hardcharger_cluster_members();
   SELECT kind, name, status, detail FROM hardcharger_cluster_check() WHERE status <> 'ok';
   ```

   Every node should be `ready` and `alive`. With a membership store, a node that stopped stays
   listed as `gone` for five minutes after its last heartbeat, then is forgotten; a node that
   starts again under the same `cluster_node_name` replaces its earlier rows as it joins, so it is
   never listed twice. `hardcharger_cluster_check()` compares what the
   nodes must agree on (versions, extensions, secrets by name, attached catalogs, the
   settings that change an answer, clocks) and lists what differs or is missing.

Clients connect to the client port of any node whose role takes clients (`both`, the
default, or `coordinator`), as to a single server. The node a client connects to coordinates
that client's statements.

### Other ways to start a cluster

- **Kubernetes:** the Helm chart in [`helm/hardcharger`](../helm/hardcharger/README.md) runs
  a cluster as a StatefulSet, mints the certificates, and wires up the peers or the
  PostgreSQL store: `helm install lake oci://ghcr.io/gizmodata/charts/hardcharger --version 2.15.2 --set cluster.nodes=3`
  (each release publishes the chart under its own version).
- **Docker Compose:** [`docker/cluster/compose.yml`](../docker/cluster/compose.yml) runs
  three nodes of the release image on one machine.
- **A lab on one machine:** `hardcharger cluster init --dir ./lab` writes a three-node
  configuration (certificates, one YAML per node, a shared `init.sql`), and
  `hardcharger cluster up --dir ./lab` starts the nodes.
- **The desktop app:** **Settings → Join a cluster** joins its server to an existing
  cluster ([desktop guide](desktop-app.md#join-the-desktops-local-server-to-a-cluster)).

The README's [Clusters section](../README.md#-clusters) is the full reference for every
option, including roles (`cluster_role`), certificate revocation (`cluster_crl_file`) and
reading a scan's shares straight from the nodes (`cluster_client_url`).

## How the planner decides

The planner starts from DuckDB's optimized plan of the statement, planned as the caller,
and decides operator by operator where each part runs:

- **Scans** are split over the nodes by file, or by ranges of rows along the files' row
  groups when there are too few files or they are too uneven (one big Parquet file, for
  example). Two DuckLake tables joined on a key their files are clustered on are split by
  ranges of that key, so matching ranges join on the same node.
  For a whole-file scan with more than 1,024 distinct paths and more than two paths
  per node on average, the planner also tries one range of filenames per node. It
  orders the paths by their bytes, independently of the default text collation.
  Each node can then skip other nodes' files with one or two comparisons. The
  planner keeps the original assignment if the busiest range would weigh over
  10% more than the busiest original share, by bytes or by file count when
  sizes are unknown.
- **Small sides of a join** are read whole by every node, or sent to every node.
- **Aggregates** are computed as partial states on the nodes and finished once.
- **Large joins and aggregates** are repartitioned between the nodes by a hash of their
  keys, so every row of a key meets on one node. Window functions with `PARTITION BY` run
  the same way.
- **`EXCEPT`** can run on the workers with direct exchange when both inputs
  hash every output column in the same order and type. Each worker can remove duplicates
  from two `SELECT DISTINCT` inputs and compare the results locally. Matching rows,
  including rows with nulls in the same positions, always reach the same worker.
  The coordinator still handles `EXCEPT ALL`, nested types and plans that
  exchange through object storage.
- **Text collations in set operations** keep the entire statement on one node.
  A collation on either input of `EXCEPT`, `INTERSECT` or `UNION` can change
  which rows compare equal. This also covers `ALL` and the session's default
  collation for text inputs. In `force` mode the planner reports why it
  cannot distribute the statement.
- **Runtime filters:** before the rows of one side of a join leave their node, a Bloom
  filter of the other side's keys drops the rows that cannot match.
- **The rest** (the final sort, what must see every row at once) runs on the node that
  coordinates the statement.

Each choice is costed in seconds from the plan's estimates, memory included: a join's hash
table or an aggregate's groups that would not fit a node's memory are costed as written to
disk. For joins and `GROUP BY`s over DuckLake tables and Parquet files, the planner improves
on DuckDB's estimates with distinct-count sketches of the key columns, taken in the
background the first time a column is a join or group key.

A DuckLake table is read at one snapshot on every node, the one the coordinating node saw
when it planned; an Iceberg table likewise at the snapshot it was at when the statement was
planned. A commit while the statement runs changes nothing of its answer.

### Off, auto or force

`hardcharger.distribution` sets the mode for a session (`SET hardcharger.distribution = ...`)
or the server (`SET GLOBAL`), and `cluster_distribution` sets the server's default at startup:

| Mode | What it does |
| --- | --- |
| `auto` (default) | Distributes a statement when the plan across the nodes is cheaper, and keeps it on one node otherwise. |
| `force` | Distributes whatever can be distributed, and fails a statement that cannot, saying why. |
| `off` | Runs every statement on the node the client is connected to. |

In the web UI, each editor tab on a cluster node has a **Distribution** control with the
server's default or Off / Auto / Force for that tab alone.

### Racing one node against the cluster

In `auto`, a `SELECT` that may be faster on one node starts there at once. If it hasn't
finished after `hardcharger.race_delay_ms` (1000 ms), the same statement starts across the
nodes too. The first to answer wins and the other is cancelled. A delay of `0` starts both
sides together and `-1` disables racing. Writes and statements in a transaction never race.

For eligible queries with scan estimates, the planner checks two bounds in order.

1. If scans would read more than `hardcharger.race_max_rows` (1,000,000,000) rows
   before filters, the planner skips the race and plans across the cluster. It can
   still choose one node if the estimated cost there is less than half the cluster
   cost. Set this bound to `0` to disable it.
2. Otherwise, if scans would keep fewer than `hardcharger.race_min_rows` (1,000,000)
   rows after filters, the statement runs on one node without a race.

### Reading `EXPLAIN DISTRIBUTED`

`EXPLAIN DISTRIBUTED <statement>` shows what the planner would do, without running the
statement. It returns `item` and `value` rows. The ones to read first:

| Item | What it says |
| --- | --- |
| `would_distribute` | Whether the statement would run across the nodes now. |
| `reason` | Why not, when it stays on one node. |
| `placement` | The plan stage by stage: what each stage computes, where it runs, its estimated rows and where its rows go (`-> hash`, `-> broadcast`, `-> gather`), followed by the estimates the planner changed and, for a write, both write estimates (`write:`). |
| `race` | Whether a race runs, or why not. |
| `estimates` | `provisional` while key columns are still being sketched in the background: a later run may be planned differently. |
| `nodes`, `files`, `source` | The nodes taking part and what is shared out over them. |
| `worker_capacity` | Planned statement slots per node, with replacement slots separate. Unrestricted administrators also see each node's shared DuckDB thread count. |
| `written_by` | For a write: whether the nodes write the rows or the coordinating node does. |
| `fragment_sql`, `merge_sql`, `stage_N_sql` | The SQL every part runs. |

An excerpt from a two-node local cluster, with `hardcharger.distribution = 'force'`, of the
aggregate query above over the `0.1` sample:

```text
would_distribute  true
placement         stage 0: partial AGGREGATE, on every node -> gather, about 12 rows
                  stage 1: ORDER_BY, on the asking node, reads 0 -> result
                  estimate: group by lineitem.l_returnflag (3, exact), lineitem.l_linestatus (2, exact): about 6 groups of 120114 rows (the optimizer said 120113)
nodes             node-1, node-2
```

For a whole-file split, each `scan` line in `placement` counts distinct files assigned
to each node. For a row-number split, it counts the nonempty row groups intersecting
each node's range. A group crossing a cut counts on both nodes. Other filters can
reduce what the scan reads. These counts use the planner's existing metadata.

For example, a three-node aggregate over one file might show
`scan read_parquet(...) (stage 0) row groups: n0=98, n1=98, n2=97`.
The coordinator's entry in the `worker_capacity` JSON might be
`"n0":{"base_slots":1,"replacement_slots":2,"engine_threads":8}`.
One worker statement can use the node's shared pool of eight DuckDB threads.
The two additional slots allow local recovery if peers fail. An eligible gather
may give up some or all spare slots at admission. The plan shows the full request.
It cannot predict CPU utilization or how many threads will be free at execution.
Peer thread counts come from the latest membership report and may be stale or
`null`. The entire `worker_capacity` value is `NULL` without an eligible cluster plan.

The same sample query in `auto` stays on one node and says why:

```text
would_distribute  false
reason            one node is the cheaper plan
race              no: its scans read about 120114 rows by the plan's estimate, fewer than hardcharger.race_min_rows (1000000); runs on one node
```

## Exchanges

When a plan moves rows between nodes (a hash repartition, a broadcast, a gather), they
travel one of two ways, set by `cluster_exchange_mode` on every node:

- **`direct` (default):** nodes send each other rows over their exchange port
  (`cluster_exchange_port`), under the same mutual TLS as the cluster port, with the
  cluster CA and node certificates. Lowest latency; the nodes must reach each other's
  exchange ports. With `0`, the default, each node picks a free port and tells the
  others; set a fixed port wherever a firewall or network policy sits between the nodes.
- **`object_store`:** each task writes its rows to `cluster_exchange_location` (`s3://`,
  `gs://`, `azure://` or a directory every node shares), and the tasks that read them start
  once every task that feeds them has committed its output. The nodes never connect to each
  other for rows, so this works across zones, or for nodes behind NAT. It adds latency
  (tens of milliseconds per statement on S3) and request costs. The credentials are the
  server's own DuckDB secrets, never part of the URL.
- **`auto`:** direct when the coordinating node can reach every node's exchange port,
  object storage otherwise.

```yaml
cluster_exchange_mode: object_store
cluster_exchange_location: s3://my-cluster-exchange/hardcharger   # the same on every node
```

Give the exchange a bucket or prefix of its own that only the nodes' credentials reach. A
statement removes its objects when it ends, and an hourly sweep removes what is older than
`cluster_exchange_object_retention_hours` (24); a lifecycle rule that expires objects after
a day is a good backstop.

## Writes and their guarantees

- **`INSERT INTO <lake table> SELECT ...`** (with a column list or `BY NAME`) and
  **`CREATE [OR REPLACE] TABLE <lake table> AS SELECT ...`** into a DuckLake table plan their
  `SELECT` like a query. When the rows to write are made on the nodes, each node writes its
  share as a Parquet file under the lake's `DATA_PATH` (in `hardcharger-writes/`), and the
  coordinating node registers all the files as one DuckLake snapshot in one transaction.
  Readers see the old table (or none) or the complete new one. If any node fails, or the
  statement is cancelled, nothing is registered and the written files are removed. Files
  left by a coordinator that stopped mid-write are removed once they are older than
  `cluster_write_orphan_lease_seconds` (one day) and no snapshot refers to them. Only files
  the cluster's write journal (kept in the store) names for that lake are ever removed, so
  another lake sharing the data path keeps its files; a peer-list cluster keeps no journal
  and removes none.
- **`COPY (SELECT ...) TO ...`** computes its `SELECT` across the nodes and writes its
  file(s) on the coordinating node, where the statement says, as one node would.
- **`UPDATE`, `DELETE` and `MERGE INTO`** on a DuckLake table distribute only the finding of
  rows in Hardcharger 2.15: the nodes evaluate the `WHERE` (and an `UPDATE`'s new values)
  over their share of the table, and the coordinating node then changes those rows by row id
  in one statement and one snapshot. The changes themselves are not yet written by the nodes;
  that comes in a later release. If another writer commits to the table in between, the
  statement fails with DuckLake's transaction conflict (SQLSTATE `40001`, safe to retry)
  rather than lose that writer's change.

In `auto`, a write is placed by cost as a write: a large one is written on the nodes, a
small one stays on one node. `EXPLAIN DISTRIBUTED` shows both estimates (`write:` in
`placement`) and who writes the rows (`written_by`).

These write forms run on one node in 2.15: `INSERT ... VALUES`, an `INSERT` or
`CREATE TABLE AS` with a `WITH` clause, `INSERT ... ON CONFLICT`, `RETURNING` on any write,
`DELETE ... USING`, `UPDATE ... FROM`, a `DELETE` or `UPDATE` without a `WHERE`, a write
inside an open transaction, and a write to a table that is not a DuckLake table (a write to an
Iceberg table runs on the coordinating node).

## Security model

- **Every part runs as the caller.** A distributed statement is planned as the user who
  sent it, and every part of it runs on every node as that user, under that node's access
  control, never as the administrator. Grants hold on every node, and a statement the user
  may not run is refused with the same error as on one node.
- **Row policies and masking apply exactly once.** A statement that a row or masking
  policy applies to for the caller, or that reads a view with its owner's rights, runs on
  one node. `EXPLAIN DISTRIBUTED` says so without naming the table, policy or view.
- **Writes by ordinary users** are planned the same way. Each node gets a signed claim to
  write one file and nothing else, and the coordinating node checks each file's rows and
  columns before it registers them in the user's transaction.
- **Session state stays put.** A statement whose session holds state the other nodes would
  lack runs on one node: an open transaction, a role chosen with `SET ROLE`, session
  variables, temporary objects, or a session setting such as `TimeZone`. So does a
  read-only session.
- **Volatile functions stay on one node.** A statement that calls `nextval`, `random`,
  `uuid` or another volatile function (also inside a macro) runs on one node, as each node
  would otherwise call it on its own.
- **Nodes trust each other through the cluster CA only.** The cluster and exchange ports
  accept only certificates that chain to `cluster_ca_cert` and carry this cluster's identity.
  A node certificate signs in as nobody on the client port, and the tokens the nodes mint for
  one another's work are taken only by nodes of the same `cluster_id`. Revoke a node's
  certificate with `cluster_crl_file`; when its machine or configuration may be in the wrong
  hands, also rotate `secret_key`, the store's credentials and any storage credentials it
  held (README, "Revoking a node"). Keep both node-to-node ports off public networks and
  ingresses.

## Monitoring

### Waiting for a local statement slot

A request can wait twice before it reaches distributed planning. Chargewire
first assigns a server thread to the statement. The thread then waits for
a local execution slot if the statement limit applies. Chargewire reports
the first wait as `queued`. During the second wait, Chargewire can report
`running` while `hardcharger_queue_depth{state="queued"}` counts the statement
as waiting. That gauge only counts requests that have reached local admission.

On a busy server, waiting statements can occupy all the threads that handle
sign-in and SQL, including SQL from administrators who bypass local admission.
Use the separate `/metrics` endpoint to check queue depth when it is enabled.
An existing client can check its statement status and request cancellation
over HTTP. Increasing DuckDB's `threads` does not change the number of
Chargewire threads.

### Waiting for workers

After local admission, the coordinator reserves worker slots and working memory
in node-name order. It holds earlier reservations while it waits for the next
node. Workers using those reservations skip the local statement queue. The
caller's statement keeps its local slot, if enforced, through the worker wait.
Bypassing the local queue still leaves worker admission in effect.

SQL Monitor shows a statement waiting for workers as queued. The web UI and interactive client identify
the node it is waiting on. The statement document keeps its normal
Chargewire lifecycle state and sets `distribution.state` to `queued`.
Inspect `distribution.admission` for the node, requested slots and resource.
The resource is `slots` for worker capacity, `memory` for the working memory
budget or `fifo` when an earlier request has priority. The `ahead` count
includes waiting requests on that node and excludes running statements.
If a worker supplies no details, the resource is `capacity` and the count
is absent. The live wait disappears when admission finishes.

In `auto`, a query may [race one node against the cluster](#racing-one-node-against-the-cluster).
While the local query runs, a worker wait on the cluster side belongs to
that side's internal session. SQL Monitor shows the user's statement as
executing and its progress document has no admission wait. The interactive
client and SQL Monitor identify which side answered first. If `auto` sends
the query directly across the cluster, the same wait appears on the user's
statement.

```sql
SET hardcharger.distribution_admission_timeout = 60;
```

This session setting limits time spent waiting in worker queues to 60 seconds
per statement in this example. The budget is shared across nodes and retries.
The default is 300 seconds and zero allows an unlimited wait. The local
`hardcharger.max_queue_wait` limit is separate. An earlier statement deadline
or client cancellation can end either wait. A distributed timeout identifies
the blocking node and releases partial reservations. In v2.15.0 this wait
had no separate deadline.

Set the startup default with `--cluster-distribution-admission-timeout`,
`HARDCHARGER_CLUSTER_DISTRIBUTION_ADMISSION_TIMEOUT` in the environment or
`cluster_distribution_admission_timeout` in YAML, in that order of precedence. Administrators
can change the default for new statements on the connected node or on all
current members. Each node restores its own startup value on global reset.

```sql
SET GLOBAL hardcharger.distribution_admission_timeout = 120 ON CLUSTER;
RESET GLOBAL hardcharger.distribution_admission_timeout ON CLUSTER;
```

A session override takes precedence until
`RESET hardcharger.distribution_admission_timeout`. Read-only sessions can
change their own value, though statements in those sessions currently run locally.

The coordinator first tries to reserve local capacity to replace all missing
worker shares. When that request cannot fit, a read at the head of the queue
can accept a smaller grant. All worker stages must be gathers with replaceable
shares, and no worker can already be known to be missing.

- A final merge of partial aggregates can give up all spare slots while
  statement retries remain. It consumes every share before returning a row.
- On the last attempt, including when `hardcharger.stage_retries = 0`,
  the aggregate keeps one spare per concurrent gather reader. Filtered
  scans, top-N queries and other eligible gathers keep that spare on every
  attempt. A gather with one local worker and 31 peers can then reserve
  two worker slots instead of 32.
  The coordinator's own memory charge still applies. Each reader can
  replace one lost share before passing that share's rows to its consumer.
  The spare also covers a worker that stops responding after the local
  grant but before dispatch. A local replacement does not count as a
  statement retry.

**Why 64 parts?** One statement may reserve at most 64 simultaneous
stage parts on any one node. A part is a unit of work such as a scan
or an exchange reader. The count includes slots reserved for recovery.
Each running part uses an internal cluster thread, often while waiting
for rows from another part. The cluster port has at least 128 threads
per node. The cap prevents a statement from using every thread while
the work it needs waits to run. It applies independently on each node,
regardless of cluster size or DuckDB's `threads` setting.

When covering every peer would exceed that limit on a node, a
read with replaceable streaming gathers can request one spare per reader
if that fits the limit. Such a plan previously ran without spares. It can
still do so under pressure, including on its final attempt.

The server never replays a whole statement after it starts returning rows.
If a share cannot be recovered and a statement retry is unsafe, the caller
gets an error. For example, a second lost share in a gather with one spare
fails the statement if no retries remain. Writes and exchanges keep their
original reservations. A statement whose required work exceeds the
node's memory budget still waits to run alone. A plan that needs more
than 64 simultaneous parts on a node even without spares is ineligible
for distributed execution.

### Checking worker capacity

An unrestricted administrator can compare current node budgets with the
planner's [`worker_capacity` estimate](#reading-explain-distributed).

```sql
SELECT node_name, threads, memory_limit_bytes, running_fragments, fragment_slots
FROM hardcharger_cluster_members() WHERE alive ORDER BY node_name;
```

`threads` is the shared DuckDB pool on each node. `fragment_slots` is the
node's capacity for worker sessions. `running_fragments` counts sessions
holding a slot, including results still being read. It excludes unused
reservations and the coordinator's own reducer. Subtracting these counts can
overstate free slots. A statement may also wait for its turn or for working
memory even when slots are free. Peer counts refresh on the next heartbeat.

For example, `--local-cluster 2 --duckdb threads=6 --memory-limit 8GiB`
gives each node three threads and 4 GiB. Each reserves 256 MiB for streams,
leaving 3,840 MiB (`4026531840` bytes) for DuckDB. `current_setting('memory_limit')`
displays a rounded size. For the exact finite engine limit use `memory_limit_bytes`
or the `hardcharger_duckdb_memory_limit_bytes` gauge.

At runtime, `SET GLOBAL threads = 8` changes only the connected node. An
unrestricted administrator can use [`ON CLUSTER`](../README.md#runtime-settings-across-the-cluster)
to set the value on each current member. Live changes to `threads` and
`memory_limit` go directly to each engine without dividing the values again.
They affect the admission memory budget for new grants, including a request
already waiting at the head of the queue. Existing grants remain valid.

### Execution progress

- **Live progress:** the web UI's query progress counts the worker tasks of every stage of a
  distributed statement, and says which side won a race.
- **SQL Monitor** shows each distributed statement's stages and fragments by node, live and
  in its history, with rows, bytes sent and received, spill and durations. The query
  profile's timeline (a Gantt chart of the coordinator and every node's statements) and the
  distributed execution plan cover every stage and node. Each node shows its timings from
  its own instrumentation, so turn on `enable_instrumentation` on every node; the timeline
  says so for a node that records none. See the
  [SQL Monitor guide](sql-monitor.md#a-clusters-nodes-and-distributed-statements).
- **The Cluster page** (`/ui/cluster`, and a header pill: "Cluster · N of M nodes") shows
  membership, node health, the threads and memory each node runs with, and active work
  across the nodes. Its [fragment counts](#checking-worker-capacity) measure
  occupied worker slots and capacity. They do not measure CPU usage.
- **In SQL:** `hardcharger_cluster_members()`, `hardcharger_cluster_check()`,
  `hardcharger_cluster_sessions()`, `hardcharger_cluster_live_queries()` and
  `hardcharger_cluster_query('<sql>')` (one statement on every node, with each node's rows)
  look across the cluster, for unrestricted administrators. `KILL SESSION` and
  `hardcharger_cancel()` reach a session on any node.
- **Runtime settings on every node:** `SET GLOBAL <setting> = <value> ON CLUSTER` and
  `RESET GLOBAL <setting> ON CLUSTER`.

## Performance

Queries derived from TPC-H at scale factor 1000, with the data in a DuckLake on Amazon S3,
the 22 queries run one after another:

| Configuration | Total for the 22 queries |
| --- | ---: |
| Hardcharger, 8 × AWS m8gd.8xlarge (32 vCPU, 128 GB each) | **105.6 s** |
| Hardcharger, 1 × AWS m8gd.8xlarge | 675.8 s |
| DuckDB, 1 × AWS r9gd.16xlarge (64 vCPU) | 118.1 s |

Eight nodes were about 6.4 times as fast as one node of the same size. On the cluster,
TPC-H, TPC-DS and ClickBench return correct results at scale factor 1000, verified against
DuckDB's answers.

Derived from the TPC-H benchmark; not an official TPC-H result and not comparable to
published TPC-H results, as these results do not comply with the TPC-H specification.
TPC-H™ is a trademark of the Transaction Processing Performance Council (TPC).

## Settings reference

### Server options

Set them in the YAML file, as `--flag-name` options or as `HARDCHARGER_<NAME>` environment
variables. They take effect at startup.

| Option | Default | What it is |
| --- | --- | --- |
| `cluster_port` | `0` | The node-to-node listener. `0`: the server is not a cluster node. |
| `cluster_id` | none | The UUID every node of the cluster shares. Required with `cluster_port`. |
| `secret_key` | none | Signs the tokens every node accepts; the same on every node. Required with `cluster_port`. |
| `cluster_enabled` | `true` | `false` keeps the cluster settings but runs the server on its own. |
| `cluster_node_name` | the host name | This node's name, as its certificate names it. |
| `cluster_advertise_url` | `https://<host name>:<cluster_port>` | Where the other nodes reach this node's cluster port. |
| `cluster_ca_cert`, `cluster_cert`, `cluster_key` | none | The cluster CA, this node's certificate chain and its key (PEM). |
| `cluster_identity_source` | `san_uri` | Where a node certificate carries the node's identity: `san_uri` or `subject_cn`. |
| `cluster_crl_file` | none | Revoked node certificates (PEM CRLs), reloaded when the file changes. |
| `cluster_peers` | none | The other nodes' cluster URLs, for a cluster without a PostgreSQL store. |
| `cluster_role` | `both` | `coordinator` (takes clients), `worker` (runs parts of statements) or `both`. |
| `cluster_exchange_port` | `0` | The port for rows between nodes. `0`: any free port, which the nodes tell each other. |
| `cluster_exchange_mode` | `direct` | `direct`, `object_store` or `auto`. |
| `cluster_exchange_location` | none | Where `object_store` exchanges write: `s3://`, `gs://`, `azure://` or a shared directory. |
| `cluster_exchange_object_wait_seconds` | `300` | How long a stage waits for its input in object storage. |
| `cluster_exchange_object_retention_hours` | `24` | Exchange objects older than this are swept. |
| `cluster_exchange_bloom_max_bytes` | `67108864` | The largest runtime filter (8 KiB to 64 MiB). |
| `cluster_distribution` | `auto` | The server's default mode: `auto`, `off` or `force`. |
| `cluster_distribution_admission_timeout` | `300` | Seconds to [wait for workers](#waiting-for-workers) across nodes and retries. Zero allows an unlimited wait. |
| `cluster_heartbeat_seconds` | `2` | How often a node records itself and reads the others. |
| `cluster_node_timeout_seconds` | `30` | How long a node may not answer before the others give it up. |
| `cluster_stream_idle_seconds` | `60` | How long a node keeps a result stream that its reader has stopped taking. |
| `cluster_stage_memory_bytes` | `0` | A cap on the rows a node holds between stages, past which they spill to disk. `0`: no cap of their own (they count against the memory limit). |
| `cluster_spill_directory` | the server's scratch directory | Where those rows spill. |
| `cluster_write_orphan_lease_seconds` | `86400` | When the files of a write that never committed are removed. |
| `cluster_client_url` | none | Where clients reach this node's client port, to read a scan's shares from it directly. |
| `cluster_insecure_peers` | `false` | Development only: a plaintext cluster port, nodes trusted on the secret key alone. |
| `local_cluster` | `0` | Start a local cluster of this many nodes (2 to 8) on this machine, for trying it out. |
| `local_cluster_directory` | `<database>-local-cluster` | Where a local cluster keeps its files. |

### Session settings

| Setting | Default | Scope | What it is |
| --- | --- | --- | --- |
| `hardcharger.distribution` | `cluster_distribution` | session or global | `auto`, `off` or `force`. |
| `hardcharger.race_delay_ms` | `1000` | session | When the cluster joins a race (`0`: at once, `-1`: no race). |
| `hardcharger.distribution_admission_timeout` | `cluster_distribution_admission_timeout` | session or global | Seconds to [wait for workers](#waiting-for-workers) across a statement's attempts. Default 300. Zero allows an unlimited wait. |
| `hardcharger.race_min_rows` | `1000000` | session | Below this estimate after scan filters, run locally if the upper bound did not apply. |
| `hardcharger.race_max_rows` | `1000000000` | session | Above this estimate before scan filters, skip the race and [compare costs](#racing-one-node-against-the-cluster). Zero disables the bound. |
| `hardcharger.stage_retries` | `2` | session | How often a `SELECT` that lost a node runs again without it (0 to 10). |
| `hardcharger.exchange_bloom` | `true` | session | Runtime filters on joins whose rows travel. |
| `hardcharger.exchange_bloom_max_bytes` | `cluster_exchange_bloom_max_bytes` | session or global | The largest runtime filter. |
| `hardcharger.ndv_estimates` | `true` | session | Distinct-count sketches for join and `GROUP BY` estimates. |
| `hardcharger.ndv_background` | `true` | session | Take missing sketches in the background instead of before planning. |
| `hardcharger.cluster_spill_directory` | `cluster_spill_directory` | global | Where this node's staged rows spill. |

## Limitations in Hardcharger 2.15

- `UPDATE`, `DELETE` and `MERGE` distribute only the finding of rows; the coordinating node
  writes the changes. Distributed writes go into DuckLake tables only.
- Statements run on one node when they call volatile functions, use a session's own state
  (an open transaction, `SET ROLE`, session variables, temporary objects, session settings
  such as `TimeZone`), have bind parameters, call the server's own table functions
  (`hardcharger_sessions()` and the like), or have a row or masking policy applied for the
  caller. So do the write forms listed under [Writes](#writes-and-their-guarantees).
- A query whose rows would lose a `TIMETZ` offset or the name of an unnamed struct field,
  or change a `BIT` value, on the way between nodes runs on one node; cast the value or
  name the field to distribute it.
- An Iceberg table read `AT (TIMESTAMP => ...)` is read by the coordinating node and sent to
  the others; a table without a snapshot, or whose columns changed after its snapshot, runs
  on one node.
- Before a `SELECT` returns its first row, a lost worker's share can be replaced
  or the statement can retry without that worker (`hardcharger.stage_retries`).
  Retries preserve pinned lake snapshots, including reads through views.
  If no such plan is available, `auto` fails the statement. Submitting it again
  starts a new read that may include later commits. A statement that already
  sent rows and a write also fail on worker loss.
- All nodes must run the same Hardcharger version.
- The iOS and Android apps run single-node servers only. The desktop app can run a local
  cluster for trying it out, or join an existing cluster.
