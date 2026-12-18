import type { Connection } from "@gizmodata/chargewire";
import { Network, RefreshCw } from "lucide-react";
import { useEffect, useRef, useState } from "react";

import { errorMessage, useSession } from "../session";
import { serverLabel, useServers, type ServerState } from "../lib/servers";
import { parseDistribution, type ClusterMember, type MonitorInfo } from "../lib/sqlMonitor";
import { DistributionDetails } from "./DistributionDetails";
import { ClusterNodes } from "./ClusterNodes";
import { AddServerDialog } from "./AddServerDialog";
import { LocalClusterPanel, type LocalClusterNode } from "./LocalClusterPanel";

export default function ClusterPage() {
  const session = useSession();
  const snapshot = useServers(session.servers);
  const [target, setTarget] = useState(session.localServer ? "" : (snapshot.servers[0]?.saved.id ?? ""));
  const [adding, setAdding] = useState<{ server?: ServerState }>();
  const selected = snapshot.servers.find((s) => s.saved.id === target);
  const available = target ? !!selected?.signIn : session.localServer;
  return (
    <div className="sessions-page monitor-page">
      <div className="page-head">
        <h2>
          <Network size={20} /> Cluster
        </h2>
      </div>
      <p className="page-sub">
        Connect to a cluster's client address to inspect its nodes and active work. Monitoring requires an unrestricted
        administrator on that server.
      </p>
      <div className="monitor-controls">
        <label>
          Server{" "}
          <select aria-label="Cluster server" value={target} onChange={(e) => setTarget(e.target.value)}>
            {!session.localServer && !snapshot.servers.length && <option value="">No servers added</option>}
            {session.localServer && <option value="">This server</option>}
            {snapshot.servers.map((s) => (
              <option key={s.saved.id} value={s.saved.id}>
                {serverLabel(s)}
                {s.signIn ? "" : " · not signed in"}
              </option>
            ))}
          </select>
        </label>
        {session.contract.remote_servers && (
          <button type="button" className="btn btn-secondary" onClick={() => setAdding({})}>
            Connect to a cluster
          </button>
        )}
        {selected && !selected.signIn && (
          <button type="button" className="btn btn-primary" onClick={() => setAdding({ server: selected })}>
            Sign in to this server
          </button>
        )}
      </div>
      {available ? (
        <ClusterObserver key={`${target}:${selected?.signIn?.token ?? session.auth.token}`} server={target} />
      ) : (
        <p role="status">
          Add a server or sign in to view its cluster. Use the client port, not the node-to-node cluster port.
        </p>
      )}
      {adding && (
        <AddServerDialog
          {...adding}
          onClose={() => setAdding(undefined)}
          onConnected={(id) => {
            setTarget(id);
            setAdding(undefined);
          }}
        />
      )}
    </div>
  );
}

type LiveQuery = {
  node_name: string;
  node_error: string | null;
  query_id?: string;
  session_id?: string;
  user_name?: string;
  status?: string;
  sql_text?: string;
  distribution?: string | null;
};

