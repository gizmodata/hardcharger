import { quoteIdentifier, quoteLiteral } from "./sql";

export interface MonitorInfo {
  instrumentation_enabled: boolean;
  queueing_enabled: boolean;
  concurrency_limit: bigint;
  slots_in_use: bigint;
  slots_available: bigint | null;
  queued_statements: bigint;
  queue_capacity: bigint;
  max_queue_wait_seconds: bigint;
  admin_bypass_default: boolean;
  history_backlog: bigint;
  history_dropped: bigint;
  history_failed: bigint;
  /** The cluster this node is in (null: a server on its own). */
  cluster_id: string | null;
  cluster_node: string | null;
}

/** A row of hardcharger_cluster_members(). */
export interface ClusterMember {
  node_name: string; // empty for a peer this node has not reached yet
  instance_id: string; // the process; empty for such a peer
  url: string;
  role: string;
  state: string;
  this_node: boolean;
  alive: boolean;
  source: string;
  hardcharger_version: string | null;
  duckdb_version: string | null;
  hostname: string | null;
  heartbeat_age_seconds: number | null;
  threads: number | null;
  memory_limit_bytes: bigint | null;
  running_fragments: number | null;
  fragment_slots: number | null;
  error: string | null;
}

/** What a statement did across the cluster: the `distribution` JSON the server records. */
export interface Distribution {
  admission?: { node: string; resource: string; slots: number; ahead?: number };
  /** "fragments" (a query), "staged" (a query whose parts ran first), "pass_through" (a scan whose
   * shares the client reads straight from the nodes) or "write". */
  plan: string;
  nodes: number;
  state: string;
  fragments: DistributionFragment[];
  /** The stages the fragments ran under, with what each is in words ("" is the statement's own). */
  stages?: DistributionStage[];
  internal_sql?: InternalSql[];
  internal_sql_omitted?: number;
  /** "plan": the plan-based planner made it (each stage the result reads has an id of its own). */
  planner?: string;
  /** A race between this node alone and the cluster: who answered, after what head start. */
  winner?: string;
  head_start_ms?: number;
  /** How the cluster's side stood when the race ended: "won", "running" (a measured loss) or "finished". */
  cluster_side?: string;
  started_at?: string;
  finished_at?: string;
}
export type InternalParameter =
  { name: string; kind: "file" | "sql"; value: string; truncated: boolean } | { omitted: number };

function internalParameters(value: unknown): InternalParameter[] | undefined {
  if (!Array.isArray(value)) return undefined;
  return value.flatMap((item): InternalParameter[] => {
    if (!item || typeof item !== "object") return [];
    const p = item as Record<string, unknown>;
    if (typeof p["omitted"] === "number" && p["omitted"] > 0) return [{ omitted: p["omitted"] }];
    if (
      typeof p["name"] !== "string" ||
      typeof p["value"] !== "string" ||
      (p["kind"] !== "file" && p["kind"] !== "sql")
    )
      return [];
    return [{ name: p["name"], kind: p["kind"], value: p["value"], truncated: p["truncated"] === true }];
  });
}

export interface InternalSql {
  node: string;
  kind: string;
  sql: string;
  parameters?: InternalParameter[];
  stage?: string;
}
export interface DistributionStage {
  stage: string;
  what?: string;
  state?: string;
  nodes?: number;
  /** Plan-based planner: "gather", "runtime filter" or "exchange". */
  kind?: string;
  estimated_rows?: number;
  /** Runtime filter stages whose filters this stage's rows are tested against. */
  filters?: string[];
  /** The statement's run the stage belongs to, from 2 on after a lost node. */
  attempt?: number;
  /** False: the stage ran on the asking node alone. */
  on_nodes?: boolean;
  started_at?: string;
  finished_at?: string;
}
export interface DistributionFragment {
  /** DuckDB execution estimate, 0..1, when available. */
  progress?: number;
  node: string;
  state: string;
  rows?: number;
  arrow_bytes?: number;
  spill_bytes?: number;
  read_ms?: number;
  duration_ms?: number;
  error?: string;
  retried_on?: string;
  sql?: string;
  retry_original_sql?: string;
  parameters?: InternalParameter[];
  retry_original_parameters?: InternalParameter[];
  file?: string;
  /** The stage the fragment belongs to ("" for the statement's own), when the statement had stages. */
  stage?: string;
  /** A pass-through scan: the result partition this node's share is, and where the client reads it. */
  partition?: number;
  client_url?: string;
  statement_id?: string;
  producer_statement_id?: string;
  /** Exchange stages: what the node sent to and received from the other nodes, and how long it took. */
  bytes_sent?: number;
  bytes_received?: number;
  rows_sent?: number;
  rows_received?: number;
  send_ms?: number;
  receive_ms?: number;
  /** A stage's run on this node after an earlier one was lost (1 is the first). */
  attempt?: number;
}

