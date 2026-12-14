import { SqlText } from "./SqlText";
import type { Connection } from "@gizmodata/chargewire";
import { useEffect, useId, useMemo, useRef, useState, type ReactNode } from "react";

import {
  onProfileWorker,
  parseProfile,
  profileMetricText,
  profileSql,
  type ProfileOperator,
} from "../lib/queryProfile";
import { distributionStages, stageDescription, type Distribution, type DistributionFragment } from "../lib/sqlMonitor";
import { errorMessage } from "../session";

type Sample = { operators: ProfileOperator[]; truncated: boolean } | { message: string };
type Fragment = { id: string; node: string; label: string; record: DistributionFragment };

function members(records: DistributionFragment[]): Fragment[] {
  const count = new Map<string, number>();
  return records.map((record, i) => {
    const node = record.retried_on || record.node;
    const attempt = (count.get(node) ?? 0) + 1;
    count.set(node, attempt);
    return {
      id: record.producer_statement_id || record.statement_id || `missing:${record.stage || ""}:${i}`,
      node,
      label: attempt > 1 ? `${node} (${attempt})` : node,
      record,
    };
  });
}

interface OperatorBranch {
  key: string;
  slot: number;
  op: ProfileOperator;
  captures: { member: Fragment; op: ProfileOperator }[];
  children: Map<string, OperatorBranch>;
  parent?: OperatorBranch;
}

// Merge matching operators only under the same parent and in the same input slot.
// A worker-specific subtree therefore cannot shift a later sibling's measurements.
function alignOperators(fragments: Fragment[], samples: Map<string, Sample>) {
  const roots = new Map<string, OperatorBranch>();
  let profiles = 0;
  let truncated = false;
  for (const member of fragments) {
    const sample = samples.get(member.id);
    if (!sample || !("operators" in sample)) continue;
    profiles++;
    truncated ||= sample.truncated;
    const path: OperatorBranch[] = [];
    const nextSlot: number[] = [];
    for (const [index, op] of sample.operators.entries()) {
      const parent = path[op.depth - 1];
      const children = parent?.children ?? roots;
      const slot = nextSlot[op.depth] ?? 0;
      nextSlot[op.depth] = slot + 1;
      nextSlot[op.depth + 1] = 0;
      const x = op.extra;
      const signature = JSON.stringify([
        slot,
        op.name,
        x.Function,
        x.Table,
        x["Join Type"],
        x.Conditions,
        x.Projections,
        x.Groups,
        x.Aggregates,
        x["Order By"],
        x.Expression,
        x.Top,
        // A scan of the same relation may restrict the files differently on each worker.
        op.name === "TABLE_SCAN" && x.Table ? undefined : x.Filters,
      ]);
      let branch = children.get(signature);
      if (!branch) {
        branch = { key: JSON.stringify([member.id, index]), slot, op, children: new Map(), captures: [], parent };
        children.set(signature, branch);
      }
      branch.captures.push({ member, op });
      path[op.depth] = branch;
    }
  }
  const rows: OperatorBranch[] = [];
  const pending = [...roots.values()].sort((a, b) => a.slot - b.slot).reverse();
  while (pending.length) {
    const branch = pending.pop()!;
    rows.push(branch);
    const children = [...branch.children.values()].sort((a, b) => a.slot - b.slot);
    for (let i = children.length - 1; i >= 0; i--) pending.push(children[i]!);
  }
  return { rows, profiles, truncated };
}

