/** Cluster setup writes the same server options as YAML and the advanced form. */
export const clusterFields = [
  ["cluster_id", "Cluster UUID", "The existing cluster's UUID; use the same value on every node."],
  ["cluster_node_name", "Node name", "A unique name matching this node's certificate identity."],
  ["cluster_port", "Cluster port", "A separate listener for other nodes, distinct from the client port."],
  ["cluster_advertise_url", "Node address", "The HTTPS URL other nodes use to reach this cluster port."],
  ["cluster_peers", "Peer addresses", "One existing node's cluster URL per line. Each peer must also discover this node; update its peers or use the shared PostgreSQL access-control store."],
  ["cluster_ca_cert", "Cluster CA certificate", "Path to the existing cluster's CA PEM file."],
  ["cluster_cert", "Node certificate", "Path to this node's PEM certificate, issued by that cluster CA."],
  ["cluster_key", "Node private key", "Path to this node's private key PEM file."],
  ["secret_key", "Shared cluster key", "The existing cluster's secret_key. Saved in the OS credential store; omitted from YAML exports."],
] as const;
export const guidedClusterKeys = new Set<string>([...clusterFields.map(([key]) => key), "cluster_enabled", "cluster_role", "cluster_distribution", "cluster_identity_source", "cluster_insecure_peers", "local_cluster"]);
/** Node counts the desktop offers for a local cluster (the server takes 2 to 8). */
export const localClusterChoices = [2, 3, 4] as const;
export const localClusterNote = "A local cluster checks that distributed queries work; all nodes share this machine, so it is not a speed test.";

/** The local cluster's node count (0: off): `local_cluster` in the server options. */
export function localClusterNodes(saved: Record<string, unknown>): number {
  const n = Number(saved.local_cluster ?? 0);
  return Number.isInteger(n) && n >= 2 ? n : 0;
}
const storedSecret = "__HARDCHARGER_STORED_SECRET__";

export function clusterJoining(saved: Record<string, unknown>): boolean {
  return localClusterNodes(saved) === 0 && saved.cluster_enabled !== false && Number(saved.cluster_port ?? 0) > 0;
}

export function clusterOptions(data: Record<string, string>, saved: Record<string, unknown>, clientPort: number, network: boolean): Record<string, unknown> {
  const joining = data["cluster-mode"] === "join";
  const out: Record<string, unknown> = Object.fromEntries(Object.entries(saved).filter(([key]) => guidedClusterKeys.has(key)));
  out.cluster_enabled = joining;
  delete out.local_cluster;
  // A local cluster: this server starts its own workers (local_cluster), and a saved Join setup stays dormant.
  if (data["cluster-mode"] === "local") {
    const nodes = Number(data["local-cluster-nodes"] ?? 3);
    if (!(localClusterChoices as readonly number[]).includes(nodes)) throw new Error("Cluster setup: choose 2, 3 or 4 nodes for the local cluster.");
    out.local_cluster = nodes;
  }
  for (const [key] of clusterFields) {
    const text = data[`option:${key}`];
    if (text === undefined) continue;
    const value = key === "secret_key" ? text : text.trim();
    if (value === "") delete out[key];
    else out[key] = value;
  }
  if (!out.secret_key && saved.secret_key === storedSecret) out.secret_key = storedSecret;
  if (out.cluster_port !== undefined) {
    const port = Number(out.cluster_port);
    if (!Number.isSafeInteger(port)) throw new Error("Cluster setup: the cluster port must be an integer.");
    out.cluster_port = port;
  }
  if (typeof out.cluster_peers === "string") out.cluster_peers = out.cluster_peers.split(/\r?\n/).map(s => s.trim()).filter(Boolean);
  for (const key of ["cluster_role", "cluster_distribution", "cluster_identity_source", "cluster_insecure_peers"]) {
    const value = data[`option:${key}`];
    if (value !== undefined) out[key] = key === "cluster_insecure_peers" ? value === "true" : value;
  }
  // Hidden fields still hold the draft. Save them, but defer join-only validation
  // until membership is enabled. The key's placeholder keeps the OS-store value.
  if (!joining) return out;
  if (!network) throw new Error("Cluster setup: enable Network access so the other nodes can reach this computer.");
  if (!/^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i.test(String(out.cluster_id))) throw new Error("Cluster setup: enter the existing cluster's UUID.");
  if (!out.cluster_node_name || /[\/\s]/.test(String(out.cluster_node_name))) throw new Error("Cluster setup: enter a node name without spaces or slashes.");
  const port = Number(out.cluster_port);
  if (!Number.isInteger(port) || port < 1 || port > 65535 || port === clientPort) throw new Error("Cluster setup: choose a cluster port from 1 to 65535, different from the client port.");
  out.cluster_port = port;
  const insecure = out.cluster_insecure_peers === true;
  out.cluster_insecure_peers = insecure;
  const scheme = insecure ? "http:" : "https:";
  const checkUrl = (text: string) => {
    try {
      const url = new URL(text);
      if (url.protocol !== scheme || !url.hostname || url.username || url.password || url.search || url.hash) throw new Error();
    } catch { throw new Error(`Cluster setup: node and peer addresses must be ${scheme}// URLs without credentials, queries or fragments.`); }
  };
  checkUrl(String(out.cluster_advertise_url));
  out.cluster_peers ??= [];
  for (const peer of out.cluster_peers as string[]) checkUrl(peer);
  const store = String(saved.rbac_store_uri ?? "");
  if (!(out.cluster_peers as string[]).length && (!store || store.startsWith("duckdb:"))) throw new Error("Cluster setup: enter peer addresses, or configure the shared PostgreSQL access-control store in Server options.");
  if (!out.secret_key) throw new Error("Cluster setup: supply the shared cluster key.");
  if (!insecure) for (const key of ["cluster_ca_cert", "cluster_cert", "cluster_key"]) {
    if (!out[key]) throw new Error("Cluster setup: supply the cluster CA, node certificate and node private-key paths.");
  }
  else for (const key of ["cluster_ca_cert", "cluster_cert", "cluster_key"]) delete out[key];
  for (const [key, choices, fallback] of [
    ["cluster_role", ["both", "coordinator", "worker"], "both"],
    ["cluster_distribution", ["auto", "off", "force"], "auto"],
    ["cluster_identity_source", ["san_uri", "subject_cn"], "san_uri"],
  ] as const) {
    const value = String(out[key] ?? fallback);
    if (!(choices as readonly string[]).includes(value)) throw new Error(`Cluster setup: invalid ${key}.`);
    out[key] = value;
  }
  return out;
}

