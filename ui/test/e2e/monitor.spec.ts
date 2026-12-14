import { connect } from "@gizmodata/chargewire";
import { mkdirSync, readFileSync } from "node:fs";
import path from "node:path";

import { expect, expectProblem, runDone, runSql, signIn, test } from "./fixtures.ts";
import { startOwnServer } from "./harness.ts";

test("SQL Monitor is disabled without instrumentation and configuration remains available", async ({
  page,
  harness,
}) => {
  await signIn(page, harness.admin);
  await expect(page.getByRole("button", { name: "SQL Monitor", exact: true })).toBeDisabled();
  await page.getByRole("button", { name: "Server Configuration", exact: true }).click();
  await expect(page.getByTestId("server-configuration-table")).toContainText("hardcharger.max_concurrent_statements");
  await expect(page.getByTestId("server-configuration-table")).not.toContainText(harness.admin.password);
  await page.getByLabel("Filter server settings").fill("cluster_role");
  const roleRow = page.getByTestId("server-configuration-table").locator("tbody tr");
  await expect(roleRow).toHaveCount(1);
  await expect(roleRow).toContainText("hardcharger.cluster_role");
  await expect(roleRow).toContainText("both");
  await expect(roleRow).toContainText("Startup · restart required");
  await expect(roleRow.getByRole("button")).toHaveCount(0);
  await page.getByLabel("Filter server settings").clear();
  for (const name of [
    "cluster_node_name",
    "cluster_port",
    "cluster_advertise_url",
    "cluster_client_url",
    "cluster_peers",
    "cluster_heartbeat_seconds",
    "cluster_stage_memory_bytes",
    "cluster_identity_source",
    "cluster_insecure_peers",
    "max_result_partitions",
    "result_batch_rows",
    "result_retention_seconds",
    "default_catalog",
    "default_schema",
    "host",
    "port",
    "health_port",
    "web_ui",
    "web_ui_remote_servers",
    "metrics_port",
    "metrics_bind_address",
    "block_sensitive_paths",
    "block_unredacted_secrets",
  ]) {
    const row = page.getByTestId("server-configuration-table").locator(`tr[data-setting="hardcharger.${name}"]`);
    await expect(row).toHaveCount(1);
    await expect(row).toContainText("Startup · restart required");
    await expect(row.getByRole("button")).toHaveCount(0);
  }
  await page.getByLabel("Filter server settings").fill("enable_instrumentation");
  await expect(page.getByTestId("server-configuration-table").locator("tbody tr")).toHaveCount(1);
});

test("a non-admin cannot see admin tabs or enter their routes", async ({ page, harness }) => {
  await signIn(page, harness.user);
  await expect(page.getByRole("button", { name: "SQL Monitor", exact: true })).toHaveCount(0);
  await expect(page.getByRole("button", { name: "Server Configuration", exact: true })).toHaveCount(0);
  await page.goto(`${harness.url}/ui/monitor`);
  await expect(page.getByText("Only unrestricted administrators can view SQL Monitor.")).toBeVisible();
  await page.goto(`${harness.url}/ui/monitor/query?execution=q_test`);
  await expect(page.getByText("Only unrestricted administrators can view query details.")).toBeVisible();
  await expect(page.getByRole("region", { name: "Statement details" })).toHaveCount(0);
});

test("navigation explicitly aborts an outstanding metadata request before replacing the page", async ({
  page,
  harness,
}) => {
  await page.addInitScript(() => {
    const original = globalThis.fetch.bind(globalThis);
    globalThis.fetch = (input, init) => {
      const url = typeof input === "string" ? input : input instanceof URL ? input.href : input.url;
      if (url.includes("/metadata/db-schemas")) {
        init?.signal?.addEventListener("abort", () => sessionStorage.setItem("metadata-aborted-on-exit", "yes"), {
          once: true,
        });
      }
      return original(input, init);
    };
  });
  let requested!: () => void;
  const started = new Promise<void>((resolve) => {
    requested = resolve;
  });
  let resume!: () => void;
  const held = new Promise<void>((resolve) => {
    resume = resolve;
  });
  let first = true;
  await page.route("**/metadata/db-schemas?*", async (route) => {
    if (!first) return route.continue();
    first = false;
    requested();
    await held;
    await route.abort().catch(() => {});
  });
  try {
    await signIn(page, harness.user);
    await started;
    await page.goto(`${harness.url}/ui/monitor`);
    await expect(page.getByText("Only unrestricted administrators can view SQL Monitor.")).toBeVisible();
    expect(await page.evaluate(() => sessionStorage.getItem("metadata-aborted-on-exit"))).toBe("yes");
  } finally {
    resume();
  }
});

