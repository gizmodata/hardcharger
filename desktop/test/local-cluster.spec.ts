import { test, expect } from "@playwright/test";
import { clusterFields, clusterOptions, clusterJoining, guidedClusterKeys, localClusterNodes } from "../src/cluster";

test("a local cluster saves its node count and leaves a saved Join setup dormant", () => {
  const joined = { cluster_enabled: true, cluster_port: 31338, cluster_id: "5f4a3a1e-7f0e-4c9f-9a7e-2f0c7a5a1d11" };
  const local = clusterOptions({ "cluster-mode": "local", "local-cluster-nodes": "3" }, joined, 31337, false);
  expect(local).toEqual({ ...joined, cluster_enabled: false, local_cluster: 3 });
  expect(localClusterNodes(local)).toBe(3);
  expect(clusterJoining(local)).toBe(false);
  // Network access is not needed: every node listens on 127.0.0.1.
  expect(() => clusterOptions({ "cluster-mode": "local", "local-cluster-nodes": "9" }, {}, 31337, false)).toThrow(/2, 3 or 4 nodes/);
  // Standalone and Join turn it off.
  expect(clusterOptions({ "cluster-mode": "standalone" }, local, 31337, false)).toEqual({ ...joined, cluster_enabled: false });
  expect(localClusterNodes({ local_cluster: 0 })).toBe(0);
});

test("the desktop starts a local cluster and says what it is for", async ({ page }) => {
  await page.addInitScript(({ fields, keys }) => {
    const types: Record<string, string> = { cluster_port: "integer", local_cluster: "integer", cluster_peers: "list", cluster_insecure_peers: "boolean", cluster_enabled: "boolean" };
    const status = { running: false, pid: 4242, uptimeSeconds: 61, databaseBytes: 1 << 20, database: "/Users/example/Library/Application Support/com.gizmodata.hardcharger.desktop/Hardcharger.duckdb",
      port: 31337, endpoint: "http://127.0.0.1:31337", version: "Hardcharger 2.15.0", error: null,
      settings: { port: 31337, start_on_open: false, server_options: {} as Record<string, unknown>, network: { enabled: false, listen_address: "127.0.0.1", server_name: "", tls: false, tls_cert: "", tls_key: "", username: "hardcharger", password: "" } } };
    const persisted = sessionStorage.getItem("local-cluster-test-settings");
    if (persisted) status.settings = JSON.parse(persisted);
    if (sessionStorage.getItem("local-cluster-test-running")) status.running = true;
    Object.assign(window, { isTauri: true, clusterSaved: [] as unknown[], __TAURI_INTERNALS__: {
      transformCallback: () => 1,
      invoke: async (command: string, args: { settings?: typeof status.settings }) => {
        if (command === "server_options") return keys.map(name => ({ name, yaml_key: name, group: "Cluster", description: fields.find(f => f[0] === name)?.[2] ?? name, type: types[name] ?? "string", default: name === "local_cluster" ? 0 : "", managed: false, secret: name === "secret_key" }));
        if (command === "server_status") return status;
        if (command === "save_settings") {
          (window as unknown as { clusterSaved: unknown[] }).clusterSaved.push(args.settings);
          status.settings = args.settings!;
          sessionStorage.setItem("local-cluster-test-settings", JSON.stringify(status.settings));
          return { ...status, settingsPending: false, pendingNetwork: null };
        }
        return false;
      },
    } });
  }, { fields: clusterFields, keys: [...guidedClusterKeys] });
  await page.goto("/");
  await page.getByRole("button", { name: "Settings", exact: true }).click();
  const membership = page.getByLabel("Local server membership");
  await membership.selectOption("local");
  await expect(page.getByLabel("Local cluster nodes")).toBeVisible();
  await expect(page.getByLabel("Cluster UUID")).toBeHidden();
  await expect(page.getByRole("region", { name: "Cluster setup" })).toContainText("not a speed test");
  await page.getByLabel("Local cluster nodes").selectOption("3");
  await page.getByRole("button", { name: "Save settings", exact: true }).click();
  await expect(page.getByText("Settings saved", { exact: false })).toBeVisible();
  const saved = await page.evaluate(() => (window as unknown as { clusterSaved: { server_options: Record<string, unknown> }[] }).clusterSaved.at(-1));
  expect(saved?.server_options).toMatchObject({ local_cluster: 3, cluster_enabled: false });
  const setup = page.getByRole("region", { name: "Cluster setup", exact: true });
  await setup.screenshot({ path: "artifacts/local-cluster-setup.png", style: ".save-settings-bar { position: static !important; }" });
  // The dashboard, with the server running.
  await page.evaluate(() => sessionStorage.setItem("local-cluster-test-running", "1"));
  await page.reload();
  const card = page.getByRole("region", { name: "Local cluster" });
  await expect(card).toContainText("Local cluster · 3 nodes");
  await expect(card).toContainText("not a speed test");
  await expect(card.getByRole("button", { name: "Open SQL workspace" })).toBeVisible();
  await page.screenshot({ path: "artifacts/local-cluster-dashboard.png", fullPage: true });
  await page.getByRole("button", { name: "Settings", exact: true }).click();
  await expect(page.getByLabel("Local server membership")).toHaveValue("local");
});