async function fetchSample(connection: Connection, fragment: Fragment): Promise<Sample> {
  const { node, record } = fragment;
  if (!record.statement_id) return { message: "No worker statement ID was recorded." };
  const location = await connection.query(
    onProfileWorker(
      node,
      "SELECT HARDCHARGER_INSTRUMENTATION_CATALOG() AS catalog, HARDCHARGER_INSTRUMENTATION_SCHEMA() AS schema, HARDCHARGER_INSTRUMENTATION_ENABLED() AS enabled",
    ),
  );
  const at = location.get(0)?.toJSON();
  if (!at?.enabled) return { message: "Worker instrumentation is unavailable." };
  const read = (id: string) => connection.query(profileSql(String(at.catalog), String(at.schema), id, node));
  const result = await read(record.statement_id);
  const row = result.get(0)?.toJSON();
  if (!row?.profile)
    return { message: row?.finished ? "No profile was captured." : "No stored profile is available yet." };
  const parsed = parseProfile(String(row.profile), new Map());
  if (parsed.operators.length === 0) return { message: "No operator metrics were captured." };
  const producerId = record.producer_statement_id;
  const keep = parsed.operators.findIndex((op) => op.extra.Function === "HARDCHARGER_CLUSTER_KEEP");
  if (producerId && keep >= 0) {
    const producer = (await read(producerId)).get(0)?.toJSON();
    if (producer?.profile) {
      const child = parseProfile(String(producer.profile), new Map());
      const depth = parsed.operators[keep]!.depth + 1;
      parsed.operators.splice(keep + 1, 0, ...child.operators.map((op) => ({ ...op, depth: depth + op.depth })));
      parsed.operatorsTruncated ||= child.operatorsTruncated;
    }
  }
  return { operators: parsed.operators, truncated: parsed.operatorsTruncated };
}

type Metric = "timing" | "rows";
type Reading = { member: Fragment; value?: number };

function fragmentValue(record: DistributionFragment, metric: Metric) {
  if (metric === "rows") return record.rows;
  return record.duration_ms === undefined ? undefined : record.duration_ms / 1000;
}

type Comparison = { hidden: Set<string>; workers: string[]; metric: Metric; sharedMaximum?: number };

function StepRow({
  label,
  depth = 0,
  readings,
  workers,
  hidden,
  metric,
  sharedMaximum,
}: Comparison & { label: ReactNode; depth?: number; readings: Reading[] }) {
  const maximum = sharedMaximum ?? readings.reduce((m, r) => Math.max(m, r.value ?? 0), 0);
  const visible = readings.filter((r) => !hidden.has(r.member.node));
  const values = visible.flatMap((r) => (r.value === undefined ? [] : [r.value]));
  const format = (v?: number) => profileMetricText(v, metric === "timing" ? "seconds" : "absolute");
  const min = Math.min(...values),
    max = Math.max(...values);
  const range = !values.length ? "—" : min === max ? format(max) : `${format(min)} – ${format(max)}`;
  return (
    <details className="worker-step">
      <summary>
        <span className="worker-step-name" style={{ paddingInlineStart: Math.min(depth, 8) * 8 }}>
          {label}
        </span>
        <span className={sharedMaximum === undefined ? "worker-bars" : "worker-bars worker-overlay"}>
          {visible.map(({ member, value }, index) => (
            <span
              className="worker-track"
              style={
                sharedMaximum !== undefined && visible.length > 1
                  ? {
                      transform: `translateY(${(index / (visible.length - 1) - 0.5) * 56}%)`,
                    }
                  : undefined
              }
              role="img"
              key={member.id}
              data-color={workers.indexOf(member.node) % 6}
              title={`${member.label} · ${format(value)}`}
              aria-label={`${member.label} · ${format(value)}`}
            >
              <i
                data-empty={!value}
                style={{ width: `${maximum && value !== undefined ? (100 * value) / maximum : 0}%` }}
              />
            </span>
          ))}
        </span>
        <span className="worker-range">{range}</span>
      </summary>
      <dl className="worker-values">
        {visible.map(({ member, value }) => (
          <div key={member.id}>
            <dt>
              <i className="worker-swatch" data-color={workers.indexOf(member.node) % 6} />
              {member.label}
            </dt>
            <dd>{format(value)}</dd>
          </div>
        ))}
      </dl>
    </details>
  );
}