test("SQL Monitor shows outcomes and slots and preserves the editor", async ({ page }, testInfo) => {
  const server = await startOwnServer(["--enable-instrumentation", "--max-concurrent-statements", "2"]);
  const connection = await connect({ url: `${server.url}/chargewire`, ...server.admin, resultPartitions: 1 });
  try {
    await connection.query("SELECT 42 AS monitor_completed", undefined, {
      queryTag: { job: "nightly-revenue", team: "finance", request_id: "monitor-42" },
    });
    const internal = { queryTag: { internal: true } };
    await connection.query("SELECT 101 AS internal_only_probe", undefined, internal);
    await connection.query("SELECT 102 AS monitoring_only_probe", undefined, { queryTag: { monitoring: true } });
    await connection.query("SELECT 103 AS both_categories_probe", undefined, {
      queryTag: { internal: true, monitoring: true },
    });
    const noise = [
      "SELECT * FROM hardcharger_live_queries()",
      "SELECT HARDCHARGER_IS_FULL_ADMIN() AS full_admin",
      "SELECT * FROM hardcharger_monitor_info()",
    ];
    for (const sql of noise) await connection.query(sql, undefined, internal);
    await expect(
      connection.query("SELECT * FROM hardcharger_cluster_live_queries()", undefined, internal),
    ).rejects.toThrow(/no cluster/);
    // Identical SQL deliberately run by a user remains visible: classification is tag-only.
    await connection.query("SELECT * FROM hardcharger_live_queries()");
    await connection.execute("SET SESSION arrow_output_version = '1.5'", undefined, internal);
    await connection.query("SELECT sum(i) EXPORT_STATE FROM range(5) t(i)", undefined, internal);
    // A node's internal calls stay internal even when they fail; this standalone fixture has no cluster.
    await expect(
      connection.query("SELECT * FROM hardcharger_cluster_fragments('SELECT 1', 'node-b')", undefined, internal),
    ).rejects.toThrow(/no cluster/);
    await expect(
      connection.query("SELECT * FROM hardcharger_cluster_stage('monitor-test')", undefined, internal),
    ).rejects.toThrow(/no cluster/);
    // The plural diagnostic function is user-visible, unlike an internal stage read.
    await connection.query("SELECT * FROM hardcharger_cluster_stages()");
    try {
      await connection.query("SELECT * FROM missing_monitor_demo_table");
    } catch {
      /* expected SQL error */
    }
    await signIn(page, server.admin, server.url);
    await runDone(page, `SET hardcharger.query_tag = '{"job":"editor-tag-probe"}'`);
    await runDone(page, "SELECT 7 AS preserved_editor_result");
    await page.getByRole("button", { name: "SQL Monitor", exact: true }).click();
    await expect(page.getByRole("heading", { name: "SQL Monitor" })).toBeVisible();
    const table = page.getByTestId("sql-monitor-table");
    const categoriesVisible = async (internal: boolean, monitoring: boolean, both: boolean) => {
      for (const [name, visible] of [
        ["internal_only_probe", internal],
        ["monitoring_only_probe", monitoring],
        ["both_categories_probe", both],
      ] as const) {
        await expect(table.getByRole("button", { name: new RegExp(` AS ${name}$`) })).toHaveCount(visible ? 1 : 0);
      }
    };
    await categoriesVisible(false, false, false);
    await page.getByLabel("Include monitor queries").check();
    await categoriesVisible(false, true, true);
    await page.getByLabel("Include monitor queries").uncheck();
    await categoriesVisible(false, false, false);
    await expect(table).toContainText("monitor_completed");
    await expect(table).toContainText("missing_monitor_demo_table");
    await expect(page.getByLabel("Include internal queries")).not.toBeChecked();
    await expect(table).not.toContainText("EXPORT_STATE");
    await expect(table).not.toContainText("hardcharger_cluster_fragments");
    await expect(table).not.toContainText("hardcharger_cluster_stage(");
    await expect(table).toContainText("hardcharger_cluster_stages()");
    await expect(table).not.toContainText("arrow_output_version");
    await expect(table).not.toContainText("duckdb_keywords()");
    await expect(table).not.toContainText("duckdb_functions()");
    await expect(table.getByRole("button", { name: noise[0], exact: true })).toHaveCount(1);
    await expect(table.getByRole("button", { name: noise[1], exact: true })).toHaveCount(0);
    await expect(
      table.getByRole("button", { name: "SELECT * FROM hardcharger_cluster_live_queries()", exact: true }),
    ).toHaveCount(0);
    // A server on its own says nothing of where a statement ran, as before clustering.
    await expect(
      table.locator("tbody tr").filter({ hasText: "monitor_completed" }).getByTestId("execution-indicator"),
    ).toHaveCount(0);
    const filter = page.getByLabel("Filter monitored queries");
    await filter.fill("editor-tag-probe");
    const editorRow = table.locator("tbody tr").filter({ hasText: "preserved_editor_result" });
    await expect(editorRow).toHaveCount(1);
    await editorRow.getByText("Query tags", { exact: true }).click();
    await expect(editorRow).toContainText('"job":"editor-tag-probe"');
    for (const value of ["nightly-revenue", "FINANCE", "request_id", "monitor-42"]) {
      await filter.fill(value);
      await expect(table.locator("tbody tr")).toHaveCount(1);
      await expect(table).toContainText("monitor_completed");
    }
    await table.getByText("Query tags", { exact: true }).click();
    await expect(table).toContainText('"job":"nightly-revenue"');
    await filter.clear();
    await page.getByLabel("Include internal queries").check();
    await categoriesVisible(true, false, true);
    await expect(table.getByRole("button", { name: noise[0], exact: true })).toHaveCount(2);
    for (const sql of [...noise.slice(1), "SELECT * FROM hardcharger_cluster_live_queries()"]) {
      await expect(
        table
          .locator("tbody tr")
          .filter({ has: page.getByRole("button", { name: sql, exact: true }) })
          .locator(".query-kind-badge")
          .filter({ hasText: /^Internal$/ })
          .first(),
      ).toBeVisible();
    }
    await expect(table).toContainText("EXPORT_STATE");
    await expect(table).toContainText("hardcharger_cluster_fragments");
    await expect(table).toContainText("hardcharger_cluster_stage(");
    await expect(table).toContainText("arrow_output_version");
    await expect(table).toContainText("duckdb_keywords()");
    await expect(table).toContainText("duckdb_functions()");
    await expect(table.locator("tbody tr").filter({ hasText: "EXPORT_STATE" }).locator(".query-kind-badge")).toHaveText(
      "Internal",
    );
    await page.getByLabel("Include monitor queries").check();
    await categoriesVisible(true, true, true);
    await expect(table.locator(".query-kind-badge").filter({ hasText: "Monitoring" }).first()).toBeVisible();
    await page.getByLabel("Include internal queries").uncheck();
    await categoriesVisible(false, true, true);
    await expect(table.locator(".query-kind-badge").filter({ hasText: "Monitoring" }).first()).toBeVisible();
    await page.getByLabel("Include monitor queries").uncheck();
    await categoriesVisible(false, false, false);
    await expect(table).not.toContainText("EXPORT_STATE");
    await expect(table).not.toContainText("hardcharger_cluster_fragments");
    await expect(table).not.toContainText("hardcharger_cluster_stage(");
    await expect(table).toContainText("hardcharger_cluster_stages()");
    await expect(table).toContainText("Succeeded");
    await expect(table).toContainText("Failed");
    await expect(page.locator(".monitor-page").getByRole("alert")).toHaveCount(0);
    await expect(page.getByLabel("Recent history")).toHaveValue("10");
    const resetSort = page.getByRole("button", { name: "Reset sorting", exact: true });
    const startHeader = table.getByRole("columnheader", { name: "Started / Queued", exact: true });
    const elapsedHeader = table.getByRole("columnheader", { name: "Elapsed", exact: true });
    await expect(startHeader).toHaveAttribute("aria-sort", "descending");
    await expect(resetSort).toBeDisabled();
    await elapsedHeader.getByRole("button").click();
    await expect(elapsedHeader).toHaveAttribute("aria-sort", "descending");
    await connection.query("SELECT 1 AS monitor_sort_refresh_probe");
    await expect(table).toContainText("monitor_sort_refresh_probe");
    await expect(elapsedHeader).toHaveAttribute("aria-sort", "descending");
    const durations = await table.locator("tbody tr td:nth-child(6)").allTextContents();
    const millis = durations.map((text) => parseFloat(text) * (text.endsWith(" ms") ? 1 : 1000));
    expect(millis).toEqual([...millis].sort((a, b) => b - a));
    await elapsedHeader.getByRole("button").click();
    await expect(elapsedHeader).toHaveAttribute("aria-sort", "ascending");
    await resetSort.click();
    await expect(startHeader).toHaveAttribute("aria-sort", "descending");
    await expect(resetSort).toBeDisabled();
    await startHeader.getByRole("button").click();
    await expect(startHeader).toHaveAttribute("aria-sort", "ascending");
    await resetSort.click();

    await page.getByLabel("Filter monitored queries").fill("monitor_completed");
    await page.getByLabel("Query details", { exact: true }).selectOption("inline");
    await expect(table.locator("tbody tr")).toHaveCount(1);
    await table.getByRole("button", { name: /monitor_completed/ }).click();
    await expect(page.getByRole("region", { name: "Statement details" })).toContainText("Succeeded");
    await expect(page.getByRole("region", { name: "Statement details" })).toContainText('"job":"nightly-revenue"');
    await expect(
      page.getByRole("region", { name: "Statement details" }).getByTestId("execution-indicator"),
    ).toHaveCount(0);
    await page.getByLabel("Filter monitored queries").clear();
    const artifactDir = path.resolve("../desktop/artifacts/sql-monitor");
    mkdirSync(artifactDir, { recursive: true });
    await page.screenshot({ path: path.join(artifactDir, `sql-monitor-${testInfo.project.name}.png`), fullPage: true });
    await page.getByRole("button", { name: "Server Configuration", exact: true }).click();
    await expect(page.getByTestId("server-configuration-table")).toContainText("hardcharger.enable_instrumentation");
    await page.screenshot({
      path: path.join(artifactDir, `server-configuration-${testInfo.project.name}.png`),
      fullPage: true,
    });
    await page.getByRole("button", { name: "Query", exact: true }).click();
    await expect(page.getByRole("grid")).toContainText("preserved_editor_result");
  } finally {
    await connection.close();
    await page.goto("about:blank");
    await server.stop();
  }
});

