import { connect } from "@gizmodata/chargewire";

import { expect, expectProblem, gridRows, runDone, signIn, test } from "./fixtures.ts";
import { startIdleServer, startOwnServer } from "./harness.ts";

test("configuration edits the current editor session, respects overrides, and resets global to startup", async ({
  page,
}, testInfo) => {
  const server = await startOwnServer(["--query-timeout-seconds", "21"]);
  try {
    await signIn(page, server.admin, server.url);
    await runDone(page, "SELECT HARDCHARGER_CURRENT_SESSION() AS s");
    const id = (await gridRows(page))[1]![0]!;
    await page.getByRole("button", { name: "Server Configuration", exact: true }).click();
    await expect(page.getByTestId("settings-session-id")).toHaveText(id);
    await page.getByLabel("Filter server settings").fill("query_timeout");
    const row = page.locator('tr[data-setting="hardcharger.query_timeout"]');
    await expect(row.getByTestId("setting-session-value")).toContainText("21");
    await row.getByRole("button", { name: "Edit session hardcharger.query_timeout", exact: true }).click();
    await page.getByLabel("New setting value").fill("42");
    await page.getByRole("button", { name: "Apply change", exact: true }).click();
    await expect(row.getByTestId("setting-session-value")).toContainText("42");
    await expect(row.getByTestId("setting-session-value")).toContainText("Session override");
    await row.getByRole("button", { name: "Edit global hardcharger.query_timeout", exact: true }).click();
    await page.getByLabel("New setting value").fill("90");
    await page.getByRole("button", { name: "Apply change", exact: true }).click();
    await expect(row.getByTestId("setting-global-value")).toContainText("90");
    await expect(row.getByTestId("setting-session-value")).toContainText("42");
    await row.getByRole("button", { name: "Edit session hardcharger.query_timeout", exact: true }).click();
    await page.getByRole("button", { name: "Reset session override", exact: true }).click();
    await expect(row.getByTestId("setting-session-value")).toContainText("90");
    await expect(row.getByTestId("setting-session-value")).toContainText("Inherited");
    await row.getByRole("button", { name: "Edit global hardcharger.query_timeout", exact: true }).click();
    await page.getByRole("button", { name: "Reset to startup value", exact: true }).click();
    await expect(row.getByTestId("setting-global-value")).toContainText("21");
    await expect(row.getByTestId("setting-session-value")).toContainText("21");
    await page.screenshot({
      path: `../desktop/artifacts/sql-monitor/configuration-editable-${testInfo.project.name}.png`,
      fullPage: true,
    });
    await page.getByLabel("Filter server settings").fill("enable_instrumentation");
    const startup = page.locator('tr[data-setting="hardcharger.enable_instrumentation"]');
    await expect(startup).toContainText("restart required");
    await expect(startup.getByRole("button")).toHaveCount(0);
    await page.getByRole("button", { name: "Query", exact: true }).click();
    await runDone(page, "SELECT value FROM hardcharger_settings() WHERE name = 'hardcharger.query_timeout'");
    expect((await gridRows(page))[1]).toEqual(["21"]);
  } finally {
    await page.goto("about:blank");
    await server.stop();
  }
});

