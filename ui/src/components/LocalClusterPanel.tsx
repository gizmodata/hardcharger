import { Database, Play, Square, Zap } from "lucide-react";
import { useState } from "react";

/** A row of hardcharger_local_cluster(): a node of the server's --local-cluster. */
export type LocalClusterNode = {
  node_name: string;
  role: "coordinator" | "worker";
  state: "running" | "stopping" | "stopped" | "exited";
  pid: number | bigint | null;
  restarts: number | bigint;
  exit_code: number | bigint | null;
};

export const localClusterNote =
  "A local cluster checks that distributed queries work; all nodes share this machine, so it is not a speed test.";

/** The local cluster's own controls (stop, kill or start a worker; write the TPC-H sample), shown on the
 * Cluster page of a server started with --local-cluster. `run` executes one statement and returns its rows. */
export function LocalClusterPanel({
  nodes,
  run,
  onChanged,
}: {
  nodes: LocalClusterNode[];
  run: (sql: string) => Promise<Record<string, unknown>[]>;
  onChanged: () => void;
}) {
  const [busy, setBusy] = useState<string>();
  const [message, setMessage] = useState<string>();
  const [error, setError] = useState<string>();
  const [scale, setScale] = useState("1");
  const act = async (label: string, sql: string, done: (rows: Record<string, unknown>[]) => string) => {
    setBusy(label);
    setError(undefined);
    setMessage(undefined);
    try {
      setMessage(done(await run(sql)));
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      setBusy(undefined);
      onChanged();
    }
  };
  const quote = (text: string) => `'${text.replace(/'/g, "''")}'`;
  return (
    <section className="local-cluster" aria-label="Local cluster">
      <h3>Local cluster</h3>
      <p className="muted">{localClusterNote}</p>
      <table className="data-table" aria-label="Local cluster processes">
        <thead>
          <tr>
            <th>Node</th>
            <th>Role</th>
            <th>Process</th>
            <th>Restarts</th>
            <th>Actions</th>
          </tr>
        </thead>
        <tbody>
          {nodes.map((n) => (
            <tr key={n.node_name}>
              <td>{n.node_name}</td>
              <td>{n.role === "coordinator" ? "this server" : "worker"}</td>
              <td>
                {n.state}
                {n.pid != null && n.state === "running" ? ` · PID ${String(n.pid)}` : ""}
                {n.state === "exited" && n.exit_code != null ? ` · exit code ${String(n.exit_code)}` : ""}
              </td>
              <td>{String(n.restarts)}</td>
              <td>
                {n.role === "worker" &&
                  (n.state === "running" ? (
                    <>
                      <button
                        type="button"
                        className="btn btn-secondary"
                        disabled={!!busy}
                        title="The worker stops at once and leaves the cluster"
                        onClick={() =>
                          void act(
                            `stop:${n.node_name}`,
                            `SELECT * FROM hardcharger_local_cluster_stop(${quote(n.node_name)})`,
                            () =>
                              `${n.node_name} stopped. The other nodes stop counting on it within a few heartbeats.`,
                          )
                        }
                      >
                        <Square size={14} /> Stop worker
                      </button>{" "}
                      <button
                        type="button"
                        className="btn btn-ghost"
                        disabled={!!busy}
                        title="Kill the worker's process, as a crash would"
                        onClick={() =>
                          void act(
                            `kill:${n.node_name}`,
                            `SELECT * FROM hardcharger_local_cluster_stop(${quote(n.node_name)}, 'kill')`,
                            () =>
                              `${n.node_name} killed. The other nodes give it up after cluster_node_timeout_seconds.`,
                          )
                        }
                      >
                        <Zap size={14} /> Kill
                      </button>
                    </>
                  ) : n.state !== "stopping" ? (
                    <button
                      type="button"
                      className="btn btn-primary"
                      disabled={!!busy}
                      onClick={() =>
                        void act(
                          `start:${n.node_name}`,
                          `SELECT * FROM hardcharger_local_cluster_start(${quote(n.node_name)})`,
                          () => `${n.node_name} started; it rejoins within a few seconds.`,
                        )
                      }
                    >
                      <Play size={14} /> Start worker
                    </button>
                  ) : null)}
              </td>
            </tr>
          ))}
        </tbody>
      </table>
      <div className="monitor-controls">
        <label>
          TPC-H scale{" "}
          <select
            aria-label="TPC-H scale factor"
            value={scale}
            onChange={(e) => setScale(e.target.value)}
            disabled={!!busy}
          >
            <option value="0.1">SF 0.1 (100 MB)</option>
            <option value="1">SF 1 (1 GB)</option>
            <option value="10">SF 10 (10 GB)</option>
          </select>
        </label>
        <button
          type="button"
          className="btn btn-secondary"
          disabled={!!busy}
          onClick={() =>
            void act("sample", `SELECT * FROM hardcharger_local_cluster_sample(${quote(scale)})`, (rows) => {
              const first = rows[0]?.["catalog"];
              const catalog = typeof first === "string" ? first : "";
              return `TPC-H is in ${catalog} on every node (${rows.length} tables, read-only). Try: USE ${catalog}; then a TPC-H query.`;
            })
          }
        >
          <Database size={14} /> {busy === "sample" ? "Creating TPC-H sample…" : "Create TPC-H sample"}
        </button>
      </div>
      {message && <p role="status">{message}</p>}
      {error && (
        <p className="error-notice" role="alert">
          {error}
        </p>
      )}
    </section>
  );
}
