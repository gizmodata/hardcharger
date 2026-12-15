# SQL Monitor and server configuration

**Available in v2.1.0+.** Both tabs are part of the server's built-in SQL Editor web UI:
they work in browser sessions served with `--web-ui` and in the [desktop app](desktop-app.md).
Desktop users enable `enable_instrumentation` under Settings → Server options, save,
and restart the server to enable SQL Monitor.

Start the server with `--enable-instrumentation`, open `/ui/`, and sign in as an
unrestricted administrator, or as a user granted `SYSTEM ADMIN` who runs `SET ROLE SYSTEM
ADMIN` in an editor tab (the pages are offered while a tab's session acts as System Admin,
and each page's own session says `SET ROLE SYSTEM ADMIN` too). **SQL Monitor** refreshes every two seconds. Without
instrumentation its navigation item is disabled; `/ui/monitor` explains how to enable it.
**Server Configuration** is available even when instrumentation is disabled.

The server enforces both pages' permissions. A regular user, tenant administrator, or
administrator token limited by `catalog_access` cannot call the underlying administrative
functions. `HARDCHARGER_IS_FULL_ADMIN()` reports the caller's capability; UI navigation
uses it too. Each page has its own observer session with queue bypass explicitly enabled,
so it stays usable when all normal statement slots are occupied and never enters an
editor's transaction. That session closes when the page is left.

## Query progress

The Query tab observes its own Chargewire statement while it runs; this works without
instrumentation or administrator access. A local query shows DuckDB's estimated percentage
when available, otherwise an indeterminate bar. The server enables `enable_progress_bar`
and disables `enable_progress_bar_print` on new sessions, so tracking does not print to logs.
Users can override those session settings.

Distributed queries show completed workers, with **Worker progress** expanding their states
and individual estimates. Multi-stage queries count worker tasks across the stages started
so far, rather than inventing a whole-query percentage; the bar counts a running worker task by
its own estimate when it has one. For a distributed statement, the panel
also says how many of its stages are done. Workers completing may leave merging
or result transfer. A statement that raced one node against the cluster says which answered first. Status is sampled about every 250 ms while the result is open; observation
stops on completion, early result closure or cancellation. No monitoring SQL is submitted on
the editor session.

The CLI shows a transient bar on interactive output/error terminals for queries lasting more
than half a second. `--quiet` and redirected output suppress it. The bar clears before results
or errors, and Ctrl-C retains the normal cancellation behavior.

## Reading SQL Monitor

A cluster node also provides a **Cluster** page at `/ui/cluster`. It can connect
to an existing cluster through a node's client address and switch between local and
saved remote servers, including in the standalone desktop workspace. It shows membership,
node errors and active statements across nodes, with expandable distributed fragments.
The target server enforces unrestricted-administrator access. A separate observer session
closes when switching targets or leaving the page. See the
[desktop cluster guide](desktop-app.md#connect-to-an-existing-cluster) for connection and
local node setup instructions, and the [distributed query guide](distributed.md) for clusters
themselves.

On a server started as a local cluster (`hardcharger-server --local-cluster N`), the page also
has a **Local cluster** panel: each node's process, with **Stop worker**, **Kill** (ends the
worker as a crash would) and **Start worker**, and **Create TPC-H sample** at scale factor 0.1,
1 or 10 in a DuckLake every node attaches read-only.

![Cluster page with two live local nodes and active monitoring statements; hostname anonymized](assets/web-ui-cluster-light.png)

![SQL Monitor with recent outcomes, queue status, available slots, and filters](assets/web-ui-monitor-light.png)

- **Internal** and **Monitoring** row badges use producer-supplied query tags,
  matching their visibility toggles; a row can carry both. Each row also shows the
  distributed/local execution indicator, including the node count when distributed.
- **Queued** means the statement is waiting for a local concurrency slot or for
  [worker capacity](distributed.md#waiting-for-workers). A worker wait identifies
  the blocking node. **Executing** means the statement has started but has yet to
  produce its first batch. **Fetching** means the server has fetched a batch and still holds the result.
  All three remain visible regardless of the selected time window.
- **Succeeded**, **Failed**, **Cancelled**, **Execution timed out**, and **Queue timed out**
  describe completed attempts. The time window applies to completion time, so a query
  that started hours ago and just finished still appears in the default ten-minute window.
  **Queue timed out** applies to the local queue. Expiry of
  `hardcharger.distribution_admission_timeout` appears as **Execution timed out**,
  with the blocking node in the error.
- The queue cards show local queueing, enforced slots in use and available,
  queued statements, and capacity. Zero concurrency limit means unlimited concurrency;
  zero queue capacity means an unbounded queue. Administrators may bypass slots; those
  statements are visible but do not consume the enforced slot count. Lowering a live limit
  can leave more slots in use than the new limit until existing work finishes.
  A statement waiting for workers keeps any local slot it acquired, so the table
  can show **Queued** even with zero statements in the local queue. When a local
  query races a distributed attempt, only the waiting attempt reports a worker
  wait. The user's statement stays **Executing** while the local query runs.
- Choose 1 minute through 24 hours, filter by status or SQL/user/execution ID/query tags, pause
  automatic refresh, or click SQL for its full redacted text, identifiers, row count,
  timeline, cancellation reason, and error. Time filters always retain active work;
  explicit visibility, status and text filters still apply. Monitor queries are hidden by default.
- **Include internal queries** reveals statements tagged `internal: true`: generated
  cluster fragments, setup, stage reads/cleanup, heartbeat and cluster polling, and UI
  permission/identity probes. Classification never examines SQL text, so manually running
  the same SQL stays visible. Older untagged history stays visible too. **Include monitor
  queries** controls `monitoring: true` (and the existing `page: "sql-monitor"` tag).
  Each toggle adds its category: either toggle reveals a statement carrying both
  classifications. These display filters apply before the history cap and do not affect
  execution, recording or direct query-detail links; tags confer no authority.
- Search matches tag names and values, case-insensitively, within the loaded time window
  and history limit. Expand **Query tags** on a row to inspect its JSON; tags also appear
  in Query Details. For example, run `SET hardcharger.query_tag = '{"job":"daily-sales","team":"finance"}'`
  in an editor tab, then run the workload and search for `daily-sales`, `team` or `finance`.
  The editor preserves these session tags; internal UI probes use their own statement tags.
- Click a report column header to sort; click it again to reverse direction. **Elapsed**
  initially sorts longest first. The default is **Started / Queued**, newest start first,
  using enqueue time for statements still in the local queue. **Reset sorting** restores this default.
  Sorting stays selected during refreshes and applies to all loaded, filtered rows;
  missing values appear last. Active statements remain included without being pinned above
  newer statements.
- History starts with the most recent 1,000 recorded completions (plus a lookahead row
  and recent live completions); **Load 1,000 more completions** expands it. Active work is
  never subject to that cap. This page monitors this server instance, including with a
  shared PostgreSQL instrumentation catalog.

`hardcharger_live_queries()` is a synchronous snapshot independent of the asynchronous
history writer. It retains every active execution and the most recent 2,048 completions (up to 16 MiB, excluding query profiles)
to bridge write latency. The page merges it with the instrumentation `execution_details`
view by execution ID, preferring live state. `hardcharger_monitor_info()` provides a
consistent snapshot of queue counts plus instrumentation backlog, dropped and failed
event counters. Loss counters mean persisted history may be incomplete; the live
snapshot still shows active statements. State and queue counts are separate samples,
so a statement may finish between them.

The existing instrumentation timeline measures server processing, not proof of client
delivery. A result handle can be produced before its rows are evaluated. Fetch start is
the first batch fetched by the server, fetch end its final batch, and cursor close the
result's release. Streaming network delivery may continue after the server has fetched
the rows. The monitor cannot measure how long a client spends using downloaded data.
SQL text uses the same redaction and abbreviation rules as the query log.

### Captured query profiles

Click SQL to open a separate **Query details** window by default. Each window follows
that execution and refreshes every two seconds, independently of the monitor's filters,
recent-history cutoff, and original workspace. Its captured profile and JSON download
remain available after reloading the window. Choose **Query details → Below monitor**
for the inline layout; its **Pop out** button moves the current inspection to a window.
The layout preference is remembered. Browsers that block the pop-up show a notice and
fall back to inline details. The desktop app opens native inspector windows; stopping
or restarting its server closes the workspace and all inspectors. Closing a desktop
workspace also closes its inspectors and ends their observer sessions; cancelling the
transaction-close confirmation keeps all of those windows open. Browser pop-outs can
remain open independently of their original browser tab.

SQL text has a bordered, keyboard-focusable scroll area. Long lines wrap, and the
execution metadata stays outside that area. **Copy SQL** copies the complete captured
text, including content outside the visible scroll area.

The timing table separates queue wait, initial execution until the result cursor is ready,
fetch setup through the first batch, remaining result fetching, cursor release and total
elapsed time. Active steps show elapsed time so far
at the latest refresh. Completed steps stay fixed. A statement stopped in the local
queue shows execution as **Not started**. A worker wait occurs during execution,
so **Queue wait** stays fixed and **Execution / result cursor** keeps counting
while the status reads **Queued**. Missing timestamps stay unknown rather than becoming
zero durations. Timestamps use your local time; an end date is repeated only when it
differs from the start's calendar date. Hover the end time to see its full date.

Each inspector opens its own observer sessions and enforces the same unrestricted
administrator permission. It uses the existing short-lived sign-in in session storage;
credentials are never put in the detail URL or local storage. Closing the inspector
ends its own sessions without touching the monitored query or editor sessions.

Select a statement to retrieve its existing `query_profile` from instrumentation for that
execution ID and this server instance. The UI never reruns the statement or issues an
`EXPLAIN ANALYZE`. With `hardcharger.capture_query_profile` set to `standard` or `detailed`
for the original execution, its details show the operator tree, actual/estimated rows,
operator times, scan counts, query and CPU times, memory and I/O, and every other captured
metric group (optimizer, parser and planning metrics when present). Units come from the
server's `duckdb_available_metrics()` metadata; missing metrics remain missing, while zero
measurements are shown as zero. See [DuckDB 2.0 metrics](https://duckdb.org/docs/2.0/dev/metrics).

The SQL editor's **Profile** control, next to the catalog and schema pickers (after
**Distribution** on a cluster node), sets this for the tab's own session: **Off**, **Standard**
or **Detailed** runs `SET SESSION hardcharger.capture_query_profile = '…'` on it, so the tab's
next statements get a profile here and a timeline without typing the `SET`. Detailed captures
more metrics and costs more. The control shows what the session runs (a `SET` in the tab's SQL
shows there too), or, before the tab's first run, what a new session would run. The choice
belongs to the tab: it is set again on a session that replaces a lost one and after
**New session**. It can't change while a statement runs or a transaction is open, and it is
hidden on servers without the setting and in read-only sessions, which refuse the `SET`.

The Time column shows an Excel-style gradient data bar behind each duration. Bar length is
relative to the slowest operator in that plan: red at 50% or more of the maximum, amber from
10% to below 50%, and blue below 10%. The legend, numbers and labels accompany the colors in
both themes. These compare cumulative operator durations, not elapsed query time.
**Slowest first** brings the expensive operators to the top; **Plan order** restores the tree.
Each parent can be collapsed, and **Collapse small subtrees** collapses branches whose summed
operator duration is at most 1% of the plan's summed operator durations. Branches with missing
measurements are never automatically classified as small. Estimated cardinalities use locale
thousands separators without rounding integer strings; estimates off by at least 10× have an
explicit underestimate/overestimate label.

Profiles are fetched only for the selected statement, after its result closes and the
instrumentation writer records it. A pending profile is retried automatically. Completed
executions without a profile are labeled clearly; changing capture settings cannot produce
profiles retroactively. The current global capture setting is shown as context, since the
execution's session may have overridden it. Operator times can overlap with parallel work
and are not percentages of total elapsed time. All raw JSON can be inspected or downloaded
verbatim. Observer sessions disable their own profile capture to avoid profiling the monitor.

**Status display** chooses **Icons** (the default) or **Descriptions**, remembered in this
browser. Every icon has a tooltip and accessible name. Executing statements have a spinning
circle in both modes; reduced-motion preferences disable its animation.

### A cluster's nodes and distributed statements

The **Cluster** page shows every node the server knows, as `hardcharger_cluster_members()`
lists them, with its state and whether it is alive (heard from within five heartbeats), its
role, running fragments, threads, memory limit, versions, heartbeat age and node errors.
This node is marked. Store membership entries expire after five minutes without a
heartbeat, on a cleanup sweep every 30 heartbeats. Restarted processes have new instance
IDs; older instances disappear after this grace period. Returning nodes register again.
Explicitly configured peer addresses remain configured even while unreachable.
SQL Monitor does not repeat or poll this membership table.

The fragment count shows worker sessions holding a slot out of the node's
[worker capacity](distributed.md#checking-worker-capacity). It can include a
worker streaming results and excludes unused reservations. The thread count
is the shared DuckDB pool across sessions.

On a server that is a node of a [cluster](distributed.md), SQL Monitor’s
statements table gains a **Nodes** column: a statement that ran across the cluster says on how
many nodes (`2 nodes`, or `2 nodes · 1 failed`), one run here alone says `this node`. A
distributed statement's details list its fragments: each node, the fragment's state
(`running`, `succeeded`, `failed`), rows, duration and error, updated while the fragments run.
The record comes from the `distribution` column of `hardcharger_live_queries()` and of the
history's `execution_details`.

In that record, each stage has an entry in `stages` (`stage`, `what`, `state`, `nodes`,
`started_at`, `finished_at`) and each fragment names its `stage`. A statement the plan-based
planner distributed also has `"planner": "plan"`, and its stages carry `kind` (`gather`,
`runtime filter` or `exchange`), `estimated_rows`, `filters` (the runtime filter stages its
rows are tested against), `on_nodes: false` for one run on the asking node alone, and
`attempt` (from 2, for a run after a lost node). The record is the statement owner's and
administrators', as before.

Compare workers within the same stage using **Took**, **Rows**, **Arrow bytes**,
**Spill bytes** and **Read time**; a stage that exchanges rows between the nodes also shows the
bytes each node **Sent** and **Received** and how long that took. A long stream read can include waiting for another
worker to produce rows. Stages can overlap, so adding their durations can exceed
the query's elapsed time.

The **Query timeline** aligns coordinator and worker statements on a common wall-clock
axis. The coordinator row covers the parent statement, including time spent waiting.
A coordinator that also executes a fragment appears in its worker lane. For a distributed
statement, a **Stages** lane shows each stage as the coordinator saw it
(from its first fragment sent to its last one finished; a runtime filter built here, too), in
the order they started, with its kind, the nodes it ran on, its rows and estimate, the runtime
filters it tests and the attempt it belongs to after a lost node; each node's statements are
labelled with their stage. Select a bar
to inspect its profile. Both standard and detailed profiles capture operator spans on engines with
timestamp support. Where a statement's profile has them, expand its name to see the first start
and last end of each operator; a statement whose profile has no operator timestamps has nothing
to expand. The interval includes gaps between
operator calls and can overlap work on other threads. Operator timing in the profile
gives the accumulated work. Clocks on separate machines must be synchronized to
compare absolute positions across workers. Older captures still show recorded
statement intervals.

The **Distributed execution plan** shows the coordinator's final query at the
root, followed by all recorded worker stages and their physical operators.
In **Overlay** view, each step shows translucent bars in the workers' legend
colors. Stage and operator rows share a linear scale for the selected metric.
The longest bar identifies the largest recorded worker value across the plan.
Join rows show their join keys.

Choose **Parallel** to compare workers within a step on that step's own scale.
All workers start selected. Hiding workers preserves the scale in either view.
Use **Compare** to switch between time and actual rows. Expand the step to see each worker's value. Stage bars use
fragment elapsed time or output rows. Operator bars use each worker's recorded
measurements. Matching operators on the same input branch share a row. When worker plans diverge, the first row of each variant names the workers that took it. Operator times can overlap.

In **Query details**, choose **Open profile** beside a fragment, or select its worker
and stage from **Execution profile** above the operator tree. **Operator details →
Choose worker profile** returns to that selector from the coordinator plan. Each
tree and JSON download belong to the selected execution. Older fragments can be
inspected in the worker's monitor if they lack a recorded statement ID.

Enable instrumentation on the participating nodes. Before running the workload, use
`SET hardcharger.capture_query_profile = 'standard'` on the originating session (or choose
**Profile: Standard** in its editor tab) to capture worker operators. The `'detailed'`
setting also supports the timeline. Selecting a profile reads the
stored execution through the coordinator. It requires no direct worker URL.


SQL blocks offer **Formatted** and **Original** views, including each internal SQL
entry. Copy uses the displayed view. The fixed style uses leading commas, four-space
indentation, lowercase unquoted identifiers and uppercase keywords. Quoted names and
literal values remain intact; incomplete, truncated or unsupported SQL stays in its
original form with an explanation. Formatting is local and never reruns the query.

**Internal SQL** is collapsed by default. Expand it to see coordinator statements and
fragment SQL grouped by the node that executed them, with stages and retry attempts.
Generated filenames use named scalar binds such as `$hc_file_1`; repeated filenames share
a bind. Nested SQL uses `$hc_sql_…`. Each entry has a collapsed **Parameters** section
showing captured values, with a separate Formatted/Original toggle for nested SQL.
Copied SQL needs its parameters to run; **Copy captured parameters** includes capture
flags and is a diagnostic snapshot, not a ready-to-submit parameter object.

SQL and parameters use the server's credential redaction. Internal SQL has a 100,000-byte
limit, while ordinary statement logs retain their 4,000-byte limit. At most 128 coordinator
statements are captured. Each parameter snapshot captures up to 1,000 values with a
256,000-byte value budget: up to 4,096 bytes per filename or 100,000 per nested SQL value.
Truncated values and omitted parameters are labelled; execution uses the full values.
Peer session setup and nested worker calls are not separate entries. Older executions
retain their original captures and may have timings without recorded SQL.

The SQL editor shows the live cluster node count beside **Distribution**. It includes
the connected node and refreshes every five seconds while the editor is visible.
Query results display an icon with **Distributed · N nodes**, **Ran on this node**, or
**Execution unknown** when metadata cannot be read. Query Details repeats that indicator
beside the outcome at the top, in both inline details and separate windows.
The result indicator comes from the standard
Chargewire statement document's `distribution` field, via the JavaScript client's
`ResultStream.statement()`, without submitting another SQL statement. The UI reads
that snapshot while the row stream is open; the details page follows later updates.

The dedicated **Cluster** page defaults **Hide not-alive nodes** to enabled. Uncheck
it to inspect stale, stopped or unreachable members; the summary still counts every
known member and reports how many are hidden.

## Server Configuration

![Session and global configuration values with supported edit and reset controls](assets/web-ui-configuration-light.png)

`/ui/configuration` shows the selected session's effective value, explicit override
versus inheritance, global value, documented default, allowed scopes, startup flag and
description. Select the active editor's session or the workspace session; the session ID
is always visible. Each editor tab owns a separate session. A tab becomes available here
after its first query opens that session.

**Edit session** changes only that session. **Edit global** changes the server-wide value
used by sessions without an explicit override. **Reset session override** restores inheritance;
**Reset to startup value** restores the server's configured startup value, which may differ
from the built-in default. Only supported runtime scopes have editing controls. Startup
settings remain read-only and need a restart. Runtime changes are not written to YAML and
are lost on restart. Credentials, private keys and secret-bearing connection strings are
not included; this is not a full YAML configuration export.

Operational startup rows include cluster topology and heartbeat/stage-memory settings,
query limits and catalog/schema defaults, listener/Web UI/metrics controls, and guard
flags. They report the loaded configuration, including dormant cluster settings; automatic
values may resolve differently at runtime. Infrastructure rows are administrator-only.
`cluster_peers` is displayed as a JSON array, and credential values in cluster URLs are
redacted. See the [coverage inventory](settings-coverage.md) for the complete list.

Session reads and edits use `hardcharger_session_settings(session_id)`,
`hardcharger_set_session_setting(session_id, name, value)` and
`hardcharger_reset_session_setting(session_id, name)`. These require an unrestricted
administrator and reuse the server's setting validators. They access the target's locked
settings directly, without issuing SQL inside its transaction or waiting behind its active
or queued statement. Mutation functions are volatile and do not act during PREPARE or
EXPLAIN. Global changes use existing `SET GLOBAL` and `RESET GLOBAL` on the observer
connection. Both caller and target are recorded in the session-change audit log.

### Session controls in SQL Monitor

**Cancel work** cancels all queued and in-flight work in the selected statement's session,
including fetching, and keeps the session connected. It uses `hardcharger_cancel(session_id)`;
it is deliberately a session-work action, not a promise to cancel only one execution ID.
**End session** uses `KILL SESSION` to cancel work and disconnect that session (an open
transaction is rolled back). Both actions ask for confirmation identifying the user and
session. The monitor cannot cancel or end its own observer session, and ended sessions have
disabled controls. A statement that finishes before cancellation produces a clear "no active
work remained" response. The server enforces its existing session-control permissions.


## VARIANT display

The web UI and CLI recognize `arrow.parquet.variant` extension metadata, never merely a
struct with fields named `metadata` and `value`. They decode unshredded Parquet VARIANT v1
scalars, arrays and objects, including nested VARIANT fields, exact integers and decimals.
Text/CSV/clipboard display decoded values; JSON exports produce real JSON scalars and
objects rather than a string containing JSON. Excel keeps VARIANT as decoded text to
avoid rounding. Arrow and Parquet downloads preserve the received storage and schema;
the web inspector can also show that raw storage. Malformed encodings and unsupported
shredded representations show explicit diagnostics instead of failing the whole grid.

The implementations share encoding fixtures in `server/client/tests/data/variant.json`.
The CLI uses a compatible extension reader because Arrow C++ 26's experimental VARIANT
reader rejects DuckDB's nullable `value` field before any value can be displayed.

## Query workflow shortcuts

Query results and script messages link to the exact execution's SQL details, including the
server selected by a remote editor tab. Details and profiles are read from recorded execution
data; SQL is never rerun. Detail access requires an unrestricted administrator and instrumentation.

Use **Formatted / Original** to choose the SQL display; Copy follows that view. In the editor,
**Alt+Shift+F** or the context menu formats the selection or document, with Undo. Formatting
preserves literals and quoted names and falls back to the original SQL when unsupported.

The editor and interactive CLI show estimated DuckDB progress where available, and distinguish
execution from receiving results. Unknown progress stays indeterminate. CLI quiet mode and
redirected output do not contain progress bars. A statement gets an estimate once it has run for
the session's `progress_bar_time` (2 seconds by default), recomputed at most every 100 ms; Hardcharger Engine throttles these estimates because computing it
after every piece of work stalled plans with many parts.

## Query tags and visibility

SQL Monitor hides generated internal queries and its own monitoring queries by default. Tags,
not SQL text, identify these categories. **Include internal queries** and **Include monitor
queries** add their categories independently: either reveals a query tagged as both. Rows show
matching badges and expandable query tags; search includes tag names and values. Editor session
tags remain attached to user SQL.

Server Configuration also exposes startup-only result limits/retention, default catalog/schema,
listener addresses/ports, Web UI controls, metrics controls and guard flags. Infrastructure and
guard settings are administrator-only; secret values are not added to the inventory.