test("an administrator enables profiling for the current editor session from configuration", async ({ page }) => {
  const server = await startOwnServer(["--enable-instrumentation"]);
  try {
    await signIn(page, server.admin, server.url);
    await runDone(page, "SELECT 1");
    await page.getByRole("button", { name: "Server Configuration", exact: true }).click();
    await page.getByLabel("Filter server settings").fill("capture_query_profile");
    const row = page.locator('tr[data-setting="hardcharger.capture_query_profile"]');
    await row.getByRole("button", { name: "Edit session hardcharger.capture_query_profile", exact: true }).click();
    await page.getByLabel("New setting value").selectOption("detailed");
    await page.getByRole("button", { name: "Apply change", exact: true }).click();
    await expect(row.getByTestId("setting-session-value")).toContainText("detailed");
    await expect(row.getByTestId("setting-global-value")).toContainText("off");
    await page.getByRole("button", { name: "Query", exact: true }).click();
    await runDone(page, "SELECT sum(i) AS configured_profile_probe FROM range(10000) t(i)");
    await page.getByRole("button", { name: "SQL Monitor", exact: true }).click();
    await page.getByLabel("Query details", { exact: true }).selectOption("inline");
    await page
      .getByTestId("sql-monitor-table")
      .getByRole("button", { name: /SELECT sum\(i\) AS configured_profile_probe/ })
      .click();
    await expect(page.getByTestId("query-profile-plan")).toContainText("UNGROUPED_AGGREGATE");
  } finally {
    await page.goto("about:blank");
    await server.stop();
  }
});

test("configuration says when the editor tab's session has ended and shows the workspace session until the next run", async ({
  page,
}) => {
  // The tab's next run finds its session gone (404 session_not_found) and starts a new one;
  // the page's own sessions are replaced the same way.
  expectProblem(page, { status: 404, url: /\/statements$/, required: false });
  expectProblem(page, { status: 404, url: /\/chargewire\/v1\/sessions\/s_[A-Za-z0-9]+(\/.*)?$/, required: false });
  // Sessions end after 3 s idle (the server's sweep runs every 5 s), as the tab's did after 15
  // minutes in the bug report.
  const server = await startIdleServer(3);
  const admin = await connect({ url: server.url, ...server.admin });
  try {
    await signIn(page, server.admin, server.url);
    await runDone(page, "SELECT HARDCHARGER_CURRENT_SESSION() AS s");
    const first = (await gridRows(page))[1]![0]!;
    const configuration = page.getByRole("button", { name: "Server Configuration", exact: true });
    await configuration.click();
    await expect(page.getByTestId("settings-session-id")).toHaveText(first);
    const choice = page.getByLabel("Settings session");
    await expect(choice).toHaveValue("editor");

    // The server ends the tab's session; the tab doesn't know until its next run.
    await expect
      .poll(
        async () => {
          const t = await admin.query(
            "SELECT count(*)::INTEGER AS n FROM hardcharger_sessions() WHERE session_id = ?",
            [first],
          );
          return Number(t.get(0)!.toJSON()["n"]);
        },
        { timeout: 30_000, intervals: [500] },
      )
      .toBe(0);
    await page.getByRole("button", { name: "Refresh", exact: true }).click();

    // A plain notice, not the engine's "not found" error, and the workspace session instead.
    await expect(page.getByTestId("editor-session-ended")).toContainText(`(${first}) has ended on the server`);
    await expect(page.getByText("Cannot read the selected session")).toHaveCount(0);
    await expect(choice.locator("option")).toHaveText(["Workspace session"]);
    await expect(page.getByTestId("settings-session-id")).not.toHaveText(first);
    await page.getByLabel("Filter server settings").fill("query_timeout");
    const row = page.locator('tr[data-setting="hardcharger.query_timeout"]');
    await expect(row.getByTestId("setting-session-value")).toContainText("Inherited");
    await expect(
      row.getByRole("button", { name: "Edit session hardcharger.query_timeout", exact: true }),
    ).toBeEnabled();

    // The tab's next run starts a new session, and the page offers that one again.
    await page.getByRole("button", { name: "Query", exact: true }).click();
    await runDone(page, "SELECT HARDCHARGER_CURRENT_SESSION() AS s");
    const second = (await gridRows(page))[1]![0]!;
    expect(second).not.toBe(first);
    await configuration.click();
    await expect(page.getByTestId("settings-session-id")).toHaveText(second);
    await expect(choice).toHaveValue("editor");
    await expect(page.getByTestId("editor-session-ended")).toHaveCount(0);
  } finally {
    await admin.close();
    await page.goto("about:blank");
    await server.stop();
  }
});
