import { useEffect, useMemo, useState } from "react";
import type { Connection } from "@gizmodata/chargewire";
import { useAdminConnection } from "../lib/adminConnection";
import { onProfileWorker, parseProfile, profileSql } from "../lib/queryProfile";
import { quoteIdentifier, quoteLiteral } from "../lib/sql";
import {
  activeQuery,
  distributionStages,
  monitorTime,
  stageDescription,
  type Distribution,
  type MonitoredQuery,
} from "../lib/sqlMonitor";
import { errorMessage } from "../session";

interface Task {
  id: string;
  node: string;
  label: string;
  producer?: boolean;
}
interface Span {
  start: number;
  end: number | null;
}
interface OperatorSpan extends Span {
  label: string;
  depth: number;
  work?: number;
}
interface WorkerTimes {
  spans: Map<string, Span>;
  // The node records no instrumentation (enable_instrumentation is off there), so it has no timings.
  off?: boolean;
}
interface InstrumentationAt {
  catalog: string;
  schema: string;
}

const elapsed = (ms: number) =>
  Math.abs(ms) < 1000 ? `${Number(ms.toFixed(1))} ms` : `${Number((ms / 1000).toFixed(3))} s`;

const instrumentationSql =
  "SELECT HARDCHARGER_INSTRUMENTATION_ENABLED() AS enabled, HARDCHARGER_INSTRUMENTATION_CATALOG() AS catalog, HARDCHARGER_INSTRUMENTATION_SCHEMA() AS schema";

// Where a node (this server for none) keeps its instrumentation; null when it records none.
async function instrumentationAt(connection: Connection, node?: string): Promise<InstrumentationAt | null> {
  const where = await connection.query(node ? onProfileWorker(node, instrumentationSql) : instrumentationSql);
  const at = where.get(0)?.toJSON() as { enabled?: boolean | null; catalog?: unknown; schema?: unknown } | undefined;
  if (!at || at.enabled === false || typeof at.catalog !== "string" || typeof at.schema !== "string") return null;
  return { catalog: at.catalog, schema: at.schema };
}

const instrumentationOffNote = (node: string) =>
  `${node} records no timings: instrumentation is off on that node. Turn on enable_instrumentation there to see its statements on this timeline.`;

async function getWorkerTimes(connection: Connection, node: string, tasks: Task[]): Promise<WorkerTimes> {
  const at = await instrumentationAt(connection, node);
  if (!at) return { spans: new Map(), off: true };
  const source = `${quoteIdentifier(at.catalog)}.${quoteIdentifier(at.schema)}.execution_details`;
  const ids = tasks.map((t) => quoteLiteral(t.id)).join(", ");
  const rows = await connection.query(
    onProfileWorker(
      node,
      `SELECT statement_id,
    epoch_us(execution_start_time)::DOUBLE/1000 AS started,
    epoch_us(COALESCE(cursor_close_time, CASE WHEN status NOT IN ('queued', 'executing', 'fetching')
      THEN COALESCE(fetch_end_time, execution_end_time) END))::DOUBLE/1000 AS ended
    FROM ${source} WHERE statement_id IN (${ids}) AND hardcharger_cluster_node() = ${quoteLiteral(node)}
    AND json_extract_string(query_tag, '$.internal') = 'true'`,
    ),
  );
  const spans = new Map<string, Span>();
  for (let i = 0; i < rows.numRows; i++) {
    const r = rows.get(i)!.toJSON();
    if (typeof r.started === "number")
      spans.set(String(r.statement_id), { start: r.started, end: r.ended == null ? null : Number(r.ended) });
  }
  return { spans };
}