test("statement details render captured profile metrics without rerunning the query", async ({ page }, testInfo) => {
  const server = await startOwnServer(["--enable-instrumentation"]);
  const connection = await connect({ url: `${server.url}/chargewire`, ...server.admin, resultPartitions: 1 });
  const sql = "SELECT sum(i) AS captured_profile_ui_probe FROM range(100000) t(i) WHERE i % 2 = 0";
  try {
    await connection.execute("SET hardcharger.capture_query_profile = 'detailed'");
    await connection.query(sql);
    await connection.execute("SET hardcharger.capture_query_profile = 'off'");
    await connection.query("SELECT 42 AS no_profile_ui_probe");
    await signIn(page, server.admin, server.url);
    await page.getByRole("button", { name: "SQL Monitor", exact: true }).click();
    const table = page.getByTestId("sql-monitor-table");
    await page.getByLabel("Query details", { exact: true }).selectOption("inline");
    await table.getByRole("button", { name: /captured_profile_ui_probe/ }).click();
    const profile = page.getByRole("region", { name: "Captured query profile" });
    await expect(profile.getByTestId("query-profile-plan")).toContainText("UNGROUPED_AGGREGATE");
    await expect(profile).toContainText("query.total_time");
    await expect(profile).toContainText("system.peak_buffer_memory");
    await expect(profile).toContainText("io.total_bytes_read");
    await expect(profile).toContainText("optimizer");
    await expect(profile).toContainText("Current global capture: off");
    const download = page.waitForEvent("download");
    await profile.getByRole("button", { name: "Download profile JSON" }).click();
    const raw = readFileSync(await (await download).path(), "utf8");
    expect((JSON.parse(raw) as { query: { sql: string } }).query.sql).toBe(sql);
    const counted = await connection.query(
      `SELECT count(*) AS n FROM _hardcharger_instr.execution_details WHERE sql_text = '${sql}'`,
    );
    expect(counted.getChildAt(0)!.get(0)).toBe(1n);
    const artifactDir = path.resolve("../desktop/artifacts/sql-monitor");
    mkdirSync(artifactDir, { recursive: true });
    await page.getByRole("button", { name: "Pause", exact: true }).click();
    await profile.scrollIntoViewIfNeeded();
    await page.screenshot({
      path: path.join(artifactDir, `query-profile-${testInfo.project.name}.png`),
      fullPage: true,
    });
    await table.getByRole("button", { name: /no_profile_ui_probe/ }).click();
    await expect(profile).toContainText("No profile was captured for this execution");
    await expect(profile.getByRole("button", { name: "Download profile JSON" })).toHaveCount(0);
  } finally {
    await connection.close();
    await page.goto("about:blank");
    await server.stop();
  }
});

