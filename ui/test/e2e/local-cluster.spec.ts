// A server started with --local-cluster 3 (src/local_cluster.hpp): the Cluster page shows its
// processes with Stop / Kill / Start for each worker and writes the TPC-H sample.
import { connect } from "@gizmodata/chargewire";
import { mkdtempSync, rmSync } from "node:fs";
import os from "node:os";
import path from "node:path";

import { activeTab, expect, expectProblem, runDone, signIn, test, watchPage } from "./fixtures.ts";
import { startOwnServer } from "./harness.ts";

// Screenshots for review go where HARDCHARGER_UI_TEST_SHOTS says, else the test's output.
const shot = (name: string, fallback: string) =>
  process.env["HARDCHARGER_UI_TEST_SHOTS"] ? path.join(process.env["HARDCHARGER_UI_TEST_SHOTS"], name) : fallback;

test("the Cluster page drives a local cluster's workers and writes the TPC-H sample", async ({ page }, testInfo) => {
  test.setTimeout(180_000);
  // When the sample is written the page reconnects, closing its session under a poll still in
  // flight; WebKit on Linux logs that cut as "Connection terminated unexpectedly" (as in
  // query.spec.ts). The page carries on; the test checks it does.
  expectProblem(page, {
    console:
      /ERR_INCOMPLETE_CHUNKED_ENCODING|Failed to load resource: (The network connection was lost|Connection terminated unexpectedly)/,
    required: false,
  });
  const directory = mkdtempSync(path.join(os.tmpdir(), "hardcharger-ui-local-cluster-"));
  const server = await startOwnServer([
    "--local-cluster",
    "3",
    "--local-cluster-directory",
    directory,
    "--cluster-heartbeat-seconds",
    "1",
  ]);
  const connection = await connect({ url: `${server.url}/chargewire`, ...server.admin, resultPartitions: 1 });
  const alive = async () =>
    Number(
      (await connection.query("SELECT count(*) AS n FROM hardcharger_cluster_members() WHERE alive")).get(0)!.toJSON()[
        "n"
      ],
    );
  try {
    await expect.poll(alive, { timeout: 30_000 }).toBe(3);
    await signIn(page, server.admin, server.url);
    await page.getByRole("button", { name: "Cluster", exact: true }).click();
    const panel = page.getByRole("region", { name: "Local cluster" });
    await expect(panel).toBeVisible();
    await expect(panel).toContainText("not a speed test");
    const processes = panel.getByRole("table", { name: "Local cluster processes" });
    await expect(processes.locator("tbody tr")).toHaveCount(3);
    await expect(processes.getByRole("row", { name: /node-1/ })).toContainText("this server");

    await panel.getByLabel("TPC-H scale factor").selectOption("0.1");
    await panel.getByRole("button", { name: "Create TPC-H sample" }).click();
    await expect(panel.getByRole("status")).toContainText("TPC-H is in tpch_sf0_1 on every node", { timeout: 120_000 });
    await page.screenshot({ path: testInfo.outputPath("local-cluster-3-nodes.png"), fullPage: true });

    const node3 = processes.getByRole("row", { name: /node-3/ });
    await node3.getByRole("button", { name: "Stop worker" }).click();
    await expect(panel.getByRole("status")).toContainText("node-3 stopped");
    await expect(node3).toContainText("stopped");
    await expect(node3.getByRole("button", { name: "Start worker" })).toBeVisible();
    await expect.poll(alive, { timeout: 30_000 }).toBe(2);
    await page.getByRole("button", { name: "Refresh cluster" }).click();
    await expect(page.getByText(/2 of 3 nodes alive/)).toBeVisible({ timeout: 15_000 });
    await page.screenshot({ path: testInfo.outputPath("local-cluster-degraded.png"), fullPage: true });

    await node3.getByRole("button", { name: "Start worker" }).click();
    await expect(panel.getByRole("status")).toContainText("node-3 started");
    await expect(node3).toContainText("running");
    await expect.poll(alive, { timeout: 30_000 }).toBe(3);
    // The sample is on the restarted worker too.
    const rows = await connection.query(
      "SELECT node_name, n FROM hardcharger_cluster_query('SELECT count(*) AS n FROM tpch_sf0_1.region') ORDER BY 1",
    );
    expect([...rows].map((r) => Number(r.toJSON()["n"]))).toEqual([5, 5, 5]);
    // Off the page before the server goes: its polls would fail against a stopped server.
    await page.goto("about:blank");
  } finally {
    await connection.close();
    await server.stop();
    rmSync(directory, { recursive: true, force: true });
  }
});

test("with instrumentation, a local cluster's query timeline has every node's timings", async ({ page }, testInfo) => {
  test.setTimeout(180_000);
  const directory = mkdtempSync(path.join(os.tmpdir(), "hardcharger-ui-local-cluster-timeline-"));
  const server = await startOwnServer([
    "--local-cluster",
    "3",
    "--local-cluster-directory",
    directory,
    "--cluster-heartbeat-seconds",
    "1",
    "--enable-instrumentation",
  ]);
  const connection = await connect({ url: `${server.url}/chargewire`, ...server.admin, resultPartitions: 1 });
  try {
    await expect
      .poll(
        async () =>
          Number(
            (await connection.query("SELECT count(*) AS n FROM hardcharger_cluster_members() WHERE alive"))
              .get(0)!
              .toJSON()["n"],
          ),
        { timeout: 30_000 },
      )
      .toBe(3);
    await connection.query("SELECT * FROM hardcharger_local_cluster_sample('0.01')");
    await signIn(page, server.admin, server.url);
    const check = await watchPage(page);
    const mode = activeTab(page).getByLabel("Distribution mode");
    await mode.selectOption("force");
    await expect(mode).toHaveValue("force");
    await runDone(
      page,
      "SELECT l_returnflag, sum(l_quantity) AS q FROM tpch_sf0_01.lineitem GROUP BY l_returnflag ORDER BY l_returnflag",
    );
    await expect(activeTab(page).getByTestId("execution-indicator")).toHaveText("Distributed · 3 nodes");
    const openedDetails = page.waitForEvent("popup");
    await activeTab(page).getByRole("link", { name: "SQL details" }).click();
    const details = await openedDetails;
    const checkDetails = await watchPage(details);
    const timeline = details.getByRole("region", { name: "Query timeline" });
    for (const node of ["node-1", "node-2", "node-3"])
      await expect(timeline.getByText(node, { exact: true })).toBeVisible();
    await expect(timeline.getByText("Loading…")).toHaveCount(0, { timeout: 30_000 });
    await timeline.scrollIntoViewIfNeeded();
    await details.screenshot({
      path: shot("timeline-local-cluster.png", testInfo.outputPath("timeline-local-cluster.png")),
      fullPage: true,
    });
    // Every node's statements have their bars, from each node's own instrumentation.
    for (const node of ["node-1", "node-2", "node-3"])
      await expect(timeline.getByRole("button", { name: new RegExp(`^Open profile for ${node} · `) })).not.toHaveCount(
        0,
      );
    await expect(timeline).not.toContainText("Timing unavailable");
    await expect(timeline).not.toContainText("Not recorded");
    await expect(timeline).not.toContainText("null");
    await details.close();
    checkDetails();
    check();
  } finally {
    await connection.close();
    await page.goto("about:blank");
    await server.stop();
    rmSync(directory, { recursive: true, force: true });
  }
});
