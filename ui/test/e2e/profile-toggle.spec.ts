// The editor's Profile control sets hardcharger.capture_query_profile on the tab's session:
// Standard gives the next statement a profile in SQL Monitor (and its timeline a bar that opens
// it), Off gives none, and a read-only session (which refuses the SET) shows no control.
import { connect } from "@gizmodata/chargewire";
import path from "node:path";
import type { Page } from "@playwright/test";

import { activeTab, expect, expectProblem, runDone, runSql, signIn, test, watchPage } from "./fixtures.ts";
import { startOwnServer } from "./harness.ts";

// Screenshots for review go where HARDCHARGER_UI_TEST_SHOTS says, else the test's output.
const shot = (name: string, fallback: string) =>
  process.env["HARDCHARGER_UI_TEST_SHOTS"] ? path.join(process.env["HARDCHARGER_UI_TEST_SHOTS"], name) : fallback;

async function openDetails(page: Page) {
  const opened = page.waitForEvent("popup");
  await activeTab(page).getByRole("link", { name: "SQL details" }).click();
  const details = await opened;
  return { details, check: await watchPage(details) };
}

test("Profile: Standard gives the next statement a profile and a timeline bar; Off gives none", async ({
  page,
}, testInfo) => {
  test.setTimeout(120_000);
  const server = await startOwnServer(["--enable-instrumentation"]);
  const conn = await connect({ url: `${server.url}/chargewire`, ...server.admin });
  try {
    // The read-only SET at the end is refused, either at once (403 on the POST) or in the
    // statement's document (a 200), depending on timing; both watchers of the page allow it.
    const readOnlyRefusal = { status: 403, url: /\/chargewire\/v1\/sessions\/[^/]+\/statements$/, required: false };
    expectProblem(page, readOnlyRefusal);
    await signIn(page, server.admin, server.url);
    const check = await watchPage(page);
    expectProblem(page, readOnlyRefusal);
    const tab = activeTab(page);
    const profile = tab.getByLabel("Query profile", { exact: true });
    // The server's default before the tab has a session.
    await expect(profile).toHaveValue("off");
    await page.screenshot({ path: shot("profile-toolbar.png", testInfo.outputPath("profile-toolbar.png")) });

    // Chosen before the session opens: set on it when it does.
    await expect(profile).toBeEnabled();
    await profile.selectOption("standard");
    await expect(profile).toHaveValue("standard");
    await runDone(page, "SELECT sum(i) AS profile_toggle_on FROM range(100000) t(i)");
    await expect(profile).toHaveValue("standard");
    const on = await openDetails(page);
    await expect(on.details.getByRole("region", { name: "Statement details" })).toContainText("profile_toggle_on");
    await expect(on.details.getByTestId("query-profile-plan")).toContainText("UNGROUPED_AGGREGATE");
    const timeline = on.details.getByRole("region", { name: "Query timeline" });
    await expect(timeline.getByRole("button", { name: /^Open profile for / }).first()).toBeVisible();
    on.check();
    await on.details.close();

    // Off on the open session: the next statement has no profile.
    await expect(profile).toBeEnabled();
    await profile.selectOption("off");
    await expect(profile).toHaveValue("off");
    await runDone(page, "SELECT 42 AS profile_toggle_off");
    await expect(profile).toHaveValue("off");
    const off = await openDetails(page);
    await expect(off.details.getByRole("region", { name: "Statement details" })).toContainText("profile_toggle_off");
    await expect(off.details.getByRole("region", { name: "Captured query profile" })).toContainText(
      "No profile was captured",
    );
    off.check();
    await off.details.close();

    // The server agrees: one statement with a profile, one without.
    const rows = await conn.query(
      "SELECT sql_text, query_profile IS NOT NULL AS profiled FROM _hardcharger_instr.execution_details " +
        "WHERE sql_text LIKE 'SELECT%AS profile_toggle_%' ORDER BY sql_text",
    );
    expect([...rows].map((r) => (r as { toJSON(): Record<string, unknown> }).toJSON()["profiled"])).toEqual([
      false,
      true,
    ]);

    // A SET in the tab's SQL shows in the control.
    await runDone(page, "SET hardcharger.capture_query_profile = 'detailed'");
    await expect(profile).toHaveValue("detailed");

    // Read-only: the server refuses the SET there, so the control goes.
    const readOnly = tab.getByRole("checkbox", { name: "Read-only", exact: true });
    await readOnly.click();
    await expect(readOnly).toBeChecked();
    await expect(profile).toHaveCount(0);
    // The server refuses the SET there (settings.cc CheckReadOnlySetting, SQLSTATE 25006).
    await runSql(page, "SET hardcharger.capture_query_profile = 'standard'");
    await expect(tab.getByTestId("query-error")).toContainText("not allowed in a read-only session");
    check();
  } finally {
    await conn.close();
    await page.goto("about:blank");
    await server.stop();
  }
});