// A statement's operators with their first start and last end; none when its node records no
// instrumentation, no profile was captured, or the capture has no operator timestamps.
async function getOperators(
  connection: Connection,
  task: Task,
  places: Map<string, Promise<InstrumentationAt | null>>,
): Promise<OperatorSpan[]> {
  if (!places.has(task.node)) places.set(task.node, instrumentationAt(connection, task.node || undefined));
  const at = await places.get(task.node)!;
  if (!at) return [];
  const result = await connection.query(profileSql(at.catalog, at.schema, task.id, task.node || undefined));
  const raw: unknown = result.get(0)?.toJSON().profile;
  const ops: OperatorSpan[] = [];
  if (typeof raw === "string")
    for (const op of parseProfile(raw, new Map()).operators) {
      if (op.firstStartMs === undefined || op.lastEndMs === undefined) continue;
      const detail = op.extra.Conditions ?? op.extra.Table ?? op.extra.Function;
      ops.push({
        label:
          op.name +
          (typeof detail === "string"
            ? ` · ${detail}`
            : Array.isArray(detail)
              ? ` · ${detail.filter((v): v is string => typeof v === "string").join(", ")}`
              : ""),
        depth: op.depth,
        start: op.firstStartMs,
        end: op.lastEndMs,
        work: op.timing,
      });
    }
  return ops;
}

