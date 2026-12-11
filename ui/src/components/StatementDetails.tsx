import { useMemo, useRef, useState, type ReactNode } from "react";

import { SqlText } from "./SqlText";
import { queryTimings, timingElapsed, timingTimestamp } from "../lib/queryTiming";
import { parseDistribution, statusLabel, type MonitoredQuery } from "../lib/sqlMonitor";
import { InternalSqlDetails } from "./InternalSqlDetails";
import { DistributionDetails } from "./DistributionDetails";
import { ExecutionIndicator } from "./ExecutionIndicator";
import { QueryTimeline } from "./QueryTimeline";
import { QueryProfile } from "./QueryProfile";

export function StatementDetails({
  query,
  now,
  actions,
  server = "",
  cluster = false,
}: {
  query: MonitoredQuery;
  now: number;
  actions?: ReactNode;
  server?: string;
  /** The statement's server is a cluster member: say where a local statement ran too. */
  cluster?: boolean;
}) {
  const distribution = useMemo(() => parseDistribution(query.distribution), [query.distribution]);
  const [selected, setSelected] = useState("");
  const chooser = useRef<HTMLSelectElement>(null);
  const profilePanel = useRef<HTMLDivElement>(null);
  const workers = distribution?.fragments.filter((f) => f.statement_id) ?? [];
  const fragment = workers.find((f) => f.statement_id === selected || f.producer_statement_id === selected);
  const focusProfiles = () => {
    const target = chooser.current ?? profilePanel.current;
    target?.focus({ preventScroll: true });
    target?.scrollIntoView({ block: "start" });
  };
  return (
    <section className="monitor-detail" aria-label="Statement details">
      <div className="page-head">
        <h3>{statusLabel(query)}</h3>
        <ExecutionIndicator distribution={query.distribution} cluster={cluster} />
        {actions}
      </div>
      <SqlText key={query.execution_id} sql={query.sql_text} />
      <dl>
        <dt>Execution / statement</dt>
        <dd className="mono">
          {query.execution_id} / {query.statement_id}
        </dd>
        <dt>Session / user</dt>
        <dd>
          {query.session_id} / {query.username}
        </dd>
        <dt>Cancellation reason</dt>
        <dd>{query.cancel_reason || "—"}</dd>
        <dt>Query tags</dt>
        <dd className="mono">{query.query_tag || "—"}</dd>
      </dl>
      <div className="query-timings-scroll">
        <table className="query-timings" aria-label="Query step timings">
          <caption>Timing · local time</caption>
          <thead>
            <tr>
              <th scope="col">Step</th>
              <th scope="col">Started</th>
              <th scope="col">Ended</th>
              <th scope="col">Elapsed</th>
            </tr>
          </thead>
          <tbody>
            {queryTimings(query, now).map((step) => (
              <tr key={step.id} data-testid={`query-timing-${step.id}`}>
                <th scope="row">{step.label}</th>
                <td>{timingTimestamp(step.start)}</td>
                <td title={step.end === null ? undefined : timingTimestamp(step.end)}>
                  {step.end !== null ? timingTimestamp(step.end, step.start) : step.live ? "In progress" : step.empty}
                </td>
                <td className="mono">
                  {timingElapsed(step.elapsed)}
                  {step.live && <small className="query-timing-live"> so far</small>}
                </td>
              </tr>
            ))}
          </tbody>
        </table>
      </div>
      <p className="page-sub">
        Execution ends when the result cursor is ready; fetch setup includes producing the first batch. Total runs from
        enqueue or execution start through cursor close, rather than measuring client download time.
      </p>
      <QueryTimeline
        key={server + query.execution_id}
        query={query}
        distribution={distribution}
        now={now}
        server={server}
        openProfile={(id) => {
          setSelected(id);
          focusProfiles();
        }}
      />
      {distribution && (
        <>
          <DistributionDetails
            distribution={distribution}
            onProfile={(id) => {
              setSelected(id);
              focusProfiles();
            }}
          />
          <InternalSqlDetails key={query.execution_id} distribution={distribution} />
        </>
      )}
      {query.error_message && <pre className="result-error">{query.error_message}</pre>}
      {workers.length > 0 && (
        <label className="profile-controls">
          Execution profile
          <select ref={chooser} value={fragment ? selected : ""} onChange={(event) => setSelected(event.target.value)}>
            <option value="">Coordinator</option>
            {workers.map((f) => {
              const stage =
                distribution?.stages?.find((s) => s.stage === f.stage)?.what || f.stage || "Final statement";
              const label = `${f.retried_on || f.node} · ${stage}`;
              return [
                <option key={f.statement_id} value={f.statement_id}>
                  {label}
                </option>,
                f.producer_statement_id && (
                  <option key={f.producer_statement_id} value={f.producer_statement_id}>
                    {label} · Producer
                  </option>
                ),
              ];
            })}
          </select>
        </label>
      )}
      <div tabIndex={-1} ref={profilePanel}>
        <QueryProfile
          key={`${server}:${fragment ? selected : query.execution_id}`}
          executionId={fragment ? selected : query.execution_id}
          server={server}
          distribution={!fragment ? distribution : undefined}
          worker={fragment?.retried_on || fragment?.node}
          onInspectWorkers={!fragment && workers.length ? focusProfiles : undefined}
        />
      </div>
    </section>
  );
}
