import {
  ArrowDown,
  ArrowUp,
  ArrowUpDown,
  RotateCcw,
  Activity,
  ExternalLink,
  Pause,
  Play,
  RefreshCw,
  Square,
  XCircle,
} from "lucide-react";
import { useEffect, useRef, useState } from "react";

import { useAdminConnection } from "../lib/adminConnection";
import { SystemAdminHint, SystemAdminNotice } from "./SystemAdminNotice";
import {
  activeQuery,
  defaultMonitorSort,
  monitorElapsed,
  monitorQueueWait,
  monitorStartTime,
  nextMonitorSort,
  sortMonitoredQueries,
  monitorSql,
  type MonitorSortKey,
  type MonitorInfo,
  type MonitoredQuery,
} from "../lib/sqlMonitor";
import { errorMessage, useSession } from "../session";
import { StatementDetails } from "./StatementDetails";
import { queryDetailPath } from "../lib/route";
import { saveDetailDisplay, storedDetailDisplay, type DetailDisplay } from "../lib/sqlMonitor";
import { quoteLiteral } from "../lib/sql";
import { QueryStatus } from "./QueryStatus";
import { ExecutionIndicator } from "./ExecutionIndicator";
import { ConfirmSessionDialog } from "./ConfirmSessionDialog";
import { saveStatusDisplay, storedStatusDisplay, type StatusDisplay } from "../lib/sqlMonitor";

const timestamp = (ms: number | null) => (ms == null ? "—" : new Date(ms).toLocaleString());
const duration = (ms: number) =>
  ms < 1000 ? `${Math.max(0, Math.round(ms))} ms` : `${(Math.max(0, ms) / 1000).toFixed(1)} s`;

const sortColumns: { key: MonitorSortKey; label: string }[] = [
  { key: "status", label: "Status" },
  { key: "user", label: "User" },
  { key: "sql", label: "SQL / Execution" },
  { key: "started", label: "Started / Queued" },
  { key: "queueWait", label: "Queue wait" },
  { key: "elapsed", label: "Elapsed" },
  { key: "rows", label: "Rows fetched" },
];

