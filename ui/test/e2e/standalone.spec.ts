// The UI on its own (`hardcharger ui`): no sign-in page, no local server in the tree and no
// admin pages; a server added through its relay, signed in, queried.
import { type ChildProcess, spawn } from "node:child_process";
import { existsSync } from "node:fs";
import type { Page } from "@playwright/test";

import { cleanEnvironment, freePort, startOwnServer } from "./harness.ts";
import { activeTab, editorFocused, expect, gridRows, runDone, setSql, test } from "./fixtures.ts";

let ui: ChildProcess | undefined;
let url: string;
let log = "";

test.beforeAll(async ({}, testInfo) => {
  const state = JSON.parse(process.env["HARDCHARGER_UI_E2E_STATE"]!) as { clientBinary: string; caFile: string };
  if (!existsSync(state.clientBinary)) {
    throw new Error(
      `${state.clientBinary} is missing: HARDCHARGER_UI_TEST_CLIENT_BINARY must name the hardcharger client`,
    );
  }
  const port = await freePort();
  ui = spawn(state.clientBinary, ["ui", "--no-open", "--listen", `127.0.0.1:${port}`], {
    env: { ...cleanEnvironment(), SSL_CERT_FILE: state.caFile },
    stdio: ["ignore", "pipe", "pipe"],
  });
  ui.stdout?.on("data", (d: Buffer) => (log += d.toString()));
  ui.stderr?.on("data", (d: Buffer) => (log += d.toString()));
  url = `http://127.0.0.1:${port}`;
  const deadline = Date.now() + 30_000;
  for (;;) {
    try {
      const r = await fetch(`${url}/ui/v1/app`);
      if (r.ok) break;
    } catch {
      // not listening yet
    }
    if (ui.exitCode !== null) throw new Error(`hardcharger ui exited ${ui.exitCode}:\n${log}`);
    if (Date.now() > deadline) throw new Error(`hardcharger ui did not come up:\n${log}`);
    await new Promise((r) => setTimeout(r, 200));
  }
  testInfo.annotations.push({ type: "standalone-ui", description: url });
});

test.afterAll(async () => {
  if (ui && ui.exitCode === null) {
    ui.kill("SIGTERM");
    await new Promise((r) => ui!.once("exit", r));
  }
});

async function open(page: Page): Promise<void> {
  await page.goto(`${url}/ui/`);
  await expect(page.getByTestId("header-no-server")).toHaveText("No local server");
}

test("opens without a sign-in, hides what needs a local server, and says to add one", async ({ page }) => {
  await open(page);
  await expect(page.getByLabel("User name")).toHaveCount(0);
  await expect(page.getByRole("button", { name: "Sign out" })).toHaveCount(0);
  for (const name of ["Sessions", "SQL Monitor", "Server Configuration", "API"]) {
    await expect(page.getByRole("button", { name, exact: true })).toHaveCount(0);
  }
  await expect(page.getByTestId("explorer-no-servers")).toContainText("No servers yet");
  await expect(page.getByRole("tree", { name: "Servers" }).getByRole("treeitem", { name: "This server" })).toHaveCount(
    0,
  );
});

test("a server added through the relay is signed in through it, listed and queried", async ({ page, harness }) => {
  await open(page);
  await page.getByTestId("explorer-no-servers").getByRole("button", { name: "Add a Hardcharger server" }).click();
  const dialog = page.getByTestId("add-server-dialog");
  await dialog.getByLabel("Display name", { exact: true }).fill("Signed");
  // An https:// URL pasted into Host fills host, port and TLS.
  await dialog.getByLabel("Host", { exact: true }).fill(harness.remotes.signed.url);
  await expect(dialog.getByLabel("Port", { exact: true })).toHaveValue(new URL(harness.remotes.signed.url).port);
  await expect(dialog.getByLabel("Use TLS", { exact: true })).toBeChecked();
  await dialog.getByLabel("Username", { exact: true }).fill(harness.remotes.signed.admin.username);
  await dialog.getByLabel("Password", { exact: true }).fill(harness.remotes.signed.admin.password);
  await dialog.getByTestId("add-server-connect").click();
  await expect(dialog).toHaveCount(0);
  const item = page.getByRole("tree", { name: "Servers" }).getByRole("treeitem", { name: "Signed", exact: true });
  await expect(item).toHaveAttribute("data-connected", "true");
  await expect(item.locator(".tls-lock").first()).toHaveAttribute("data-tls", "verified");
  await expect(item.getByRole("treeitem", { name: "e2e", exact: true })).toBeVisible();
  // A tab opens on it (the only server), and runs there.
  await page.getByTestId("new-tab-on").click();
  await page.getByRole("menuitem", { name: "Signed", exact: true }).click();
  await editorFocused(page);
  await runDone(page, "SELECT count(*) AS n FROM remote");
  expect((await gridRows(page))[1]).toEqual(["3"]);
  // The relay session the UI holds is the one the relay issued (no sign-in of its own).
  const relaySession = await page.evaluate(() => sessionStorage.getItem("hardcharger-ui:relay-session:v1"));
  expect(relaySession).toMatch(/^p-[0-9a-f]+$/);
});