function StageComparison({
  fragments,
  title,
  samples,
  comparison,
  retry,
}: {
  fragments: Fragment[];
  title: string;
  samples: Map<string, Sample>;
  comparison: Comparison;
  retry: () => void;
}) {
  const { hidden, metric } = comparison;
  const [limit, setLimit] = useState(40);
  const aligned = useMemo(() => alignOperators(fragments, samples), [fragments, samples]);
  const visible = aligned.rows.filter((row) => row.captures.some((c) => !hidden.has(c.member.node)));
  const missing = fragments.filter((f) => !hidden.has(f.node) && !("operators" in (samples.get(f.id) ?? {})));
  const producerSql = new Map<string, string[]>();
  for (const { record, node } of fragments) {
    if (hidden.has(node) || !record.sql?.toLowerCase().includes("hardcharger_cluster_keep(")) continue;
    for (const p of record.parameters ?? []) {
      if (!("kind" in p) || p.kind !== "sql" || p.truncated) continue;
      producerSql.set(p.value, [...(producerSql.get(p.value) ?? []), node]);
    }
  }
  return (
    <section className="worker-stage" aria-label={title}>
      <StepRow
        {...comparison}
        label={<strong>{title}</strong>}
        readings={fragments.map((member) => ({
          member,
          value: fragmentValue(member.record, metric),
        }))}
      />
      {producerSql.size > 0 && (
        <details className="internal-sql-entry">
          <summary>Producer SQL</summary>
          {[...producerSql].map(([sql, nodes]) => (
            <div key={sql}>
              <strong>{nodes.join(", ")}</strong>
              <SqlText sql={sql} internal />
            </div>
          ))}
        </details>
      )}
      {missing.map((f) => {
        const sample = samples.get(f.id);
        return (
          <p key={f.id} role="status">
            {f.label} · {sample && "message" in sample ? sample.message : "Loading profile…"}
          </p>
        );
      })}
      {missing.some((f) => f.record.statement_id && samples.has(f.id)) && (
        <button type="button" className="btn btn-ghost" onClick={retry}>
          Refresh profiles
        </button>
      )}
      <div className="worker-operators">
        {visible.slice(0, limit).map(({ key, op, parent, captures }) => {
          const variant = captures.length < (parent?.captures.length ?? aligned.profiles);
          const detail = op.extra.Table ?? op.extra.Function ?? op.extra.Conditions;
          return (
            <StepRow
              key={key}
              {...comparison}
              label={
                <span className="mono">
                  {op.name}
                  {typeof detail === "string" && <small>{detail}</small>}
                  {variant && (
                    <small>
                      Branch ·{" "}
                      {captures
                        .filter((c) => !hidden.has(c.member.node))
                        .map((c) => c.member.label)
                        .join(", ")}
                    </small>
                  )}
                </span>
              }
              depth={op.depth + 1}
              readings={captures.map(({ member, op }) => ({ member, value: op[metric] }))}
            />
          );
        })}
      </div>
      {aligned.truncated && <p>Each worker profile shows up to 5,000 captured operators.</p>}
      {visible.length > limit && (
        <button className="btn btn-ghost" onClick={() => setLimit((n) => n + 40)}>
          Show more operators
        </button>
      )}
    </section>
  );
}