/** The stages a distribution's fragments ran under, in order, "" (the statement's own) last. */
export function distributionStages(distribution: Distribution): string[] {
  const stages: string[] = [];
  for (const fragment of distribution.fragments) {
    if (typeof fragment.stage === "string" && !stages.includes(fragment.stage)) stages.push(fragment.stage);
  }
  const named = stages.filter((s) => s !== "");
  if (distribution.planner === "plan") {
    // Stage ids are not in run order (s10 sorts before s2): order by when each started.
    const start = (id: string) => monitorTime(distribution.stages?.find((s) => s.stage === id)?.started_at) ?? Infinity;
    named.sort((a, b) => start(a) - start(b));
  }
  return named.concat(stages.includes("") ? [""] : []);
}

/** The recorded JSON, or nothing for a statement run on this node alone (or a value that isn't it). */
export function parseDistribution(text: string | null | undefined): Distribution | undefined {
  if (!text) return undefined;
  try {
    const value: unknown = JSON.parse(text);
    if (!value || typeof value !== "object") return undefined;
    const record = value as Record<string, unknown>;
    if (!Array.isArray(record["fragments"])) return undefined;
    const wait = record["admission"] as Record<string, unknown> | null;
    const admission =
      record["state"] === "queued" &&
      wait &&
      typeof wait["node"] === "string" &&
      typeof wait["slots"] === "number" &&
      typeof wait["resource"] === "string"
        ? {
            node: wait["node"],
            slots: wait["slots"],
            resource: wait["resource"],
            ...(typeof wait["ahead"] === "number" ? { ahead: wait["ahead"] } : {}),
          }
        : undefined;
    const fragments = (record["fragments"] as Record<string, unknown>[]).map((f): DistributionFragment => ({
      ...(f as Partial<DistributionFragment>),
      producer_statement_id: typeof f["producer_statement_id"] === "string" ? f["producer_statement_id"] : undefined,
      parameters: internalParameters(f["parameters"]),
      retry_original_parameters: internalParameters(f["retry_original_parameters"]),
      sql: typeof f["sql"] === "string" ? f["sql"] : undefined,
      retry_original_sql: typeof f["retry_original_sql"] === "string" ? f["retry_original_sql"] : undefined,
      node: typeof f["node"] === "string" ? f["node"] : "",
      state: typeof f["state"] === "string" ? f["state"] : "",
    }));
    const stages = Array.isArray(record["stages"])
      ? (record["stages"] as Record<string, unknown>[])
          .filter((s) => typeof s["stage"] === "string")
          .map((s): DistributionStage => ({
            stage: s["stage"] as string,
            ...(typeof s["what"] === "string" ? { what: s["what"] } : {}),
            ...(typeof s["state"] === "string" ? { state: s["state"] } : {}),
            ...(typeof s["nodes"] === "number" ? { nodes: s["nodes"] } : {}),
            ...(typeof s["kind"] === "string" ? { kind: s["kind"] } : {}),
            ...(typeof s["estimated_rows"] === "number" ? { estimated_rows: s["estimated_rows"] } : {}),
            ...(Array.isArray(s["filters"])
              ? { filters: (s["filters"] as unknown[]).filter((f): f is string => typeof f === "string") }
              : {}),
            ...(typeof s["attempt"] === "number" ? { attempt: s["attempt"] } : {}),
            ...(typeof s["on_nodes"] === "boolean" ? { on_nodes: s["on_nodes"] } : {}),
            ...(typeof s["started_at"] === "string" ? { started_at: s["started_at"] } : {}),
            ...(typeof s["finished_at"] === "string" ? { finished_at: s["finished_at"] } : {}),
          }))
      : undefined;
    const internal = Array.isArray(record["internal_sql"])
      ? (record["internal_sql"] as unknown[]).flatMap((value): InternalSql[] => {
          if (!value || typeof value !== "object") return [];
          const entry = value as Record<string, unknown>;
          if (
            typeof entry["node"] !== "string" ||
            typeof entry["sql"] !== "string" ||
            typeof entry["kind"] !== "string"
          )
            return [];
          return [
            {
              node: entry["node"],
              sql: entry["sql"],
              parameters: internalParameters(entry["parameters"]),
              kind: entry["kind"],
              ...(typeof entry["stage"] === "string" ? { stage: entry["stage"] } : {}),
            },
          ];
        })
      : undefined;
    return {
      ...(admission ? { admission } : {}),
      ...(internal ? { internal_sql: internal } : {}),
      ...(typeof record["internal_sql_omitted"] === "number"
        ? { internal_sql_omitted: record["internal_sql_omitted"] }
        : {}),
      ...(stages ? { stages } : {}),
      ...(typeof record["planner"] === "string" ? { planner: record["planner"] } : {}),
      ...(typeof record["winner"] === "string" ? { winner: record["winner"] } : {}),
      ...(typeof record["head_start_ms"] === "number" ? { head_start_ms: record["head_start_ms"] } : {}),
      ...(typeof record["cluster_side"] === "string" ? { cluster_side: record["cluster_side"] } : {}),
      ...(typeof record["started_at"] === "string" ? { started_at: record["started_at"] } : {}),
      ...(typeof record["finished_at"] === "string" ? { finished_at: record["finished_at"] } : {}),
      plan: typeof record["plan"] === "string" ? record["plan"] : "fragments",
      nodes: typeof record["nodes"] === "number" ? record["nodes"] : fragments.length,
      state: typeof record["state"] === "string" ? record["state"] : "",
      fragments,
    };
  } catch {
    return undefined;
  }
}