test("status icons animate executing queries and the display preference survives reload", async ({ page }) => {
  expectProblem(page, {
    console:
      /ERR_INCOMPLETE_CHUNKED_ENCODING|Failed to load resource: (The network connection was lost|Connection terminated unexpectedly)/,
    required: false,
  });
  const server = await startOwnServer(["--enable-instrumentation"]);
  try {
    await signIn(page, server.admin, server.url);
    await runSql(page, "SELECT count(*) AS animated_status_probe FROM range(10000000000) a, range(1000) b");
    await expect(page.getByTestId("cancel-button")).toBeVisible();
    await page.getByRole("button", { name: "SQL Monitor", exact: true }).click();
    const table = page.getByTestId("sql-monitor-table");
    const icon = table.getByRole("img", { name: "Executing", exact: true });
    await expect(icon).toBeVisible();
    await expect(icon).toHaveCSS("animation-name", "monitor-spin");
    await expect(icon).toHaveCSS("animation-duration", "1s");
    await page.getByLabel("Status display").selectOption("descriptions");
    await expect(table.locator(".monitor-status-executing")).toHaveText("Executing");
    await expect(table.locator(".monitor-status-executing svg")).toHaveCSS("animation-name", "monitor-spin");
    await page.getByRole("button", { name: "Query", exact: true }).click();
    await page.getByTestId("cancel-button").click();
    await expect(page.getByTestId("results-status")).toContainText("Cancelled after");
    await page.getByRole("button", { name: "SQL Monitor", exact: true }).click();
    await page.reload();
    await expect(page.getByLabel("Status display")).toHaveValue("descriptions");
    await page.getByLabel("Status display").selectOption("icons");
    await page.reload();
    await expect(page.getByLabel("Status display")).toHaveValue("icons");
  } finally {
    await page.goto("about:blank");
    await server.stop();
  }
});

