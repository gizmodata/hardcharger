// Live progress and the query timeline for statements the plan-based planner distributes
// over three nodes, and for a server on its own, unchanged. Each
// stage the result reads is its own entry in the statement's distribution document; the
// progress panel counts its worker tasks and stages as they finish, and the timeline puts
// every stage and every node's statements on one axis.
import { connect } from "@gizmodata/chargewire";
import { randomBytes } from "node:crypto";
import { mkdtempSync, rmSync } from "node:fs";
import os from "node:os";
import path from "node:path";

import { activeTab, expect, runDone, runSql, signIn, test, watchPage } from "./fixtures.ts";
import { freePort, startOwnServer } from "./harness.ts";

// Screenshots for review go where HARDCHARGER_UI_TEST_SHOTS says, else the test's output.
const shot = (name: string, fallback: string) =>
  process.env["HARDCHARGER_UI_TEST_SHOTS"] ? path.join(process.env["HARDCHARGER_UI_TEST_SHOTS"], name) : fallback;

test("a plan-based distributed query shows its progress and every stage and node on one timeline", async ({
  page,
}, testInfo) => {
  test.setTimeout(180_000);
  const clusterId = "0b6e5b0e-6a55-4f0c-9d6b-3f2f9b7f4e21";
  const secret = randomBytes(32).toString("hex");
  const ports = [await freePort(), await freePort(), await freePort()];
  const names = ["node-a", "node-b", "node-c"];
  const nodes = await Promise.all(
    names.map((name, i) =>
      startOwnServer(
        [
          "--enable-instrumentation",
          "--init-sql-commands",
          "SET threads = 2",
          "--cluster-id",
          clusterId,
          "--cluster-node-name",
          name,
          "--cluster-port",
          String(ports[i]),
          "--cluster-advertise-url",
          `http://127.0.0.1:${ports[i]}`,
          "--cluster-insecure-peers",
          "--cluster-peers",
          ports
            .filter((_, j) => j !== i)
            .map((p) => `http://127.0.0.1:${p}`)
            .join(","),
          "--cluster-heartbeat-seconds",
          "1",
        ],
        { HARDCHARGER_SECRET_KEY: secret },
      ),
    ),
  );
  const data = mkdtempSync(path.join(os.tmpdir(), "hardcharger-ui-plan-"));
  const connection = await connect({ url: `${nodes[0]!.url}/chargewire`, ...nodes[0]!.admin, resultPartitions: 1 });
  try {
    for (let f = 0; f < 6; f++) {
      await connection.execute(
        `COPY (SELECT i AS id, i % 97 AS v FROM range(${f * 600_000}, ${(f + 1) * 600_000}) r(i)) TO '${data}/part-${f}.parquet' (FORMAT parquet)`,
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
        { timeout: 30_000 },
      )
      .toBe(3);
    await signIn(page, nodes[0]!.admin, nodes[0]!.url);
    const check = await watchPage(page);
    const mode = activeTab(page).getByLabel("Distribution mode");
    await runDone(page, "SET hardcharger.race_delay_ms = -1");
    // The workers record each statement's profile, whose operators carry their first start and last end.
    await runDone(page, "SET hardcharger.capture_query_profile = 'standard'");
    await mode.selectOption("force");
    await expect(mode).toHaveValue("force");
    // Two gather stages the result reads together, each on all three nodes; long enough on two
    // threads a node to watch (a hash of a long string unique to each row).
    const files = `read_parquet('${data}/*.parquet')`;
    const heavy = (v: number) =>
      `SELECT ${v} AS part, sum(hash(repeat(id::VARCHAR, 60))) AS h FROM ${files} WHERE v <> ${v}`;
    await runSql(page, `${heavy(1)} UNION ALL ${heavy(2)} -- plan_progress_probe`);
    const progress = activeTab(page).getByTestId("query-progress");
    await expect(progress).toBeVisible();
    // The screenshot can outlast the second stage. Keep recording the displayed counts
    // in the browser while Playwright opens the panel and captures the first progress.
    const recording = await progress.evaluateHandle((panel) => {
      const counts = new Set<string>();
      const record = () => {
        const count = panel.textContent?.match(/\d+ of \d+ worker tasks complete/);
        if (count) counts.add(count[0]);
      };
      const observer = new MutationObserver(record);
      observer.observe(panel, { childList: true, characterData: true, subtree: true });
      record();
      return () => {
        observer.disconnect();
        return [...counts];
      };
    });
    await expect(progress).toContainText(/\d+ of \d+ worker tasks complete/);
    await progress.getByText("Worker progress", { exact: true }).click({ timeout: 1000 });
    await page.screenshot({ path: shot("progress-3-node.png", testInfo.outputPath("progress-3-node.png")) });
    await expect(progress).toBeHidden({ timeout: 120_000 });
    const said = await recording.evaluate((stop) => stop());
    await recording.dispose();
    expect(said.length, said.join(" | ")).toBeGreaterThan(0);
    expect(
      said.some((s) => /^(\d+) of (\d+)/.exec(s)![1] !== /^(\d+) of (\d+)/.exec(s)![2]),
      said.join(" | "),
    ).toBe(true);
    expect(said.at(-1)).toMatch(/of 6 worker tasks complete/);
    await expect(activeTab(page).getByTestId("execution-indicator")).toHaveText("Distributed · 3 nodes");

    const openedDetails = page.waitForEvent("popup");
    await activeTab(page).getByRole("link", { name: "SQL details" }).click();
    const details = await openedDetails;
    const checkDetails = await watchPage(details);
    const stages = details.getByTestId("timeline-stages");
    await expect(stages.locator(".timeline-row")).toHaveCount(2);
    await expect(stages).toContainText("stage 1: partial AGGREGATE (gather)");
    await expect(stages).toContainText("stage 2: partial AGGREGATE (gather)");
    const timeline = details.getByRole("region", { name: "Query timeline" });
    for (const node of names) {
      await expect(timeline.getByText(node, { exact: true })).toBeVisible();
      // Each node ran one statement per stage, each with its timing from that node.
      await expect(
        timeline.getByRole("button", { name: new RegExp(`Open profile for ${node} · stage [12]`) }),
      ).toHaveCount(2);
    }
    // The engine's profiles carry each operator's first start and last end: once the timeline
    // has read every statement's profile, each node's statements offer their operator spans.
    await expect(timeline).toHaveAttribute("aria-busy", "false", { timeout: 30_000 });
    await expect(timeline).toContainText("Expand a statement for operator spans");
    const stageOne = timeline.getByRole("button", { name: /^▸ stage 1: partial AGGREGATE \(gather\)$/ });
    await expect(stageOne).toHaveCount(3);
    await expect(timeline.locator(".timeline-operator")).toHaveCount(0);
    // The first node's stage 1 statement, found by its label in either state (▸ closed, ▾ open).
    const firstStage = timeline
      .locator(".timeline-task")
      .filter({ has: details.getByRole("button", { name: /^[▸▾] stage 1: partial AGGREGATE \(gather\)$/ }) })
      .first();
    const toggle = firstStage.getByRole("button", { name: /^[▸▾] stage 1: partial AGGREGATE \(gather\)$/ });
    await expect(toggle).toHaveAttribute("aria-expanded", "false");
    await toggle.click();
    await expect(toggle).toHaveAttribute("aria-expanded", "true");
    await expect(toggle).toHaveText(/^▾ /);
    // The node's operators, each with its own span on the bar's scale.
    const operatorRows = firstStage.locator(".timeline-operator");
    await expect(operatorRows.first()).toBeVisible();
    expect(await operatorRows.count()).toBeGreaterThan(1);
    await expect(operatorRows.filter({ hasText: /GROUP_BY|AGGREGATE/ }).first()).toBeVisible();
    await expect(operatorRows.filter({ hasText: /SCAN|READ_PARQUET/ }).first()).toBeVisible();
    await expect(operatorRows.first()).not.toContainText("NaN");
    const fragments = details.getByRole("table", { name: "Distributed fragments" });
    await expect(fragments.locator("tbody tr")).toHaveCount(6);
    await expect(fragments.locator("caption")).toContainText("3 nodes · 2 stages");
    await timeline.scrollIntoViewIfNeeded();
    await details.screenshot({
      path: shot("timeline-3-node.png", testInfo.outputPath("timeline-3-node.png")),
      fullPage: true,
    });
    await details.close();
    checkDetails();
    check();
  } finally {
    await connection.close();
    await page.goto("about:blank");
    for (const node of nodes) await node.stop();
    rmSync(data, { recursive: true, force: true });
  }
});

test("a node that records no instrumentation says so on the timeline", async ({ page }, testInfo) => {
  test.setTimeout(120_000);
  const clusterId = "7d0c1f5e-2b9a-4c3e-8f61-5a4b3c2d1e0f";
  const secret = randomBytes(32).toString("hex");
  const ports = [await freePort(), await freePort()];
  const names = ["node-a", "node-b"];
  // node-a records instrumentation; node-b, configured without it, does not.
  const nodes = await Promise.all(
    names.map((name, i) =>
      startOwnServer(
        [
          ...(i === 0 ? ["--enable-instrumentation"] : []),
          "--cluster-id",
          clusterId,
          "--cluster-node-name",
          name,
          "--cluster-port",
          String(ports[i]),
          "--cluster-advertise-url",
          `http://127.0.0.1:${ports[i]}`,
          "--cluster-insecure-peers",
          "--cluster-peers",
          `http://127.0.0.1:${ports[1 - i]}`,
          "--cluster-heartbeat-seconds",
          "1",
        ],
        { HARDCHARGER_SECRET_KEY: secret },
      ),
    ),
  );
  const data = mkdtempSync(path.join(os.tmpdir(), "hardcharger-ui-plan-off-"));
  const connection = await connect({ url: `${nodes[0]!.url}/chargewire`, ...nodes[0]!.admin, resultPartitions: 1 });
  try {
    for (let f = 0; f < 4; f++)
      await connection.execute(
        `COPY (SELECT i AS id, i % 97 AS v FROM range(${f * 1000}, ${(f + 1) * 1000}) r(i)) TO '${data}/part-${f}.parquet' (FORMAT parquet)`,
      );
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
      .toBe(2);
    await signIn(page, nodes[0]!.admin, nodes[0]!.url);
    const check = await watchPage(page);
    const mode = activeTab(page).getByLabel("Distribution mode");
    await mode.selectOption("force");
    await expect(mode).toHaveValue("force");
    await runDone(page, `SELECT v, count(*) AS n FROM read_parquet('${data}/*.parquet') GROUP BY v ORDER BY v`);
    await expect(activeTab(page).getByTestId("execution-indicator")).toHaveText("Distributed · 2 nodes");
    const openedDetails = page.waitForEvent("popup");
    await activeTab(page).getByRole("link", { name: "SQL details" }).click();
    const details = await openedDetails;
    const checkDetails = await watchPage(details);
    const timeline = details.getByRole("region", { name: "Query timeline" });
    await expect(timeline.getByRole("button", { name: /^Open profile for node-a · / }).first()).toBeVisible();
    await expect(timeline.getByRole("note")).toHaveText(
      "node-b records no timings: instrumentation is off on that node. Turn on enable_instrumentation there to see its statements on this timeline.",
    );
    await expect(timeline.getByText("Not recorded").first()).toBeVisible();
    await expect(timeline.getByRole("button", { name: /^Open profile for node-b · / })).toHaveCount(0);
    await expect(timeline).not.toContainText("null");
    await timeline.scrollIntoViewIfNeeded();
    await details.screenshot({
      path: shot(
        "timeline-node-without-instrumentation.png",
        testInfo.outputPath("timeline-node-without-instrumentation.png"),
      ),
      fullPage: true,
    });
    await details.close();
    checkDetails();
    check();
  } finally {
    await connection.close();
    await page.goto("about:blank");
    for (const node of nodes) await node.stop();
    rmSync(data, { recursive: true, force: true });
  }
});

test("a server on its own shows its progress and timeline as before", async ({ page }, testInfo) => {
  const server = await startOwnServer(["--enable-instrumentation", "--init-sql-commands", "SET threads = 1"]);
  try {
    await signIn(page, server.admin, server.url);
    const check = await watchPage(page);
    await runDone(page, "SET progress_bar_time = 0");
    await runSql(page, "SELECT sum(hash(i)) AS single_node_progress_probe FROM range(2000000000) t(i)");
    const progress = activeTab(page).getByTestId("query-progress");
    await expect(progress).toContainText("Executing query…");
    await expect(progress).not.toContainText("worker");
    await expect(progress).not.toContainText("stages");
    await expect(progress).toContainText(/\d+% \(estimated\)/, { timeout: 30_000 });
    await page.screenshot({ path: shot("progress-single-node.png", testInfo.outputPath("progress-single-node.png")) });
    await expect(progress).toHaveCount(0, { timeout: 120_000 });
    // A server on its own says nothing of where a statement ran, as before clustering.
    await expect(activeTab(page).getByTestId("execution-indicator")).toHaveCount(0);
    const openedDetails = page.waitForEvent("popup");
    await activeTab(page).getByRole("link", { name: "SQL details" }).click();
    const details = await openedDetails;
    const checkDetails = await watchPage(details);
    const timeline = details.getByRole("region", { name: "Query timeline" });
    await expect(timeline.getByRole("button", { name: /Open profile for Coordinator · Whole query/ })).toBeVisible();
    await expect(details.getByTestId("timeline-stages")).toHaveCount(0);
    await expect(details.getByRole("table", { name: "Distributed fragments" })).toHaveCount(0);
    await details.screenshot({
      path: shot("timeline-single-node.png", testInfo.outputPath("timeline-single-node.png")),
      fullPage: true,
    });
    await details.close();
    checkDetails();
    check();
  } finally {
    await page.goto("about:blank");
    await server.stop();
  }
});