/** How far the fragments are, 0..1: a finished fragment counts whole, a running one by its
 * DuckDB estimate when it has one. Undefined without fragments. */
export function distributionProgress(distribution: Distribution): number | undefined {
  const fragments = distribution.fragments;
  if (!fragments.length) return undefined;
  let done = 0;
  for (const f of fragments) {
    if (f.state === "succeeded") done += 1;
    else if (f.state === "running" && typeof f.progress === "number" && Number.isFinite(f.progress))
      done += Math.min(1, Math.max(0, f.progress));
  }
  return done / fragments.length;
}

/** A time the server writes in its documents ("2026-12-07 19:27:22.920059+00") as epoch ms. */
export function monitorTime(text: string | undefined): number | undefined {
  if (!text) return undefined;
  const iso = text.replace(" ", "T").replace(/([+-]\d\d)$/, "$1:00");
  const ms = Date.parse(iso);
  return Number.isFinite(ms) ? ms : undefined;
}

/** A stage in words: "stage 2: GET (gather, tests 1 runtime filter)". */
export function stageDescription(distribution: Distribution, stage: string | undefined): string {
  if (stage === "" || stage === undefined) return "statement";
  const stages = distributionStages(distribution);
  const info = distribution.stages?.find((s) => s.stage === stage);
  const notes = [
    info?.kind,
    info?.on_nodes === false ? "on the asking node" : undefined,
    info?.filters?.length
      ? `tests ${info.filters.length} runtime filter${info.filters.length === 1 ? "" : "s"}`
      : undefined,
    info?.attempt && info.attempt > 1 ? `attempt ${info.attempt}` : undefined,
  ].filter(Boolean);
  const number = `stage ${stages.indexOf(stage) + 1}`;
  return `${number}${info?.what ? `: ${info.what}` : ""}${notes.length ? ` (${notes.join(", ")})` : ""}`;
}

/** Show a race winner or a pending wait before reporting fragment counts. */
export function distributionSummary(distribution: Distribution): string {
  if (distribution.winner === "one node") return "This node answered first";
  if (distribution.winner === "cluster") return "Cluster answered first";
  if (distribution.admission) {
    const { node, resource, ahead } = distribution.admission;
    const reason = resource === "memory" ? "memory" : resource === "slots" ? "worker slots" : "capacity";
    const position = ahead ? ` · ${ahead} statement${ahead === 1 ? "" : "s"} ahead` : "";
    return `Waiting for ${reason} on ${node}${position}`;
  }
  const failed = distribution.fragments.filter((f) => f.state === "failed").length;
  const running = distribution.fragments.filter((f) => f.state === "running").length;
  const nodes = `${distribution.nodes} node${distribution.nodes === 1 ? "" : "s"}`;
  if (failed) return `${nodes} · ${failed} failed`;
  if (running) return `${nodes} · ${running} running`;
  return nodes;
}