export function clusterSetup(saved: Record<string, unknown>, disabled: boolean): string {
  const esc = (value: unknown) => String(value ?? "").replace(/[&<>"']/g, c => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" })[c]!);
  const off = disabled ? "disabled" : "";
  const joining = clusterJoining(saved);
  const local = localClusterNodes(saved);
  const select = (key: string, label: string, choices: string[], fallback: string) => `<label class="field"><span>${label}</span><select name="option:${key}" aria-label="${label}" ${off}>${choices.map(v => `<option value="${v}" ${String(saved[key] ?? fallback) === v ? "selected" : ""}>${v}</option>`).join("")}</select></label>`;
  return `<section class="network-settings" aria-label="Cluster setup"><h3>Join a cluster</h3>
    <p class="muted">To query an existing cluster without running a node here, add its client address under Remote servers and open the workspace's Cluster page.</p>
    <label class="field"><span>Local server membership</span><select id="cluster-mode" name="cluster-mode" ${off}><option value="standalone" ${!joining && !local ? "selected" : ""}>Standalone server</option><option value="local" ${local ? "selected" : ""}>Local cluster on this computer (testing)</option><option value="join" ${joining ? "selected" : ""}>Join an existing cluster</option></select></label>
    <div id="local-cluster-fields" ${!local ? "hidden" : ""}>
      <label class="field"><span>Local cluster nodes</span><select name="local-cluster-nodes" aria-label="Local cluster nodes" ${off}>${localClusterChoices.map(n => `<option value="${n}" ${(local || 3) === n ? "selected" : ""}>${n} nodes</option>`).join("")}</select><small>This server plus worker processes on 127.0.0.1 (one fewer than the nodes), with a throwaway cluster certificate authority. Open Cluster in the SQL workspace to stop or start a worker and to create a TPC-H sample.</small></label>
      <p class="muted">${localClusterNote}</p>
    </div>
    <div id="cluster-setup-fields" ${!joining ? "hidden" : ""}>
      <ol><li>Enable Network access above. Other nodes must reach this computer's cluster port.</li><li>Get the cluster UUID, shared key and a certificate for this node from your cluster administrator.</li><li>Enter the node and peer addresses below, save settings, then start the server. Open Cluster in the SQL workspace to verify membership.</li></ol>
      <p class="muted">The cluster certificate is separate from the client-facing TLS certificate. All nodes need access to the same data. This computer must stay awake while it participates.</p>
      <div class="network-grid">${clusterFields.map(([key, label, help]) => {
        const savedValue = saved[key];
        const value = savedValue === storedSecret ? "" : Array.isArray(savedValue) ? savedValue.join("\n") : savedValue ?? (key === "cluster_port" ? "31338" : "");
        return `<label class="field"><span>${label}</span>${key === "cluster_peers" ? `<textarea name="option:${key}" aria-label="${label}" rows="3" ${off}>${esc(value)}</textarea>` : `<input name="option:${key}" aria-label="${label}" type="${key === "secret_key" ? "password" : key === "cluster_port" ? "number" : "text"}" value="${esc(value)}" placeholder="${savedValue === storedSecret ? "Saved — leave blank to keep" : ""}" autocomplete="off" ${off}>`}<small>${help}</small></label>`;
      }).join("")}
      ${select("cluster_role", "Node role", ["both", "coordinator", "worker"], "both")}
      ${select("cluster_distribution", "Distribution policy", ["auto", "off", "force"], "auto")}
      ${select("cluster_identity_source", "Certificate identity", ["san_uri", "subject_cn"], "san_uri")}
      <label class="field"><span>Node transport</span><select name="option:cluster_insecure_peers" ${off}><option value="false" ${!saved.cluster_insecure_peers ? "selected" : ""}>Mutual TLS</option><option value="true" ${saved.cluster_insecure_peers ? "selected" : ""}>Development only: plaintext peers</option></select><small>Plaintext peers have no certificate authentication or encryption; the shared key is their only trust.</small></label></div>
    </div><p class="muted">Saving takes effect at the next start. Standalone disables cluster participation and keeps these settings and the saved key. Select Join an existing cluster to use them again. Other nodes are unchanged.</p></section>`;
}