export function DistributedProfilePlan({
  distribution,
  connection,
  coordinator,
}: {
  distribution: Distribution;
  connection: Connection | undefined;
  coordinator: (compareFinal?: () => void) => ReactNode;
}) {
  const stages = useMemo(() => {
    const grouped = new Map<string, DistributionFragment[]>();
    for (const fragment of distribution.fragments) {
      const id = fragment.stage || "";
      if (!grouped.has(id)) grouped.set(id, []);
      grouped.get(id)!.push(fragment);
    }
    const order = distributionStages(distribution);
    return [...grouped]
      .sort(([a], [b]) => Number(b === "") - Number(a === "") || order.indexOf(a) - order.indexOf(b))
      .map(([id, records]) => ({ id, fragments: members(records).sort((a, b) => a.node.localeCompare(b.node)) }));
  }, [distribution]);
  const workers = [...new Set(stages.flatMap((s) => s.fragments.map((f) => f.node)))].sort((a, b) =>
    a.localeCompare(b),
  );
  const [hidden, setHidden] = useState(new Set<string>());
  const [metric, setMetric] = useState<Metric>("timing");
  const [view, setView] = useState("overlay");
  const finalStageId = useId();
  const [samples, setSamples] = useState<Map<string, Sample>>(new Map());
  const planMaximum = useMemo(() => {
    let maximum = 0;
    for (const { fragments } of stages) {
      for (const { record, id } of fragments) {
        maximum = Math.max(maximum, fragmentValue(record, metric) ?? 0);
        const sample = samples.get(id);
        if (sample && "operators" in sample)
          for (const op of sample.operators) maximum = Math.max(maximum, op[metric] ?? 0);
      }
    }
    return maximum;
  }, [stages, metric, samples]);
  const sampleCache = useRef(new Map<string, Sample>());
  useEffect(() => {
    sampleCache.current = new Map();
  }, [connection]);
  const [refresh, setRefresh] = useState(0);
  useEffect(() => {
    const cache = sampleCache.current;
    let cancelled = false;
    async function load() {
      setSamples(new Map(cache));
      for (const { fragments } of stages) {
        for (const f of fragments) {
          if (cancelled) return;
          if (cache.has(f.id)) continue;
          let sample: Sample;
          try {
            sample = connection ? await fetchSample(connection, f) : { message: "Worker connection unavailable." };
          } catch (e) {
            sample = { message: errorMessage(e) };
          }
          if (cancelled) return;
          cache.set(f.id, sample);
          setSamples(new Map(cache));
        }
      }
    }
    void load();
    return () => {
      cancelled = true;
    };
  }, [connection, stages, refresh]);
  return (
    <section className="worker-comparison" aria-label="Distributed execution plan">
      <h4>Distributed execution plan</h4>
      <div className="profile-controls">
        <fieldset>
          <legend>Workers</legend>
          {workers.map((node, index) => (
            <label key={node}>
              <input
                type="checkbox"
                checked={!hidden.has(node)}
                onChange={() =>
                  setHidden((previous) => {
                    const next = new Set(previous);
                    if (next.has(node)) next.delete(node);
                    else next.add(node);
                    return next;
                  })
                }
              />
              <i className="worker-swatch" data-color={index % 6} />
              {node}
            </label>
          ))}
        </fieldset>
        <label>
          Compare{" "}
          <select aria-label="Comparison metric" value={metric} onChange={(e) => setMetric(e.target.value as Metric)}>
            <option value="timing">Time</option>
            <option value="rows">Actual rows</option>
          </select>
        </label>
        <label>
          View{" "}
          <select aria-label="Worker bar view" value={view} onChange={(e) => setView(e.target.value)}>
            <option value="overlay">Overlay</option>
            <option value="parallel">Parallel</option>
          </select>
        </label>
      </div>
      <p className="page-sub">
        {view === "overlay"
          ? `Worker bars overlap on a shared scale across all steps${planMaximum > 0 ? ` (0–${profileMetricText(planMaximum, metric === "timing" ? "seconds" : "absolute")})` : ""}.`
          : "Bars follow the worker order above. Each step uses its largest recorded value as the scale."}{" "}
        Expand a step for exact values.
      </p>
      <div className="worker-root">
        <strong>Coordinator · final query</strong>
        <details className="worker-coordinator">
          <summary>Coordinator operators</summary>
          {coordinator(
            stages.some((s) => !s.id)
              ? () => {
                  const stage = document.getElementById(finalStageId);
                  stage?.focus();
                  stage?.scrollIntoView({ block: "center" });
                }
              : undefined,
          )}
        </details>
        {workers.every((n) => hidden.has(n)) ? (
          <p>Select a worker to compare.</p>
        ) : (
          stages.map(({ id, fragments }) => (
            <div key={id} id={id ? undefined : finalStageId} tabIndex={-1}>
              <StageComparison
                title={
                  !id
                    ? "Final worker fragments"
                    : distribution.planner === "plan"
                      ? stageDescription(distribution, id)
                      : distribution.stages?.find((s) => s.stage === id)?.what || id
                }
                fragments={fragments}
                samples={samples}
                comparison={{ hidden, workers, metric, sharedMaximum: view === "overlay" ? planMaximum : undefined }}
                retry={() => {
                  for (const f of fragments)
                    if (f.record.statement_id && "message" in (sampleCache.current.get(f.id) ?? {}))
                      sampleCache.current.delete(f.id);
                  setRefresh((n) => n + 1);
                }}
              />
            </div>
          ))
        )}
      </div>
    </section>
  );
}