export interface MonitoredQuery {
  is_internal?: boolean;
  is_monitoring?: boolean;
  execution_id: string;
  statement_id: string;
  session_id: string;
  username: string;
  sql_text: string;
  query_tag?: string | null;
  status: string;
  error_message: string | null;
  cancel_reason: string | null;
  rows_fetched: bigint | null;
  execution_start_time: number;
  execution_end_time: number | null;
  enqueue_time: number | null;
  fetch_start_time: number | null;
  fetch_end_time: number | null;
  cursor_close_time: number | null;
  /** The distribution JSON (parseDistribution), null for a statement run here alone. */
  distribution: string | null;
}

export const activeQuery = (query: MonitoredQuery): boolean =>
  ["queued", "executing", "fetching"].includes(query.status);

export type MonitorSortKey = "status" | "user" | "sql" | "started" | "queueWait" | "elapsed" | "rows";
export interface MonitorSort {
  key: MonitorSortKey;
  direction: "asc" | "desc";
}
export const defaultMonitorSort: MonitorSort = { key: "started", direction: "desc" };

// The local queue runs before planning, so its rows have no distribution.
// A queued row with a distribution is waiting for workers during execution.
// Keep the Queued badge and avoid parsing the plan on each sort comparison.
export const timingStatus = (q: MonitoredQuery): string =>
  q.status === "queued" && q.distribution ? "executing" : q.status;

export const monitorStartTime = (q: MonitoredQuery): number =>
  timingStatus(q) === "queued" ? (q.enqueue_time ?? q.execution_start_time) : q.execution_start_time;

export const monitorElapsed = (q: MonitoredQuery, now: number): number =>
  Math.max(0, (q.cursor_close_time ?? q.fetch_end_time ?? now) - (q.enqueue_time ?? q.execution_start_time));

export const monitorQueueWait = (q: MonitoredQuery, now: number): number | null =>
  q.enqueue_time == null
    ? null
    : Math.max(
        0,
        (timingStatus(q) === "queued"
          ? now
          : q.cancel_reason === "queue_timeout"
            ? (q.cursor_close_time ?? q.execution_end_time ?? now)
            : q.execution_start_time) - q.enqueue_time,
      );

export function nextMonitorSort(current: MonitorSort, key: MonitorSortKey): MonitorSort {
  return {
    key,
    direction:
      current.key === key
        ? current.direction === "asc"
          ? "desc"
          : "asc"
        : ["status", "user", "sql"].includes(key)
          ? "asc"
          : "desc",
  };
}

/** Sort the loaded sample using the same raw values as the displayed cells. */
export function sortMonitoredQueries(
  queries: readonly MonitoredQuery[],
  sort: MonitorSort,
  now: number,
): MonitoredQuery[] {
  const value = (q: MonitoredQuery) => {
    switch (sort.key) {
      case "status":
        return statusLabel(q);
      case "user":
        return q.username;
      case "sql":
        return q.sql_text;
      case "started":
        return monitorStartTime(q);
      case "queueWait":
        return monitorQueueWait(q, now);
      case "elapsed":
        return monitorElapsed(q, now);
      case "rows":
        return q.rows_fetched;
    }
  };
  return [...queries].sort((a, b) => {
    const av = value(a);
    const bv = value(b);
    // Missing values stay last in either direction; retain bigint precision.
    if (av == null && bv != null) return 1;
    if (bv == null && av != null) return -1;
    const comparison =
      av == null || bv == null
        ? 0
        : typeof av === "string" && typeof bv === "string"
          ? av.localeCompare(bv)
          : av < bv
            ? -1
            : av > bv
              ? 1
              : 0;
    return (
      comparison * (sort.direction === "asc" ? 1 : -1) ||
      monitorStartTime(b) - monitorStartTime(a) ||
      a.execution_id.localeCompare(b.execution_id)
    );
  });
}

export function statusLabel(query: Pick<MonitoredQuery, "status" | "cancel_reason">): string {
  if (query.cancel_reason === "queue_timeout") return "Queue timed out";
  if (query.cancel_reason === "timeout" || query.status === "timeout") return "Execution timed out";
  return (
    (
      {
        queued: "Queued",
        executing: "Executing",
        fetching: "Fetching",
        success: "Succeeded",
        error: "Failed",
        cancelled: "Cancelled",
      } as Record<string, string>
    )[query.status] ?? query.status
  );
}

/** Recent completions, plus EVERY live statement, with live state winning over
 * asynchronously written history. The history cap never limits active statements. */
