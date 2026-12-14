import { useId, useState } from "react";
import { ChevronDown, ChevronRight, Network } from "lucide-react";

import type { ClusterMember } from "../lib/sqlMonitor";

const age = (seconds: number | null) =>
  seconds == null
    ? "—"
    : seconds < 60
      ? `${seconds.toFixed(seconds < 10 ? 1 : 0)} s ago`
      : `${Math.round(seconds / 60)} min ago`;
const gib = (bytes: bigint | null) => (bytes == null ? "—" : `${(Number(bytes) / 1024 ** 3).toFixed(1)} GiB`);

/** The cluster this node is in: every node the server knows, as hardcharger_cluster_members() lists them. */
export function ClusterNodes({
  clusterId,
  members,
  collapsible = false,
  hideNotAlive = false,
}: {
  clusterId: string;
  members: ClusterMember[];
  collapsible?: boolean;
  hideNotAlive?: boolean;
}) {
  const [collapsed, setCollapsed] = useState(false);
  const tableId = useId();
  const alive = members.filter((m) => m.alive).length;
  const visible = hideNotAlive ? members.filter((m) => m.alive) : members;
  const heading = (
    <>
      <Network size={16} /> Cluster · {alive} of {members.length} node{members.length === 1 ? "" : "s"} alive
    </>
  );
  return (
    <section className="cluster-nodes" aria-label="Cluster nodes">
      <div className="page-head">
        <h3>
          {collapsible ? (
            <button
              type="button"
              className="cluster-toggle"
              aria-expanded={!collapsed}
              aria-controls={tableId}
              onClick={() => setCollapsed((value) => !value)}
            >
              {collapsed ? <ChevronRight size={16} /> : <ChevronDown size={16} />}
              {heading}
            </button>
          ) : (
            heading
          )}
        </h3>
        <small className="mono" title="cluster_id">
          {clusterId}
        </small>
      </div>
      {hideNotAlive && members.length > alive && (
        <p className="page-sub" role="status">
          {members.length - alive} not-alive node{members.length - alive === 1 ? "" : "s"} hidden.
        </p>
      )}
      <div className="monitor-table-wrap" id={tableId} hidden={collapsible && collapsed}>
        <table className="data-table monitor-table" data-testid="cluster-nodes-table">
          <thead>
            <tr>
              <th>Node</th>
              <th>State</th>
              <th>Role</th>
              <th>Fragments</th>
              <th>Threads</th>
              <th>Memory limit</th>
              <th>Versions</th>
              <th>Heartbeat</th>
            </tr>
          </thead>
          <tbody>
            {visible.map((m) => (
              <tr key={m.instance_id || m.url} className={m.this_node ? "row-current" : undefined} data-alive={m.alive}>
                <td>
                  <strong>{m.node_name || "(not reached yet)"}</strong>
                  {m.this_node && <span className="cluster-this-node"> · this node</span>}
                  <small className="mono">
                    {m.url}
                    {m.hostname ? ` · ${m.hostname}` : ""}
                  </small>
                </td>
                <td>
                  <span className={`cluster-state cluster-state-${m.alive ? "alive" : "down"}`}>
                    {m.alive ? m.state : m.state === "unreachable" ? "unreachable" : `${m.state} · not alive`}
                  </span>
                  {m.error && <small className="monitor-warning">{m.error}</small>}
                </td>
                <td>{m.role}</td>
                <td>
                  {m.running_fragments == null
                    ? "—"
                    : `${m.running_fragments}${m.fragment_slots == null ? "" : ` / ${m.fragment_slots}`}`}
                </td>
                <td>{m.threads ?? "—"}</td>
                <td>{gib(m.memory_limit_bytes)}</td>
                <td>
                  {m.hardcharger_version ?? "—"}
                  <small>DuckDB {m.duckdb_version ?? "—"}</small>
                </td>
                <td>{age(m.heartbeat_age_seconds)}</td>
              </tr>
            ))}
          </tbody>
        </table>
      </div>
    </section>
  );
}
