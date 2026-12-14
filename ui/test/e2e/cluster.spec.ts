// The Cluster page owns membership; SQL Monitor shows what a distributed
// statement ran on each node. Two nodes on this machine in the development mode (a
// plaintext cluster port, trust on the shared secret key), with instrumentation on.
import { connect } from "@gizmodata/chargewire";
import { randomBytes } from "node:crypto";
import { mkdirSync, mkdtempSync, rmSync } from "node:fs";
import os from "node:os";
import path from "node:path";

import { activeTab, editorTabs, expect, runDone, runSql, signIn, test, watchPage } from "./fixtures.ts";
import { freePort, startOwnServer } from "./harness.ts";

test("SQL Monitor shows statement fragments and leaves membership to Cluster", async ({ page }, testInfo) => {
  const clusterId = "5f4a3a1e-7f0e-4c9f-9a7e-2f0c7a5a1d11";
  const secret = randomBytes(32).toString("hex");
  const [portA, portB] = [await freePort(), await freePort()];
  const node = (name: string, port: number, peer: number) =>
    startOwnServer(
      [
        "--enable-instrumentation",
        "--cluster-id",
        clusterId,
        "--cluster-node-name",
        name,
        "--cluster-port",
        String(port),
        "--cluster-advertise-url",
        `http://127.0.0.1:${port}`,
        "--cluster-insecure-peers",
        "--cluster-peers",
        `http://127.0.0.1:${peer}`,
        "--cluster-heartbeat-seconds",
        "1",
      ],
      { HARDCHARGER_SECRET_KEY: secret },
    );
  const a = await node("node-a", portA, portB);
  const b = await node("node-b", portB, portA);
  let bStopped = false;
  const data = mkdtempSync(path.join(os.tmpdir(), "hardcharger-ui-cluster-"));
  const connection = await connect({ url: `${a.url}/chargewire`, ...a.admin, resultPartitions: 1 });
  try {
    // Long file lists used to truncate the captured internal SQL at 4,000 bytes.
    // Keep the paths long enough to exercise compact binds, across both nodes.
    for (const part of Array.from({ length: 24 }, (_, i) => `${i}-${"filename".repeat(18)}`)) {
      await connection.execute(
        `COPY (SELECT range AS i FROM range(1000)) TO '${data}/${part}.parquet' (FORMAT parquet)`,
      );
    }
    await expect
      .poll(
        async () =>
          Number(
            (await connection.query("SELECT count(*) AS n FROM hardcharger_cluster_members() WHERE alive"))
              .get(0)!
              .toJSON()["n"],
          ),
        { timeout: 20_000 },
      )
      .toBe(2);
    await connection.execute("SET hardcharger.distribution = 'force'");
    const result = await connection.query(`SELECT count(*) AS cluster_ui_probe FROM read_parquet('${data}/*.parquet')`);
    expect(Number(result.get(0)!.toJSON()["cluster_ui_probe"])).toBe(24000);

    await signIn(page, a.admin, a.url);
    await expect(page.getByRole("treeitem", { name: "This cluster", exact: true })).toBeVisible();
    await runDone(page, "SELECT 1 AS local_indicator_probe");
    await expect(activeTab(page).getByTestId("execution-indicator")).toHaveText("Ran on this node");
    const availability = activeTab(page).getByTestId("cluster-availability");
    await expect(availability).toHaveText("2 of 2 nodes online");
    const mode = activeTab(page).getByLabel("Distribution mode");
    // A session running the server's default shows the default, named with its value.
    await expect(mode).toHaveValue("");
    await expect(mode.locator('option[value=""]')).toHaveText("Server default (Auto)");
    await mode.selectOption("off");
    await expect(mode).toHaveValue("off");
    await runDone(page, `SELECT count(*) AS local_mode_probe FROM read_parquet('${data}/*.parquet')`);
    await expect(activeTab(page).getByTestId("execution-indicator")).toHaveText("Ran on this node");
    await runSql(
      page,
      "SELECT * FROM hardcharger_cluster_fragments($sql$SELECT sum(hash(i)) AS n FROM range(CASE WHEN hardcharger_cluster_node()='node-a' THEN 1000 ELSE 2000000000 END) t(i)$sql$)",
    );
    const liveProgress = activeTab(page).getByTestId("query-progress");
    await expect(liveProgress).toContainText("1 of 2 workers complete");
    await liveProgress.getByText("Worker progress", { exact: true }).click();
    await expect(liveProgress.getByRole("table")).toContainText("node-b");
    await page.screenshot({ path: testInfo.outputPath("distributed-query-progress.png"), fullPage: true });
    await expect(liveProgress).toHaveCount(0, { timeout: 30_000 });
    await mode.selectOption("force");
    await expect(mode).toHaveValue("force");
    // A different tab starts at the server default, with no override from this one.
    await page.getByRole("button", { name: "New tab", exact: true }).click();
    await expect(mode).toHaveValue("");
    await runDone(page, "SELECT 1 AS other_tab_probe");
    await expect(mode).toHaveValue(""); // the server default (Auto)
    await editorTabs(page).getByRole("tab", { name: "Query 1" }).click();
    await expect(mode).toHaveValue("force");
    await runDone(page, "SET hardcharger.distribution = 'off'");
    await expect(mode).toHaveValue("off");
    await runDone(page, "RESET hardcharger.distribution");
    await expect(mode).toHaveValue(""); // the server default (Auto)
    await mode.selectOption("force");
    await expect(mode).toHaveValue("force");
    await activeTab(page).getByRole("button", { name: "New session", exact: true }).click();
    await expect(mode).toHaveValue("");
    // Selecting a mode before the first query opens a session and applies it there.
    await mode.selectOption("force");
    await expect(mode).toHaveValue("force");
    await runDone(page, `SELECT count(*) AS cluster_indicator_probe FROM read_parquet('${data}/*.parquet')`);
    await expect(activeTab(page).getByTestId("execution-indicator")).toHaveText("Distributed · 2 nodes");
    const openedDetails = page.waitForEvent("popup");
    await activeTab(page).getByRole("link", { name: "SQL details" }).click();
    const details = await openedDetails;
    const checkDetails = await watchPage(details);
    await expect(
      details.getByRole("region", { name: "Statement details" }).getByTestId("execution-indicator"),
    ).toHaveText("Distributed · 2 nodes");
    await details.screenshot({ path: testInfo.outputPath("query-details-distributed.png"), fullPage: true });
    await details.close();
    checkDetails();
    await page.screenshot({ path: testInfo.outputPath("editor-distribution-mode.png"), fullPage: true });
    await page.getByRole("button", { name: "SQL Monitor", exact: true }).click();
    await expect(page.getByRole("heading", { name: "SQL Monitor" })).toBeVisible();
    await expect(page.getByRole("region", { name: "Cluster nodes" })).toHaveCount(0);
    await expect(page.getByTestId("cluster-nodes-table")).toHaveCount(0);
    await page.getByRole("button", { name: "Refresh", exact: true }).click();
    await expect(page.getByTestId("cluster-nodes-table")).toHaveCount(0);

    const table = page.getByTestId("sql-monitor-table");
    await page.getByLabel("Filter monitored queries").fill("cluster_ui_probe");
    await expect(table.locator("tbody tr")).toHaveCount(1);
    await expect(table.getByTestId("execution-indicator")).toHaveText("Distributed · 2 nodes");
    await page.getByLabel("Query details", { exact: true }).selectOption("inline");
    await table.getByRole("button", { name: /cluster_ui_probe/ }).click();
    await expect(page.getByRole("region", { name: "Statement details" }).getByTestId("execution-indicator")).toHaveText(
      "Distributed · 2 nodes",
    );
    const fragments = page.getByRole("table", { name: "Distributed fragments" });
    await expect(fragments).toContainText("node-a");
    await expect(fragments).toContainText("node-b");
    await expect(fragments.locator("tbody tr")).toHaveCount(2);
    await expect(fragments).toContainText("succeeded");
    const internal = page.getByTestId("internal-sql");
    await expect(internal).not.toHaveAttribute("open", "");
    await internal.locator(":scope > summary").click();
    await expect(internal.getByRole("region", { name: "Internal SQL on node-a", exact: true })).toBeVisible();
    const workerSql = internal.getByRole("region", { name: "Internal SQL on node-b", exact: true });
    await workerSql.locator(".internal-sql-entry > summary").click();
    await expect(workerSql.getByLabel("Internal SQL text")).toContainText("EXPORT_STATE");
    await expect(workerSql.getByLabel("Internal SQL text")).toContainText("$hc_file_");
    await expect(workerSql.getByLabel("Internal SQL text")).not.toContainText(data);
    const parameters = workerSql.locator(".internal-sql-parameters");
    await expect(parameters).not.toHaveAttribute("open", "");
    await parameters.locator(":scope > summary").click();
    await expect(parameters).toContainText(data);
    const originalSql = await workerSql.getByLabel("Internal SQL text").textContent();
    await workerSql.getByRole("button", { name: "Formatted", exact: true }).click();
    await expect(workerSql.getByLabel("Internal SQL text")).toContainText(/count_star ?\(\) EXPORT_STATE/);
    await expect(workerSql).not.toContainText("could not be formatted safely");
    expect(await workerSql.getByLabel("Internal SQL text").textContent()).not.toBe(originalSql);
    await workerSql.getByRole("button", { name: "Original", exact: true }).click();
    await expect(workerSql.getByLabel("Internal SQL text")).toHaveText(originalSql!);

    const merge = internal.locator(".internal-sql-entry").filter({ hasText: "Coordinator merge" });
    await merge.locator(":scope > summary").click();
    await expect(merge.getByLabel("Internal SQL text")).toContainText("$hc_sql_");
    await merge.getByRole("button", { name: "Formatted", exact: true }).click();
    await expect(merge).not.toContainText("could not be formatted safely");
    await merge.locator(".internal-sql-parameters > summary").click();
    await expect(merge.getByLabel("SQL text", { exact: true })).toContainText(data);
    await merge.getByRole("button", { name: "Formatted", exact: true }).click();
    await expect(merge).not.toContainText("could not be formatted safely");
    await page.screenshot({ path: testInfo.outputPath("distributed-internal-sql.png"), fullPage: true });
    await internal.locator(":scope > summary").click();
    const artifactDir = path.resolve("../desktop/artifacts/sql-monitor");
    mkdirSync(artifactDir, { recursive: true });
    await page.screenshot({ path: path.join(artifactDir, `cluster-${testInfo.project.name}.png`), fullPage: true });

    await page.getByRole("button", { name: "Cluster", exact: true }).click();
    await expect(page.getByLabel("Cluster server")).toHaveValue("");
    const nodes = page.getByTestId("cluster-nodes-table");
    await expect(nodes.locator("tbody tr").nth(0)).toContainText("node-a");
    await expect(nodes.locator("tbody tr").nth(0)).toContainText("this node");
    await expect(nodes.locator("tbody tr").nth(1)).toContainText("node-b");
    await expect(nodes.locator("tbody tr[data-alive='true']")).toHaveCount(2);
    await expect(page.getByRole("region", { name: "Cluster nodes" })).toContainText("2 of 2 nodes alive");
    await expect(page.getByTestId("cluster-nodes-table").locator("tbody tr")).toHaveCount(2);
    await expect(page.getByText("Connected node:")).toContainText("node-a");
    await expect(page.getByRole("table", { name: "Cluster active work" })).toBeVisible();
    // Public docs: keep actual node health/results; replace only the machine's hostname
    // in the rendered secondary label with a reserved example name before capture.
    const captureCluster = async (theme: string) => {
      await page
        .getByTestId("cluster-nodes-table")
        .locator("tbody td:first-child small")
        .evaluateAll((elements) => {
          for (const el of elements) el.textContent = (el.textContent ?? "").replace(/ · .+$/, " · demo.example");
        });
      await page.screenshot({ path: testInfo.outputPath(`web-ui-cluster-${theme}.png`) });
    };
    await captureCluster("light");
    await page.getByRole("button", { name: "Dark theme", exact: true }).click();
    await captureCluster("dark");
    await page.getByRole("button", { name: "Light theme", exact: true }).click();
    await page.getByRole("button", { name: "Connect to a cluster", exact: true }).click();
    const dialog = page.getByTestId("add-server-dialog");
    const address = new URL(b.url);
    await dialog.getByLabel("Display name", { exact: true }).fill("Remote node B");
    await dialog.getByLabel("Host", { exact: true }).fill(address.hostname);
    await dialog.getByLabel("Port", { exact: true }).fill(address.port);
    await dialog.getByLabel("Use TLS", { exact: true }).uncheck();
    await dialog.getByLabel("Username", { exact: true }).fill(b.admin.username);
    await dialog.getByLabel("Password", { exact: true }).fill(b.admin.password);
    await dialog.getByTestId("add-server-connect").click();
    await expect(dialog).toHaveCount(0);
    await expect(page.getByText("Connected node:")).toContainText("node-b");
    await expect(page.getByTestId("cluster-nodes-table").locator("tbody tr").first()).toContainText("node-b");
    // The node label arrives before its active-work sample. Let the observer finish
    // before switching targets, so the page-error guard does not mistake intentional
    // session-close cancellation of an in-flight sample for a product failure.
    await expect(page.getByText("Connected node:")).toContainText("Updated");
    await page.getByLabel("Cluster server").selectOption("");
    await expect(page.getByText("Connected node:")).toContainText("node-a");

    await expect(page.getByText("Connected node:")).toContainText("Updated");
    await page.getByRole("button", { name: "Query", exact: true }).click();
    await page.getByRole("button", { name: "New tab on a server", exact: true }).click();
    await page.getByRole("menuitem", { name: "Remote node B", exact: true }).click();
    await expect(mode).toBeVisible();
    await mode.selectOption("off");
    await expect(mode).toHaveValue("off");
    await runDone(page, "SELECT hardcharger_cluster_node() AS editor_node");
    await expect(activeTab(page).getByTestId("results-grid")).toContainText("node-b");
    await editorTabs(page).getByRole("tab", { name: "Query 1" }).click();
    await expect(mode).toHaveValue("force");

    // Changing the connection ends the old session and its distribution override.
    const selector = activeTab(page).getByLabel("Connection", { exact: true });
    await selector.selectOption({ label: "Remote node B" });
    await expect(mode).toHaveValue("");
    await runDone(page, "SELECT hardcharger_cluster_node() AS switched_node");
    await expect(activeTab(page).getByTestId("results-grid")).toContainText("node-b");
    await expect(mode).toHaveValue(""); // the server default (Auto)
    await selector.selectOption("");
    await expect(mode).toHaveValue("");
    await runDone(page, "SELECT hardcharger_cluster_node() AS switched_back_node");
    await expect(activeTab(page).getByTestId("results-grid")).toContainText("node-a");
    await expect(mode).toHaveValue(""); // the server default (Auto)

    await page.getByRole("button", { name: "SQL Monitor", exact: true }).click();

    // A statement run here alone says so.
    await connection.execute("SET hardcharger.distribution = 'off'");
    await connection.query("SELECT 1 AS cluster_ui_local_probe");
    await page.getByLabel("Filter monitored queries").fill("cluster_ui_local_probe");
    await expect(table.locator("tbody tr")).toHaveCount(1);
    await expect(table.getByTestId("execution-indicator")).toHaveText("Ran on this node");
    await page.getByRole("button", { name: "Cluster", exact: true }).click();
    await expect(page.getByLabel("Hide not-alive nodes")).toBeChecked();
    await b.stop();
    bStopped = true;
    await expect(page.getByTestId("cluster-nodes-table").locator("tbody tr")).toHaveCount(1, { timeout: 20_000 });
    await expect(page.getByText("1 not-alive node hidden.")).toBeVisible();
    await page.getByLabel("Hide not-alive nodes").uncheck();
    await expect(page.getByTestId("cluster-nodes-table").locator("tbody tr")).toHaveCount(2);
    await expect(page.getByTestId("cluster-nodes-table").locator("tr[data-alive='false']")).toContainText("node-b");
    await page.getByLabel("Hide not-alive nodes").check();
    await expect(page.getByTestId("cluster-nodes-table").locator("tbody tr")).toHaveCount(1);
    await page.getByRole("button", { name: "Query", exact: true }).click();
    await expect(availability).toHaveText("1 of 2 nodes online");
  } finally {
    await connection.close();
    await page.goto("about:blank");
    await a.stop();
    if (!bStopped) await b.stop();
    rmSync(data, { recursive: true, force: true });
  }
});