export function monitorSql(
  catalog: string,
  schema: string,
  minutes: number,
  includeMonitor: boolean,
  historyLimit = 1000,
  executionId?: string,
  includeInternal = false,
): string {
  if (!Number.isInteger(minutes) || minutes < 1 || minutes > 1440)
    throw new Error("Choose between 1 minute and 24 hours");
  if (!Number.isInteger(historyLimit) || historyLimit < 1 || historyLimit > 1_000_000)
    throw new Error("Invalid history row limit");
  const history = `${quoteIdentifier(catalog)}.${quoteIdentifier(schema)}.execution_details`;
  const columns =
    "execution_id, statement_id, session_id, username, sql_text, status, error_message, cancel_reason, rows_fetched, execution_start_time, execution_end_time, enqueue_time, fetch_start_time, fetch_end_time, cursor_close_time, CAST(query_tag AS VARCHAR) AS query_tag, CAST(distribution AS VARCHAR) AS distribution";
  const recent = executionId
    ? "true"
    : `COALESCE(cursor_close_time, fetch_end_time, execution_end_time) >= current_timestamp - INTERVAL '${minutes} minutes'`;
  const execution = executionId ? `execution_id = ${quoteLiteral(executionId)}` : "true";
  const tag = "NULLIF(CAST(query_tag AS VARCHAR), '')";
  const monitorMatch = `COALESCE(json_extract_string(${tag}, '$.monitoring'), 'false') = 'true' OR COALESCE(json_extract_string(${tag}, '$.page'), '') = 'sql-monitor'`;
  // Explicit producer tags, never SQL-text guesses. Apply before the history cap too.
  const internalMatch = `COALESCE(json_extract_string(${tag}, '$.internal'), 'false') = 'true'`;
  // These are additive categories: either checkbox reveals a query tagged as both.
  const categories = [`(NOT (${internalMatch}) AND NOT (${monitorMatch}))`];
  if (includeInternal) categories.push(`(${internalMatch})`);
  if (includeMonitor) categories.push(`(${monitorMatch})`);
  const visible = includeInternal && includeMonitor ? "true" : `(${categories.join(" OR ")})`;
  return `WITH live AS (SELECT ${columns}, 1 AS priority FROM hardcharger_live_queries() WHERE ${execution}),
    history AS (SELECT ${columns}, 0 AS priority FROM ${history}
      WHERE instance_id = HARDCHARGER_CURRENT_INSTANCE()::UUID AND cursor_close_time IS NOT NULL
        AND ${execution} AND ${recent} AND ${visible}
      ORDER BY cursor_close_time DESC LIMIT ${historyLimit + 1}),
    merged AS (SELECT * FROM live UNION ALL SELECT * FROM history),
    ranked AS (SELECT *, row_number() OVER (PARTITION BY execution_id ORDER BY priority DESC) AS position FROM merged)
    SELECT * EXCLUDE (priority, position), (${internalMatch}) AS is_internal, (${monitorMatch}) AS is_monitoring FROM ranked
    WHERE position = 1 AND ${visible} AND (status IN ('queued', 'executing', 'fetching') OR ${recent})
    ORDER BY status IN ('queued', 'executing', 'fetching') DESC, COALESCE(enqueue_time, execution_start_time) DESC`;
}

export function queryDetailSql(catalog: string, schema: string, executionId: string): string {
  if (!/^[a-zA-Z0-9_-]{1,128}$/.test(executionId))
    throw new Error("This query detail link has an invalid execution ID.");
  return monitorSql(catalog, schema, 10, true, 1, executionId, true);
}

export type DetailDisplay = "window" | "inline";
const detailPreferenceKey = "hardcharger-ui:monitor-detail-display";
export function storedDetailDisplay(): DetailDisplay {
  try {
    return localStorage.getItem(detailPreferenceKey) === "inline" ? "inline" : "window";
  } catch {
    return "window";
  }
}
export function saveDetailDisplay(value: DetailDisplay) {
  try {
    localStorage.setItem(detailPreferenceKey, value);
  } catch {
    /* Storage is optional. */
  }
}

export type StatusDisplay = "icons" | "descriptions";
const preferenceKey = "hardcharger-ui:monitor-status-display";
export function storedStatusDisplay(): StatusDisplay {
  try {
    return localStorage.getItem(preferenceKey) === "descriptions" ? "descriptions" : "icons";
  } catch {
    return "icons";
  }
}
export function saveStatusDisplay(value: StatusDisplay) {
  try {
    localStorage.setItem(preferenceKey, value);
  } catch {
    /* Preference is session-only if storage is blocked. */
  }
}