test("query tags control independent Monitor categories and search", async ({ page }) => {
  const server = await startOwnServer(["--enable-instrumentation"]);
  const connection = await connect({ url: `${server.url}/chargewire`, ...server.admin, resultPartitions: 1 });
  try {
    for (const [name, queryTag] of [
      ["qol_plain", { job: "nightly-qol" }],
      ["qol_internal", { internal: true }],
      ["qol_monitor", { monitoring: true }],
      ["qol_both", { internal: true, monitoring: true }],
    ] as const)
      await connection.query(`SELECT 1 AS ${name}`, undefined, { queryTag });
    await signIn(page, server.admin, server.url);
    await page.getByRole("button", { name: "SQL Monitor", exact: true }).click();
    const table = page.getByTestId("sql-monitor-table");
    const visible = async (internal: boolean, monitoring: boolean, both: boolean) => {
      for (const [name, show] of [
        ["qol_plain", true],
        ["qol_internal", internal],
        ["qol_monitor", monitoring],
        ["qol_both", both],
      ] as const)
        await expect(table.getByRole("button", { name: `SELECT 1 AS ${name}`, exact: true })).toHaveCount(show ? 1 : 0);
    };
    await visible(false, false, false);
    await page.getByLabel("Include internal queries").check();
    await visible(true, false, true);
    await page.getByLabel("Include monitor queries").check();
    await visible(true, true, true);
    await page.getByLabel("Include internal queries").uncheck();
    await visible(false, true, true);
    await page.getByLabel("Include monitor queries").uncheck();
    await visible(false, false, false);
    await page.getByLabel("Filter monitored queries").fill("nightly-qol");
    await expect(table.locator("tbody tr")).toHaveCount(1);
    await table.getByText("Query tags", { exact: true }).click();
    await expect(table).toContainText('"job":"nightly-qol"');
  } finally {
    await connection.close();
    await server.stop();
  }
});