export default function SqlMonitorPage() {
  const session = useSession();
  const { connection, error: connectionError, allowed, systemAdmin } = useAdminConnection("sql-monitor");
  const [sort, setSort] = useState(defaultMonitorSort);
  const [minutes, setMinutes] = useState(10);
  const [statusDisplay, setStatusDisplay] = useState(storedStatusDisplay);
  const [historyLimit, setHistoryLimit] = useState(1000);
  const [paused, setPaused] = useState(false);
  const [includeInternal, setIncludeInternal] = useState(false);
  const [includeMonitor, setIncludeMonitor] = useState(false);
  const [refresh, setRefresh] = useState(0);
  const [info, setInfo] = useState<MonitorInfo>();
  const [queries, setQueries] = useState<MonitoredQuery[]>();
  const [liveSessions, setLiveSessions] = useState<ReadonlySet<string>>(new Set());
  const [error, setError] = useState<string>();
  const [updated, setUpdated] = useState<number>();
  const [detailDisplay, setDetailDisplay] = useState(storedDetailDisplay);
  const [selected, setSelected] = useState<string>();
  const [filter, setFilter] = useState("");
  const [state, setState] = useState("all");
  const [acting, setActing] = useState<string>();
  const [actionNotice, setActionNotice] = useState<string>();
  const [confirmAction, setConfirmAction] = useState<{ query: MonitoredQuery; end: boolean }>();

  const sampling = useRef(Promise.resolve());
  useEffect(() => {
    if (!connection) return;
    let live = true;
    let timer: ReturnType<typeof setTimeout> | undefined;
    const poll = async () => {
      try {
        const table = await connection.query("SELECT * FROM hardcharger_monitor_info()");
        const next = table.get(0)?.toJSON() as unknown as MonitorInfo;
        if (!live) return;
        setInfo(next);
        if (next.instrumentation_enabled) {
          const location = await connection.query(
            "SELECT HARDCHARGER_INSTRUMENTATION_CATALOG() AS catalog, HARDCHARGER_INSTRUMENTATION_SCHEMA() AS schema",
          );
          if (!live) return;
          const at = location.get(0)!.toJSON() as { catalog: string; schema: string };
          const result = await connection.query(
            monitorSql(at.catalog, at.schema, minutes, includeMonitor, historyLimit, undefined, includeInternal),
          );
          if (!live) return;
          const sessions = await connection.query("SELECT session_id FROM hardcharger_sessions()");
          if (!live) return;
          setLiveSessions(new Set([...sessions.getChildAt(0)!] as string[]));
          setQueries([...result].map((r) => (r as unknown as { toJSON: () => MonitoredQuery }).toJSON()));
        }
        setError(undefined);
        setUpdated(Date.now());
      } catch (err) {
        if (live && !session.checkSignIn(err)) setError(errorMessage(err));
      } finally {
        // Schedule after completion: a slow sample never overlaps another poll.
        if (live && !paused) timer = setTimeout(load, 2000);
      }
    };
    const load = () => {
      sampling.current = sampling.current.then(async () => {
        if (live) await poll();
      });
    };
    load();
    return () => {
      live = false;
      clearTimeout(timer);
    };
  }, [connection, session, minutes, includeMonitor, includeInternal, paused, refresh, historyLimit]);

  const manageSession = async (query: MonitoredQuery, end: boolean) => {
    if (!connection || acting || query.session_id === connection.sessionId) return;
    setActing(query.session_id);
    setActionNotice(undefined);
    const operation = sampling.current.then(async () => {
      if (end) {
        await connection.execute(`KILL SESSION ${quoteLiteral(query.session_id)}`);
        return true;
      }
      const result = await connection.query(
        `SELECT hardcharger_cancel(${quoteLiteral(query.session_id)}) AS cancelled`,
      );
      return result.getChildAt(0)?.get(0) === true;
    });
    sampling.current = operation.then(
      () => {},
      () => {},
    );
    try {
      const changed = await operation;
      setActionNotice(
        end
          ? `Ended session ${query.session_id}.`
          : changed
            ? `Cancelled work in session ${query.session_id}.`
            : `No active work remained in session ${query.session_id}.`,
      );
      setRefresh((n) => n + 1);
    } catch (err) {
      if (!session.checkSignIn(err)) setActionNotice(errorMessage(err));
    } finally {
      setActing(undefined);
    }
  };

  const openDetails = (query: MonitoredQuery, forceWindow = false) => {
    if (detailDisplay === "inline" && !forceWindow) {
      setSelected(query.execution_id);
      return;
    }
    const opened = window.open(
      queryDetailPath(query.execution_id),
      `hardcharger-query-${query.execution_id}`,
      "popup,width=1100,height=850,resizable=yes,scrollbars=yes",
    );
    if (opened) {
      opened.focus();
      setSelected(undefined);
    } else {
      setSelected(query.execution_id);
      setActionNotice(
        "The detail window was blocked. Allow pop-ups for this server to open details in a separate window; showing details below for now.",
      );
    }
  };

  if (!allowed)
    return (
      <div className="sessions-page">
        <h2>SQL Monitor</h2>
        <p>Only unrestricted administrators can view SQL Monitor.</p>
        <SystemAdminHint />
      </div>
    );
  const disabled = info?.instrumentation_enabled === false || session.identity.instrumentationEnabled === false;
  const now = updated ?? 0;
  const rows = sortMonitoredQueries(
    (queries ?? []).filter(
      (q) =>
        (state === "all" ||
          (state === "active"
            ? activeQuery(q)
            : state === "timeout"
              ? q.status === "timeout" || q.cancel_reason === "timeout" || q.cancel_reason === "queue_timeout"
              : q.status === state)) &&
        `${q.sql_text} ${q.username} ${q.execution_id} ${q.query_tag ?? ""}`
          .toLowerCase()
          .includes(filter.toLowerCase()),
    ),
    sort,
    now,
  );
  const inspected = queries?.find((q) => q.execution_id === selected);
  const terminalCount = queries?.filter((q) => !activeQuery(q)).length ?? 0;
  return (
    <div className="sessions-page monitor-page">
      {confirmAction && (
        <ConfirmSessionDialog
          sessionId={confirmAction.query.session_id}
          username={confirmAction.query.username}
          end={confirmAction.end}
          onCancel={() => setConfirmAction(undefined)}
          onConfirm={() => {
            setConfirmAction(undefined);
            void manageSession(confirmAction.query, confirmAction.end);
          }}
        />
      )}
      <div className="page-head">
        <h2>
          <Activity size={20} /> SQL Monitor
        </h2>
        <p className="page-sub">
          {info?.cluster_node
            ? `Node ${info.cluster_node}’s recent queries and every active statement, with what each one ran on the other nodes.`
            : "This server’s recent queries and every active statement, including results still being fetched."}
        </p>
        <button type="button" className="btn btn-ghost" onClick={() => setRefresh((n) => n + 1)} disabled={!connection}>
          <RefreshCw size={14} /> Refresh
        </button>
      </div>
      {systemAdmin && <SystemAdminNotice />}
      {(connectionError || error) && (
        <div className="result-error" role="alert">
          <pre>{connectionError ?? error}</pre>
          {updated && <p>Showing the last successful sample from {timestamp(updated)}.</p>}
        </div>
      )}
      {actionNotice && (
        <p className="results-notice" role="status">
          {actionNotice}
        </p>
      )}
      {disabled ? (
        <div className="monitor-empty">
          <h3>Instrumentation is disabled</h3>
          <p>
            Start the server with <code>--enable-instrumentation</code> to enable SQL Monitor and record query history.
          </p>
        </div>
      ) : (
        <>
          {info && (
            <div className="monitor-stats" aria-label="Statement queue status">
              <div>
                <span>Statement queueing</span>
                <strong>{info.queueing_enabled ? "Enabled" : "Disabled · unlimited concurrency"}</strong>
              </div>
              <div>
                <span>Enforced slots in use / limit</span>
                <strong>
                  {info.queueing_enabled ? `${info.slots_in_use} / ${info.concurrency_limit}` : "Unlimited"}
                </strong>
              </div>
              <div>
                <span>Slots available</span>
                <strong>{info.slots_available?.toString() ?? "Unlimited"}</strong>
              </div>
              <div>
                <span>Queued statements</span>
                <strong>
                  {info.queued_statements.toString()} /{" "}
                  {info.queue_capacity > 0n ? info.queue_capacity.toString() : "unbounded"}
                </strong>
              </div>
            </div>
          )}
          {info && (
            <p className="page-sub">
              Administrators bypass the queue by default: <strong>{info.admin_bypass_default ? "Yes" : "No"}</strong>.
              This monitor uses a separate session that bypasses the queue. Bypassed statements do not consume enforced
              slots. Queue wait limit:{" "}
              {info.max_queue_wait_seconds > 0n ? `${info.max_queue_wait_seconds} seconds` : "unlimited"}.
            </p>
          )}
          <div className="monitor-controls">
            <label>
              Recent history{" "}
              <select aria-label="Recent history" value={minutes} onChange={(e) => setMinutes(Number(e.target.value))}>
                {[1, 5, 10, 30, 60, 360, 1440].map((m) => (
                  <option key={m} value={m}>
                    {m < 60 ? `${m} minutes` : `${m / 60} hours`}
                  </option>
                ))}
              </select>
            </label>
            <label>
              Status{" "}
              <select aria-label="Query status" value={state} onChange={(e) => setState(e.target.value)}>
                {[
                  ["all", "All"],
                  ["active", "All active"],
                  ["queued", "Queued"],
                  ["executing", "Executing"],
                  ["fetching", "Fetching"],
                  ["success", "Succeeded"],
                  ["error", "Failed"],
                  ["timeout", "Timed out"],
                  ["cancelled", "Cancelled"],
                ].map(([value, label]) => (
                  <option key={value} value={value}>
                    {label}
                  </option>
                ))}
              </select>
            </label>
            <label>
              Status display{" "}
              <select
                aria-label="Status display"
                value={statusDisplay}
                onChange={(e) => {
                  const value = e.target.value as StatusDisplay;
                  setStatusDisplay(value);
                  saveStatusDisplay(value);
                }}
              >
                <option value="icons">Icons</option>
                <option value="descriptions">Descriptions</option>
              </select>
            </label>
            <label>
              Query details{" "}
              <select
                aria-label="Query details"
                value={detailDisplay}
                onChange={(e) => {
                  const value = e.target.value as DetailDisplay;
                  setDetailDisplay(value);
                  saveDetailDisplay(value);
                }}
              >
                <option value="window">Separate window</option>
                <option value="inline">Below monitor</option>
              </select>
            </label>
            <input
              aria-label="Filter monitored queries"
              placeholder="Search tags, SQL, users, or IDs"
              value={filter}
              onChange={(e) => setFilter(e.target.value)}
            />
            <label title="Show queries tagged as internal by the UI or cluster nodes">
              <input type="checkbox" checked={includeInternal} onChange={(e) => setIncludeInternal(e.target.checked)} />{" "}
              Include internal queries
            </label>
            <label>
              <input type="checkbox" checked={includeMonitor} onChange={(e) => setIncludeMonitor(e.target.checked)} />{" "}
              Include monitor queries
            </label>
            <button
              type="button"
              className="btn btn-ghost"
              title="Restore start time, newest first (queue time for waiting statements)"
              disabled={sort.key === defaultMonitorSort.key && sort.direction === defaultMonitorSort.direction}
              onClick={() => setSort(defaultMonitorSort)}
            >
              <RotateCcw size={14} /> Reset sorting
            </button>
            <button type="button" className="btn btn-ghost" onClick={() => setPaused((v) => !v)}>
              {paused ? <Play size={14} /> : <Pause size={14} />}
              {paused ? "Resume" : "Pause"}
            </button>
          </div>
          <p className="page-sub" role="status">
            {updated
              ? `${rows.length} statements · ${paused ? "Paused" : "Refreshes every 2 seconds"} · Updated ${timestamp(updated)}`
              : "Loading…"}{" "}
            · Active statements always remain in the time window; visibility, status and text filters still apply.
          </p>
          {info && (
            <p className={`page-sub${info.history_dropped > 0n || info.history_failed > 0n ? " monitor-warning" : ""}`}>
              History is asynchronous · {info.history_backlog.toString()} events pending ·{" "}
              {info.history_dropped.toString()} dropped · {info.history_failed.toString()} failed.{" "}
              {info.history_dropped > 0n || info.history_failed > 0n
                ? "Recorded history may be incomplete; live statements are shown independently."
                : ""}
            </p>
          )}
          {terminalCount >= historyLimit && (
            <p className="results-notice">
              Showing up to {historyLimit.toLocaleString()} recorded completions plus recent live completions. Active
              statements are never capped.
              <button
                type="button"
                className="btn btn-ghost"
                onClick={() => setHistoryLimit((n) => Math.min(1_000_000, n + 1000))}
                disabled={historyLimit >= 1_000_000}
              >
                Load 1,000 more completions
              </button>
            </p>
          )}
          <div className="monitor-table-wrap">
            <table className="data-table monitor-table" data-testid="sql-monitor-table">
              <thead>
                <tr>
                  {sortColumns.map(({ key, label }) => (
                    <th
                      key={key}
                      scope="col"
                      aria-sort={sort.key === key ? (sort.direction === "asc" ? "ascending" : "descending") : undefined}
                    >
                      <button
                        type="button"
                        className="monitor-sort"
                        title={`Sort by ${label.toLowerCase()} ${nextMonitorSort(sort, key).direction === "asc" ? "ascending" : "descending"}${key === "started" ? "; uses queue time while waiting" : ""}`}
                        onClick={() => setSort((current) => nextMonitorSort(current, key))}
                      >
                        {label}
                        {sort.key === key ? (
                          sort.direction === "asc" ? (
                            <ArrowUp size={13} aria-hidden="true" />
                          ) : (
                            <ArrowDown size={13} aria-hidden="true" />
                          )
                        ) : (
                          <ArrowUpDown size={13} aria-hidden="true" />
                        )}
                      </button>
                    </th>
                  ))}
                  <th>Session actions</th>
                </tr>
              </thead>
              <tbody>
                {rows.map((q) => (
                  <tr key={q.execution_id} className={q.execution_id === selected ? "row-current" : undefined}>
                    <td>
                      <QueryStatus query={q} display={statusDisplay} />
                    </td>
                    <td>{q.username}</td>
                    <td>
                      <button
                        type="button"
                        className="monitor-sql mono"
                        onClick={(event) => {
                          // Monaco's WebKit clipboard workaround listens on the page
                          // container; a popup consumes this gesture before it runs.
                          event.stopPropagation();
                          openDetails(q);
                        }}
                        title="View statement details"
                      >
                        {q.sql_text || "(SQL unavailable)"}
                      </button>
                      <span className="query-kind-badges">
                        <ExecutionIndicator distribution={q.distribution} cluster={!!info?.cluster_node} />
                        {q.is_internal && (
                          <span className="query-kind-badge" title="Tagged as internal by its producer">
                            Internal
                          </span>
                        )}
                        {q.is_monitoring && (
                          <span className="query-kind-badge" title="Tagged as monitoring SQL">
                            Monitoring
                          </span>
                        )}
                      </span>
                      <small className="mono">{q.execution_id}</small>
                      {q.query_tag && q.query_tag !== "{}" && (
                        <details className="monitor-query-tags">
                          <summary>Query tags</summary>
                          <code>{q.query_tag}</code>
                        </details>
                      )}
                    </td>
                    <td>{timestamp(monitorStartTime(q))}</td>
                    <td>{monitorQueueWait(q, now) == null ? "—" : duration(monitorQueueWait(q, now)!)}</td>
                    <td>{duration(monitorElapsed(q, now))}</td>
                    <td>{q.rows_fetched?.toLocaleString() ?? "—"}</td>
                    <td className="monitor-session-actions">
                      {activeQuery(q) && (
                        <button
                          type="button"
                          className="btn btn-ghost btn-sm"
                          disabled={
                            Boolean(acting) || q.session_id === connection?.sessionId || !liveSessions.has(q.session_id)
                          }
                          title="Cancel all queued and in-flight work in this session; keep it connected"
                          onClick={() => setConfirmAction({ query: q, end: false })}
                          aria-label={`Cancel work in session ${q.session_id}`}
                        >
                          <Square size={13} /> Cancel work
                        </button>
                      )}
                      <button
                        type="button"
                        className="btn btn-ghost btn-sm btn-danger-text"
                        disabled={
                          Boolean(acting) || q.session_id === connection?.sessionId || !liveSessions.has(q.session_id)
                        }
                        title={
                          liveSessions.has(q.session_id)
                            ? `End session ${q.session_id} and cancel its work`
                            : "This session has already ended"
                        }
                        onClick={() => setConfirmAction({ query: q, end: true })}
                        aria-label={`End session ${q.session_id}`}
                      >
                        <XCircle size={13} /> End session
                      </button>
                    </td>
                  </tr>
                ))}
              </tbody>
            </table>
          </div>
          {queries && rows.length === 0 && <p className="monitor-empty">No statements match this window and filter.</p>}
          {inspected && (
            <StatementDetails
              query={inspected}
              now={now}
              cluster={!!info?.cluster_node}
              actions={
                <>
                  <button
                    type="button"
                    className="btn btn-ghost"
                    onClick={(event) => {
                      event.stopPropagation();
                      openDetails(inspected, true);
                    }}
                  >
                    <ExternalLink size={14} /> Pop out
                  </button>
                  <button type="button" className="btn btn-ghost" onClick={() => setSelected(undefined)}>
                    Close details
                  </button>
                </>
              }
            />
          )}
          <p className="page-sub">
            Fetching means the server is reading or retaining the result for the client; these timestamps measure server
            processing, not confirmed delivery to the client. SQL uses the server’s redacted statement text.
          </p>
        </>
      )}
    </div>
  );
}
