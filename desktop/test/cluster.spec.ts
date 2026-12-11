import { test, expect } from "@playwright/test";
import { clusterFields, clusterOptions, clusterJoining, guidedClusterKeys } from "../src/cluster";

const values = {
  "cluster-mode": "join", "option:cluster_id": "5f4a3a1e-7f0e-4c9f-9a7e-2f0c7a5a1d11",
  "option:cluster_node_name": "desktop-a", "option:cluster_port": "31338",
  "option:cluster_advertise_url": "https://desktop.example:31338", "option:cluster_peers": "https://peer.example:31338",
  "option:cluster_ca_cert": "/cluster/ca.pem", "option:cluster_cert": "/cluster/node.pem", "option:cluster_key": "/cluster/node.key",
  "option:secret_key": "synthetic-cluster-test-key",
};

test("cluster setup validates identity, transport and ports and preserves a saved key", () => {
  const options = clusterOptions(values, {}, 31337, true);
  expect(options).toMatchObject({ cluster_port: 31338, cluster_role: "both", cluster_insecure_peers: false, cluster_peers: ["https://peer.example:31338"] });
  for (const change of [
    { "option:cluster_id": "wrong" }, { "option:cluster_node_name": "bad name" }, { "option:cluster_port": "31337" },
    { "option:cluster_advertise_url": "http://desktop.example:31338" }, { "option:cluster_peers": "https://user:pass@peer.example:31338" },
    { "option:secret_key": "" }, { "option:cluster_ca_cert": "" }, { "option:cluster_role": "invalid" }, { "option:cluster_peers": "" },
  ]) expect(() => clusterOptions({ ...values, ...change }, {}, 31337, true)).toThrow(/Cluster setup/);
  expect(() => clusterOptions(values, {}, 31337, false)).toThrow(/Network access/);
  expect(clusterOptions({ ...values, "option:secret_key": " key with spaces " }, {}, 31337, true).secret_key).toBe(" key with spaces ");
  expect(clusterOptions({ ...values, "option:cluster_peers": "" }, { rbac_store_uri: "user=test host=localhost dbname=test" }, 31337, true).cluster_peers).toEqual([]);
  const saved = { secret_key: "__HARDCHARGER_STORED_SECRET__", cluster_id: values["option:cluster_id"] };
  expect(clusterOptions({ ...values, "option:secret_key": "" }, saved, 31337, true).secret_key).toBe(saved.secret_key);
  expect(clusterOptions({ "cluster-mode": "standalone" }, saved, 31337, false)).toEqual({ ...saved, cluster_enabled: false });
  const dormant = clusterOptions({ ...values, "cluster-mode": "standalone" }, options, 31337, false);
  expect(dormant).toEqual({ ...options, cluster_enabled: false });
  expect(clusterJoining(dormant)).toBe(false);
  expect(clusterJoining({ cluster_port: 31338 })).toBe(true); // legacy configs
  expect(clusterOptions({ "cluster-mode": "join" }, dormant, 31337, true)).toEqual(options);
});