test("an existing tab switches connections while preserving SQL and protecting an open transaction", async ({
  page,
  harness,
}, testInfo) => {
  await open(page);
  for (const [name, remote] of [
    ["Sandbox", harness.remotes.plain],
    ["Analytics", harness.remotes.signed],
  ] as const) {
    await page.getByTestId("explorer-add-server").click();
    const dialog = page.getByTestId("add-server-dialog");
    await dialog.getByLabel("Display name", { exact: true }).fill(name);
    await dialog.getByLabel("Host", { exact: true }).fill(remote.url);
    await dialog.getByLabel("Username", { exact: true }).fill(remote.admin.username);
    await dialog.getByLabel("Password", { exact: true }).fill(remote.admin.password);
    await dialog.getByTestId("add-server-connect").click();
    await expect(dialog).toHaveCount(0);
  }
  const tab = activeTab(page);
  const id = await tab.getAttribute("data-tab-id");
  const connection = tab.getByLabel("Connection", { exact: true });
  await connection.selectOption({ label: "Sandbox" });
  await editorFocused(page);
  await runDone(
    page,
    "CREATE TEMP TABLE only_in_old_session AS SELECT 1; CREATE SCHEMA IF NOT EXISTS selector_schema; USE e2e.selector_schema;",
    "ControlOrMeta+Shift+Enter",
  );
  await expect(tab.getByLabel("Schema", { exact: true })).toHaveValue("selector_schema");
  await runDone(page, "BEGIN");
  await expect(connection).toBeDisabled();
  await runDone(page, "ROLLBACK");
  await expect(connection).toBeEnabled();
  await tab.getByLabel("Row limit", { exact: true }).selectOption("5000");
  const sql = "SELECT id, note\nFROM remote\nORDER BY id;";
  await setSql(page, sql);
  // A schema listing started on the old server must not overwrite the new connection's
  // defaults when its response arrives late.
  let releaseListing!: () => void;
  const heldListing = new Promise<void>((resolve) => {
    releaseListing = resolve;
  });
  let listingStarted!: () => void;
  const startedListing = new Promise<void>((resolve) => {
    listingStarted = resolve;
  });
  await page.route("**/metadata/db-schemas?*", async (route) => {
    if (new URL(route.request().url()).searchParams.get("catalog") === "_hardcharger_system") {
      listingStarted();
      await heldListing;
    }
    await route.continue();
  });
  await tab.getByLabel("Catalog", { exact: true }).selectOption("_hardcharger_system");
  await startedListing;
  await connection.selectOption({ label: "Analytics" });
  await editorFocused(page);
  await expect(tab).toHaveAttribute("data-tab-id", id!);
  await expect(tab.getByLabel("Catalog", { exact: true })).toHaveValue("e2e");
  await expect(tab.getByLabel("Schema", { exact: true })).toHaveValue("main");
  await expect(
    page.getByRole("tablist", { name: "Editor tabs" }).getByRole("tab", { selected: true }).locator(".tab-server"),
  ).toHaveText("Analytics");
  await expect(tab.getByLabel("Row limit", { exact: true })).toHaveValue("5000");
  await expect(tab.getByTestId("results-grid")).toHaveCount(0);
  await expect(tab.getByTestId("session-chip")).toHaveCount(0);
  await expect(tab.locator(".monaco-editor")).toContainText("ORDER BY id;");
  releaseListing();
  await page.waitForLoadState("networkidle");
  await expect(tab.getByLabel("Catalog", { exact: true })).toHaveValue("e2e");
  await expect(tab.getByLabel("Schema", { exact: true })).toHaveValue("main");
  // Execute the preserved SQL, without replacing the editor text.
  await tab.getByTestId("run-button").click();
  await expect.poll(async () => Number(await tab.getAttribute("data-runs"))).toBe(1);
  expect((await gridRows(page)).slice(1)).toEqual([
    ["0", "remote row 0"],
    ["1", "remote row 1"],
    ["2", "remote row 2"],
  ]);
  await expect(tab.getByLabel("Schema", { exact: true })).toHaveValue("main");
  if (process.env["HARDCHARGER_UI_SELECTOR_SCREENSHOT"]) {
    await page.screenshot({ path: process.env["HARDCHARGER_UI_SELECTOR_SCREENSHOT"], fullPage: true });
    await testInfo.attach("Connection selector", {
      path: process.env["HARDCHARGER_UI_SELECTOR_SCREENSHOT"],
      contentType: "image/png",
    });
  }
  await page.reload();
  await expect(activeTab(page).getByLabel("Connection", { exact: true }).locator("option:checked")).toHaveText(
    "Analytics",
  );
  await expect(activeTab(page).locator(".monaco-editor")).toContainText("ORDER BY id;");
});

test("Cluster monitors a remote node while there is no local server", async ({ page }) => {
  const port = await freePort();
  const node = await startOwnServer(
    [
      "--enable-instrumentation",
      "--cluster-id",
      "5f4a3a1e-7f0e-4c9f-9a7e-2f0c7a5a1d11",
      "--cluster-node-name",
      "remote-desktop-node",
      "--cluster-port",
      String(port),
      "--cluster-advertise-url",
      `http://127.0.0.1:${port}`,
      "--cluster-insecure-peers",
    ],
    { HARDCHARGER_SECRET_KEY: "synthetic-standalone-cluster-test-key" },
  );
  try {
    await open(page);
    await page.getByRole("button", { name: "Cluster", exact: true }).click();
    await page.getByRole("button", { name: "Connect to a cluster", exact: true }).click();
    const dialog = page.getByTestId("add-server-dialog");
    await dialog.getByLabel("Display name", { exact: true }).fill("My remote cluster");
    await dialog.getByLabel("Host", { exact: true }).fill(node.url);
    await dialog.getByLabel("Username", { exact: true }).fill(node.admin.username);
    await dialog.getByLabel("Password", { exact: true }).fill(node.admin.password);
    await dialog.getByTestId("add-server-connect").click();
    await expect(dialog).toHaveCount(0);
    await expect(page.getByText("Connected node:")).toContainText("remote-desktop-node");
    await expect(page.getByTestId("cluster-nodes-table").locator("tbody tr")).toHaveCount(1);
    await page.screenshot({ path: "../desktop/artifacts/cluster-remote.png", fullPage: true });
  } finally {
    await page.goto("about:blank");
    await node.stop();
  }
});