export function QueryTimeline({
  query,
  distribution,
  now,
  server,
  openProfile,
}: {
  query: MonitoredQuery;
  distribution?: Distribution;
  now: number;
  server: string;
  openProfile: (id: string) => void;
}) {
  const { connection, error: connectionError } = useAdminConnection("sql-monitor", server);
  const executionId = query.execution_id;
  const groups = useMemo(() => {
    const groups = new Map<string, Task[]>();
    for (const f of distribution?.fragments ?? []) {
      const node = f.retried_on || f.node;
      const tasks = groups.get(node) ?? [];
      const stage =
        distribution?.planner === "plan" && f.stage
          ? stageDescription(distribution, f.stage)
          : distribution?.stages?.find((s) => s.stage === f.stage)?.what || f.stage || "Final fragment";
      if (f.statement_id) tasks.push({ id: f.statement_id, node, label: stage });
      if (f.producer_statement_id)
        tasks.push({ id: f.producer_statement_id, node, label: `Producer · ${stage}`, producer: true });
      groups.set(node, tasks);
    }
    return groups;
  }, [distribution]);
  // Each stage as the asking node saw it (its clock): when its first fragment was sent and
  // its last one finished, with what the stage moved.
  const stageRows = useMemo(() => {
    if (!distribution) return [];
    return distributionStages(distribution).flatMap((id) => {
      const info = distribution.stages?.find((s) => s.stage === id);
      const start = monitorTime(info?.started_at);
      if (!id || !info || start === undefined) return [];
      const fragments = distribution.fragments.filter((f) => f.stage === id);
      const sum = (pick: (f: (typeof fragments)[number]) => number | undefined) =>
        fragments.some((f) => pick(f) != null) ? fragments.reduce((n, f) => n + (pick(f) ?? 0), 0) : undefined;
      const ranOn = new Set(fragments.map((f) => f.retried_on || f.node)).size;
      const facts = [
        `${ranOn} node${ranOn === 1 ? "" : "s"}`,
        sum((f) => f.rows) !== undefined ? `${sum((f) => f.rows)!.toLocaleString()} rows` : undefined,
        info.estimated_rows !== undefined ? `estimated ${info.estimated_rows.toLocaleString()} rows` : undefined,
        sum((f) => f.arrow_bytes) !== undefined
          ? `${sum((f) => f.arrow_bytes)!.toLocaleString()} Arrow bytes`
          : undefined,
        sum((f) => f.bytes_sent) !== undefined ? `${sum((f) => f.bytes_sent)!.toLocaleString()} bytes sent` : undefined,
        sum((f) => f.bytes_received) !== undefined
          ? `${sum((f) => f.bytes_received)!.toLocaleString()} bytes received`
          : undefined,
        fragments.some((f) => f.retried_on) ? "retried" : undefined,
        info.state,
      ].filter(Boolean);
      const running = info.state === "running" || fragments.some((f) => f.state === "running" || f.state === "queued");
      return [
        {
          id,
          label: stageDescription(distribution, id),
          kind: info.kind,
          facts: facts.join(" · "),
          span: { start, end: running ? null : (monitorTime(info.finished_at) ?? null) },
        },
      ];
    });
  }, [distribution]);
  const [times, setTimes] = useState(new Map<string, WorkerTimes>());
  const [errors, setErrors] = useState(new Map<string, string>());
  const [refresh, setRefresh] = useState(0);
  const [expanded, setExpanded] = useState(new Set<string>());
  // Until every statement's operator spans are in, the timeline is busy (aria-busy).
  const [operatorsLoaded, setOperatorsLoaded] = useState(false);
  const [operators, setOperators] = useState(new Map<string, OperatorSpan[] | { error: string }>());
  useEffect(() => {
    let live = true;
    setTimes(new Map());
    setErrors(new Map());
    setOperators(new Map());
    setOperatorsLoaded(false);
    if (connection)
      void (async () => {
        for (const [node, tasks] of groups) {
          if (!live) return;
          if (!tasks.length) continue;
          try {
            const r = await getWorkerTimes(connection, node, tasks);
            if (live) setTimes((prev) => new Map(prev).set(node, r));
          } catch (error) {
            if (live) setErrors((prev) => new Map(prev).set(node, errorMessage(error)));
          }
        }
        // Each statement's operator spans, so only a statement that has some offers to expand.
        const places = new Map<string, Promise<InstrumentationAt | null>>();
        const all: Task[] = [{ id: executionId, node: "", label: "" }, ...[...groups.values()].flat()];
        for (const task of all) {
          if (!live) return;
          let ops: OperatorSpan[] | { error: string };
          try {
            ops = await getOperators(connection, task, places);
          } catch (error) {
            ops = { error: `Operator timestamps unavailable: ${errorMessage(error)}` };
          }
          if (live) setOperators((prev) => new Map(prev).set(task.id, ops));
        }
        if (live) setOperatorsLoaded(true);
      })();
    return () => {
      live = false;
    };
  }, [connection, groups, refresh, executionId]);
  const root: Task = { id: query.execution_id, node: "", label: "Whole query" };
  const end =
    query.cursor_close_time ?? (activeQuery(query) ? null : (query.fetch_end_time ?? query.execution_end_time));
  const rootSpan: Span = { start: query.enqueue_time ?? query.execution_start_time, end };
  let origin = rootSpan.start;
  let limit = rootSpan.end ?? now;
  function include(span: Span) {
    origin = Math.min(origin, span.start);
    limit = Math.max(limit, span.end ?? now);
  }
  for (const group of times.values()) for (const span of group.spans.values()) include(span);
  for (const row of stageRows) include(row.span);
  for (const id of expanded) {
    const ops = operators.get(id);
    if (Array.isArray(ops)) for (const span of ops) include(span);
  }
  const range = Math.max(0.001, limit - origin);
  const anyOperators = [...operators.values()].some((ops) => Array.isArray(ops) && ops.length > 0);
  function toggle(task: Task) {
    const next = new Set(expanded);
    if (!next.delete(task.id)) next.add(task.id);
    setExpanded(next);
  }
  function bar(span: Span, caption: string, kind: string, inspect?: () => void, work?: number) {
    const finish = span.end ?? now;
    const title = `${caption} · start ${elapsed(span.start - rootSpan.start)} · ${span.end === null ? "running" : `end ${elapsed(finish - rootSpan.start)}`} · span ${elapsed(finish - span.start)}${work === undefined ? "" : ` · accumulated work ${elapsed(work * 1000)}`}`;
    const style = {
      left: `${(100 * (span.start - origin)) / range}%`,
      width: `${(100 * Math.max(0, finish - span.start)) / range}%`,
    };
    return (
      <div className="timeline-track">
        {inspect ? (
          <button
            type="button"
            className={`timeline-bar ${kind}`}
            style={style}
            title={title}
            aria-label={`Open profile for ${caption}`}
            onClick={inspect}
          />
        ) : (
          <span tabIndex={0} className={`timeline-bar ${kind}`} style={style} title={title} aria-label={title} />
        )}
      </div>
    );
  }
  function taskRow(task: Task, span?: Span) {
    const opened = expanded.has(task.id),
      ops = operators.get(task.id);
    return (
      <div key={task.id} className="timeline-task">
        <div className="timeline-row">
          {Array.isArray(ops) && ops.length > 0 ? (
            <button className="timeline-label" type="button" aria-expanded={opened} onClick={() => toggle(task)}>
              {opened ? "▾" : "▸"} {task.label}
            </button>
          ) : (
            <span className="timeline-label">{task.label}</span>
          )}
          {span ? (
            bar(
              span,
              `${task.node || "Coordinator"} · ${task.label}`,
              task.producer ? "producer" : task.node ? "worker" : "coordinator",
              () => openProfile(task.node ? task.id : ""),
            )
          ) : (
            <span className="page-sub">
              {times.get(task.node)?.off
                ? "Not recorded"
                : times.has(task.node) || errors.has(task.node)
                  ? "Timing unavailable"
                  : "Loading…"}
            </span>
          )}
          <span className="mono">{span ? elapsed((span.end ?? now) - span.start) : "—"}</span>
        </div>
        {opened &&
          Array.isArray(ops) &&
          ops.map((op, i) => (
            <div key={i} className="timeline-row timeline-operator">
              <span className="mono" style={{ paddingInlineStart: Math.min(op.depth, 8) * 8 + 12 }}>
                {op.label}
              </span>
              {bar(op, op.label, "operator", undefined, op.work)}
              <span className="mono">{elapsed(op.end! - op.start)}</span>
            </div>
          ))}
        {ops && !Array.isArray(ops) && <small role="status">{ops.error}</small>}
      </div>
    );
  }
  return (
    <section className="query-timeline" aria-label="Query timeline" aria-busy={!operatorsLoaded}>
      <h4>Query timeline</h4>
      <p className="page-sub">
        Time is relative to the start of the whole query. All nodes share this axis, and spans include waits.{" "}
        {anyOperators
          ? "Expand a statement for operator spans, or select its bar to open its profile."
          : "Select a bar to open its profile."}{" "}
        Cross-node alignment depends on clock synchronization.
      </p>
      <div className="timeline-row timeline-axis">
        <span>Node / statement</span>
        <div>
          {[0, 0.25, 0.5, 0.75, 1].map((f) => (
            <span key={f}>{elapsed(origin + range * f - rootSpan.start)}</span>
          ))}
        </div>
        <span>Span</span>
      </div>
      <strong>Coordinator</strong>
      {taskRow(root, rootSpan)}
      {distribution?.winner && (
        <small role="note">
          Race: {distribution.winner === "cluster" ? "the cluster" : "this node alone"} answered first
          {typeof distribution.head_start_ms === "number"
            ? ` after a ${elapsed(distribution.head_start_ms)} head start`
            : ""}
          ; the other run was cancelled.
        </small>
      )}
      {stageRows.length > 0 && (
        <div className="timeline-stages" data-testid="timeline-stages">
          <strong>Stages</strong>
          {stageRows.map((row) => (
            <div key={row.id} className="timeline-row" data-stage-kind={row.kind}>
              <span className="timeline-label mono">{row.label}</span>
              {bar(row.span, `${row.label} · ${row.facts}`, `stage${row.kind === "runtime filter" ? " filter" : ""}`)}
              <span className="mono">{elapsed((row.span.end ?? now) - row.span.start)}</span>
            </div>
          ))}
        </div>
      )}
      {[...groups]
        .sort(([a], [b]) => a.localeCompare(b))
        .map(([node, tasks]) => (
          <div key={node}>
            <strong>{node}</strong>
            {!tasks.length && <small>No worker statement ID was recorded.</small>}
            {tasks.map((task) => taskRow(task, times.get(node)?.spans.get(task.id)))}
            {times.get(node)?.off && <small role="note">{instrumentationOffNote(node)}</small>}
            {errors.has(node) && <small role="status">{errors.get(node)}</small>}
          </div>
        ))}
      {connectionError && <p role="status">{connectionError}</p>}
      {groups.size > 0 && (
        <button
          type="button"
          className="btn btn-ghost btn-sm"
          onClick={() => {
            setRefresh((v) => v + 1);
            setExpanded(new Set());
          }}
        >
          Refresh timeline
        </button>
      )}
    </section>
  );
}