test("the desktop guides membership, saves typed server options, and restores them", async ({ page }) => {
  await page.addInitScript(({ fields, keys }) => {
    const types: Record<string, string> = { cluster_port: "integer", cluster_peers: "list", cluster_insecure_peers: "boolean", cluster_enabled: "boolean", cluster_stage_memory_bytes: "integer" };
    const status = { running: false, port: 31337, endpoint: "http://127.0.0.1:31337", version: "Hardcharger 2.8.0", error: null,
      settings: { port: 31337, start_on_open: false, server_options: { cluster_client_url: "https://desktop.example:31337/chargewire", cluster_stage_memory_bytes: 1048576 } as Record<string, unknown>, network: { enabled: true, listen_address: "0.0.0.0", server_name: "desktop.example", tls: false, tls_cert: "", tls_key: "", username: "admin", password: "__HARDCHARGER_STORED_SECRET__" } } };
    const persisted = sessionStorage.getItem("cluster-test-settings");
    if (persisted) status.settings = JSON.parse(persisted);
    Object.assign(window, { isTauri: true, clusterSaved: [] as unknown[], __TAURI_INTERNALS__: {
      transformCallback: () => 1,
      invoke: async (command: string, args: { settings?: typeof status.settings }) => {
        if (command === "server_options") return keys.map(name => ({ name, yaml_key: name, group: "Cluster", description: fields.find(f => f[0] === name)?.[2] ?? name, type: types[name] ?? "string", default: "", managed: false, secret: name === "secret_key" }));
        if (command === "server_status") return status;
        if (command === "save_settings") {
          (window as unknown as { clusterSaved: unknown[] }).clusterSaved.push(args.settings);
          status.settings = args.settings!;
          status.settings.server_options.secret_key = "__HARDCHARGER_STORED_SECRET__";
          sessionStorage.setItem("cluster-test-settings", JSON.stringify(status.settings));
          return { ...status, settingsPending: false, pendingNetwork: null };
        }
        return false;
      },
    } });
  }, { fields: clusterFields, keys: [...guidedClusterKeys, "cluster_client_url", "cluster_stage_memory_bytes"] });
  await page.goto("/");
  await page.getByRole("button", { name: "Settings", exact: true }).click();
  await page.getByLabel("Local server membership").selectOption("join");
  await page.getByRole("button", { name: "Save settings", exact: true }).click();
  await expect(page.locator("#error")).toContainText("cluster's UUID");
  for (const [key, value] of Object.entries(values)) {
    if (key !== "cluster-mode") await page.locator(`[name="${key}"]`).fill(value);
  }
  await page.getByRole("button", { name: "Save settings", exact: true }).click();
  await expect(page.getByText("Settings saved", { exact: false })).toBeVisible();
  await expect(page.getByLabel("Local server membership")).toHaveValue("join");
  await expect(page.getByLabel("Shared cluster key")).toHaveValue("");
  const saved = await page.evaluate(() => (window as unknown as { clusterSaved: { server_options: Record<string, unknown> }[] }).clusterSaved.at(-1));
  expect(saved?.server_options).toMatchObject({ cluster_port: 31338, cluster_peers: ["https://peer.example:31338"], cluster_role: "both" });
  expect(saved?.server_options).toMatchObject({ cluster_client_url: "https://desktop.example:31337/chargewire", cluster_stage_memory_bytes: 1048576 });
  // Documentation capture of the actual form with synthetic settings (no live secrets).
  const setup = page.getByRole("region", { name: "Cluster setup", exact: true });
  // Keep the sticky toolbar above the cropped form instead of overlaying its fields.
  const style = ".save-settings-bar { position: static !important; }";
  await setup.screenshot({ path: "artifacts/cluster-setup-light.png", style });
  await page.getByRole("button", { name: "Change color theme" }).click();
  await setup.screenshot({ path: "artifacts/cluster-setup-dark.png", style });
  await page.getByRole("button", { name: "Change color theme" }).click();
  await page.getByLabel("Local server membership").selectOption("standalone");
  await page.getByRole("button", { name: "Save settings", exact: true }).click();
  const standalone = await page.evaluate(() => (window as unknown as { clusterSaved: { server_options: Record<string, unknown> }[] }).clusterSaved.at(-1));
  expect(standalone?.server_options).toEqual({ ...saved?.server_options, cluster_enabled: false });
  expect(standalone?.server_options.secret_key).toBe("__HARDCHARGER_STORED_SECRET__");
  // Persisted mode and fields survive a full UI reload, not just hiding/showing inputs.
  await page.reload();
  await page.getByRole("button", { name: "Settings", exact: true }).click();
  await expect(page.getByLabel("Local server membership")).toHaveValue("standalone");
  await page.getByLabel("Local server membership").selectOption("join");
  await expect(page.getByLabel("Node name", { exact: true })).toHaveValue("desktop-a");
  await expect(page.getByLabel("Node certificate", { exact: true })).toHaveValue("/cluster/node.pem");
  await expect(page.getByLabel("Peer addresses", { exact: true })).toHaveValue("https://peer.example:31338");
  await page.getByRole("button", { name: "Save settings", exact: true }).click();
  const rejoined = await page.evaluate(() => (window as unknown as { clusterSaved: { server_options: Record<string, unknown> }[] }).clusterSaved.at(-1));
  expect(rejoined?.server_options).toEqual({ ...saved?.server_options, cluster_enabled: true });
});