/** Own observer session, closed on navigation or target change; never uses an editor's transaction. */
function ClusterObserver({ server }: { server: string }) {
  const session = useSession();
  const [info, setInfo] = useState<MonitorInfo>();
  const [members, setMembers] = useState<ClusterMember[]>([]);
  const [queries, setQueries] = useState<LiveQuery[]>([]);
  const [error, setError] = useState<string>();
  const [updated, setUpdated] = useState<number>();
  const [refresh, setRefresh] = useState(0);
  const [hideNotAlive, setHideNotAlive] = useState(true);
  // This server's --local-cluster processes (null: it runs none, or this is a remote server).
  const [localNodes, setLocalNodes] = useState<LocalClusterNode[] | null>(null);
  const live = useRef<Connection | undefined>(undefined);
  useEffect(() => {
    const controller = new AbortController();
    let connection: Connection | undefined;
    let timer: ReturnType<typeof setTimeout> | undefined;
    // The poll in flight, so the cleanup closes the session only once its statements are done:
    // closing under a running statement cuts its response off (the browser logs it as an error).
    let inFlight: Promise<void> = Promise.resolve();
    const poll = () => {
      inFlight = pollOnce();
    };
    const pollOnce = async () => {
      try {
        if (!connection) {
          if (!server && (!session.isAdmin || session.identity.fullAdmin === false)) {
            throw new Error("Only unrestricted administrators can monitor a cluster");
          }
          connection = await session.openConnection({
            server,
            signal: controller.signal,
            queryTag: { client: "hardcharger-ui", internal: true, page: "cluster" },
          });
          if (controller.signal.aborted) {
            const opened = connection;
            connection = undefined;
            await opened.close();
            return;
          }
          const permission = await connection.query("SELECT HARDCHARGER_IS_FULL_ADMIN() AS full_admin");
          if (permission.get(0)?.toJSON()["full_admin"] !== true) {
            await connection.close();
            connection = undefined;
            throw new Error("Only unrestricted administrators can monitor a cluster");
          }
          await connection.execute("SET hardcharger.bypass_queue = true");
          await connection.execute("SET hardcharger.capture_query_profile = 'off'");
          live.current = connection;
        }
        const table = await connection.query("SELECT * FROM hardcharger_monitor_info()");
        const next = table.get(0)?.toJSON() as unknown as MonitorInfo;
        if (controller.signal.aborted) return;
        setInfo(next);
        if (next.cluster_node) {
          const nodes = await connection.query(
            "SELECT * FROM hardcharger_cluster_members() ORDER BY this_node DESC, node_name",
          );
          if (controller.signal.aborted) return;
          setMembers([...nodes].map((r) => (r as unknown as { toJSON: () => ClusterMember }).toJSON()));
          const work = await connection.query("SELECT * FROM hardcharger_cluster_live_queries()");
          if (controller.signal.aborted) return;
          setQueries(
            [...work]
              .map((r) => (r as unknown as { toJSON: () => LiveQuery }).toJSON())
              .filter((q) => q.node_error || ["queued", "executing", "fetching"].includes(q.status ?? "")),
          );
        }
        if (next.cluster_node && !server) {
          // Only a server started with --local-cluster has its processes to show (an older
          // server has neither the setting nor the function: no row, nothing asked).
          const setting = await connection.query(
            "SELECT value FROM hardcharger_settings() WHERE name = 'hardcharger.local_cluster'",
          );
          const nodes = Number(setting.get(0)?.toJSON()["value"] ?? 0);
          const local = nodes > 0 ? await connection.query("SELECT * FROM hardcharger_local_cluster()") : undefined;
          if (controller.signal.aborted) return;
          setLocalNodes(
            local ? [...local].map((r) => (r as unknown as { toJSON: () => LocalClusterNode }).toJSON()) : null,
          );
        }
        setError(undefined);
        setUpdated(Date.now());
      } catch (err) {
        if (!controller.signal.aborted) setError(errorMessage(err));
      } finally {
        if (!controller.signal.aborted) timer = setTimeout(poll, 5000);
      }
    };
    poll();
    return () => {
      controller.abort();
      clearTimeout(timer);
      live.current = undefined;
      void inFlight.finally(() => connection?.close().catch(() => {}));
    };
  }, [session, server, refresh]);
  return (
    <>
      <div className="page-head">
        <p>
          {info?.cluster_node ? (
            <>
              Connected node: <strong>{info.cluster_node}</strong>
            </>
          ) : (
            "Cluster membership"
          )}
          {updated && <> · Updated {new Date(updated).toLocaleTimeString()}</>}
        </p>
        <button type="button" className="btn btn-ghost" onClick={() => setRefresh((n) => n + 1)}>
          <RefreshCw size={15} /> Refresh cluster
        </button>
      </div>
      {error && (
        <p className="error-notice" role="alert">
          Cannot refresh this server's cluster: {error}. Check the connection and administrator privileges. Any
          displayed data is from the last successful refresh.
        </p>
      )}
      {!info && !error && <p role="status">Loading cluster…</p>}
      {info && !info.cluster_node && (
        <p role="status">
          This server is running independently. To join it to a cluster, configure its cluster port, identity, shared
          key and peers, then restart. In the desktop app, use Settings → Join a cluster.
        </p>
      )}
      {info?.cluster_node && (
        <>
          <label className="cluster-visibility">
            <input type="checkbox" checked={hideNotAlive} onChange={(event) => setHideNotAlive(event.target.checked)} />{" "}
            Hide not-alive nodes
          </label>
          <ClusterNodes clusterId={info.cluster_id ?? ""} members={members} hideNotAlive={hideNotAlive} />
          {localNodes && (
            <LocalClusterPanel
              nodes={localNodes}
              run={async (sql) => {
                if (!live.current) throw new Error("Not connected");
                const rows = await live.current.query(sql);
                return [...rows].map((r) => (r as unknown as { toJSON: () => Record<string, unknown> }).toJSON());
              }}
              onChanged={() => setRefresh((n) => n + 1)}
            />
          )}
          <h3>Active work across the cluster</h3>
          <p className="muted">
            Live statements from reachable nodes, refreshed every five seconds. Monitoring requests are included. Node
            errors are shown below. Use SQL Monitor on a node for its query history and fragment details.
          </p>
          <div className="monitor-table-wrap">
            <table className="data-table" aria-label="Cluster active work">
              <thead>
                <tr>
                  <th>Node</th>
                  <th>Session</th>
                  <th>State</th>
                  <th>Statement or error</th>
                </tr>
              </thead>
              <tbody>
                {queries.length === 0 && (
                  <tr>
                    <td colSpan={4}>No active statements.</td>
                  </tr>
                )}
                {queries.map((q, i) => (
                  <tr key={`${q.node_name}:${i}`}>
                    <td>{q.node_name}</td>
                    <td>{q.session_id ?? "—"}</td>
                    <td>{q.node_error ? "unreachable" : (q.status ?? "—")}</td>
                    <td>
                      {q.node_error ?? q.sql_text ?? "No active statements"}
                      {(() => {
                        const distribution = parseDistribution(q.distribution ?? null);
                        return distribution ? (
                          <details>
                            <summary>Distributed fragments</summary>
                            <DistributionDetails distribution={distribution} />
                          </details>
                        ) : null;
                      })()}
                    </td>
                  </tr>
                ))}
              </tbody>
            </table>
          </div>
        </>
      )}
    </>
  );
}
