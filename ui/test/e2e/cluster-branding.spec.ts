// One product on one node or many: a server in no cluster looks as it did before clustering
// (no Cluster page, pill or Distribution control, "This server"); a cluster member shows the
// Cluster tab, "This cluster", the Distribution control and a header pill counting the nodes
// that answer, amber with the missing node named when one stops.
import { connect } from "@gizmodata/chargewire";
import { randomBytes } from "node:crypto";
import { mkdtempSync, rmSync } from "node:fs";
import os from "node:os";
import path from "node:path";

import { activeTab, expect, runDone, signIn, test } from "./fixtures.ts";
import { freePort, startOwnServer } from "./harness.ts";

const shots = process.env["HARDCHARGER_UI_TEST_SHOTS"];

test("a server in no cluster shows no Cluster tab, pill or Distribution control", async ({ page, harness }) => {
  await signIn(page, harness.admin);
  await expect(page).toHaveTitle("Hardcharger™");
  await expect(page.locator(".header-brand")).not.toContainText(/distributed/i);
  await expect(page.getByRole("treeitem", { name: "This server", exact: true })).toBeVisible();
  await expect(page.getByRole("navigation", { name: "Pages" }).getByRole("button")).toHaveText([
    "Query",
    "Sessions",
    "SQL Monitor",
    "Server Configuration",
    "API",
  ]);
  await expect(page.getByTestId("header-cluster")).toHaveCount(0);
  await expect(activeTab(page).getByLabel("Distribution mode")).toHaveCount(0);
  await expect(activeTab(page).getByTestId("cluster-availability")).toHaveCount(0);
  // A statement says nothing of where it ran.
  await runDone(page, "SELECT 42 AS single_node_probe");
  await expect(activeTab(page).getByTestId("execution-indicator")).toHaveCount(0);
  if (shots) await page.screenshot({ path: `${shots}/single-node-${test.info().project.name}.png` });
  // The Cluster page's address is no page here, as before clustering.
  await page.goto("/ui/cluster");
  await expect(page.getByRole("heading", { name: "No such page" })).toBeVisible();
  // A user sees the same.
  await page.goto("/ui/");
  await page.getByRole("button", { name: "Sign out", exact: true }).click();
  await signIn(page, harness.user);
  await expect(page.getByRole("button", { name: "Cluster", exact: true })).toHaveCount(0);
  await expect(page.getByTestId("header-cluster")).toHaveCount(0);
});

test("a cluster member's pill counts the nodes and names one that stops", async ({ page }) => {
  test.setTimeout(120_000);
  const clusterId = "6a1b2c3d-7f0e-4c9f-9a7e-2f0c7a5a1d22";
  const secret = randomBytes(32).toString("hex");
  const ports = [await freePort(), await freePort(), await freePort()];
  const names = ["node-a", "node-b", "node-c"];
  const store = mkdtempSync(path.join(os.tmpdir(), "hardcharger-ui-pill-"));
  const node = (i: number) =>
    startOwnServer(
      [
        "--cluster-id",
        clusterId,
        "--cluster-node-name",
        names[i]!,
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
        // node-a has access control, so a user who may not list the members signs in there.
        ...(i === 0 ? ["--rbac-store-uri", `duckdb:${path.join(store, "rbac.duckdb")}`] : []),
      ],
      { HARDCHARGER_SECRET_KEY: secret },
    );
  const nodes = [await node(0), await node(1), await node(2)];
  const stopped = new Set<number>();
  const [a] = nodes;
  const admin = await connect({ url: `${a!.url}/chargewire`, ...a!.admin });
  const user = { username: "pill_reader", password: `pr:${randomBytes(4).toString("hex")}@x` };
  try {
    await admin.execute(`CREATE USER ${user.username} WITH PASSWORD '${user.password}'`);
    await expect
      .poll(
        async () =>
          Number(
            (await admin.query("SELECT count(*) AS n FROM hardcharger_cluster_members() WHERE alive")).get(0)!.toJSON()[
              "n"
            ],
          ),
        { timeout: 30_000 },
      )
      .toBe(3);

    await signIn(page, a!.admin, a!.url);
    await expect(page).toHaveTitle("Hardcharger™");
    await expect(page.locator(".header-brand")).not.toContainText(/distributed/i);
    const pill = page.getByTestId("header-cluster");
    await expect(pill).toHaveText("Cluster · 3 of 3 nodes");
    await expect(pill).toHaveAttribute("data-state", "ok");
    await expect(pill).toHaveAttribute("title", "All 3 cluster nodes answer.");
    // Left of the version.
    const [pillBox, versionBox] = [await pill.boundingBox(), await page.getByTestId("header-version").boundingBox()];
    expect(pillBox!.x + pillBox!.width).toBeLessThanOrEqual(versionBox!.x);
    await expect(page.getByRole("button", { name: "Cluster", exact: true })).toBeVisible();
    await expect(page.getByRole("treeitem", { name: "This cluster", exact: true })).toBeVisible();
    // The header's labels each stay on one line next to the Cluster tab and the pill.
    for (const box of await page.getByRole("navigation", { name: "Pages" }).getByRole("button").all())
      expect((await box.boundingBox())!.height).toBeLessThanOrEqual(32);
    // Before the tab's first statement it runs the server's default, named with its value.
    const mode = activeTab(page).getByLabel("Distribution mode");
    const serverDefault = mode.locator('option[value=""]');
    await expect(mode).toHaveValue("");
    await expect(serverDefault).toHaveText("Server default (Auto)");
    await expect(activeTab(page).getByTestId("cluster-availability")).toHaveText("3 of 3 nodes online");
    if (shots) await page.screenshot({ path: `${shots}/cluster-${test.info().project.name}.png` });

    // The administrator changes the default: the label follows at its next read, and the
    // tab's statements run with it.
    await admin.execute("SET GLOBAL hardcharger.distribution = 'off'");
    await expect(serverDefault).toHaveText("Server default (Off)", { timeout: 15_000 });
    await expect(mode).toHaveValue("");
    await runDone(page, "SELECT 7 AS default_off_probe");
    await expect(activeTab(page).getByTestId("execution-indicator")).toHaveText("Ran on this node");
    await expect(mode).toHaveValue("");
    // A mode chosen here, then back to the server's default (RESET SESSION).
    await mode.selectOption("force");
    await expect(mode).toHaveValue("force");
    await mode.selectOption("");
    await expect(mode).toHaveValue("");
    await expect(serverDefault).toHaveText("Server default (Off)");
    // A mode set by the tab's own SQL shows as that mode, never as the default.
    await runDone(page, "SET hardcharger.distribution = 'auto'");
    await expect(mode).toHaveValue("auto");
    await expect(serverDefault).toHaveText("Server default (Off)");

    await pill.click();
    await expect(page).toHaveURL(/\/cluster$/);
    await expect(page.getByTestId("cluster-nodes-table").locator("tbody tr")).toHaveCount(3);

    await nodes[2]!.stop();
    stopped.add(2);
    await expect(pill).toHaveText("Cluster · 2 of 3 nodes", { timeout: 30_000 });
    await expect(pill).toHaveAttribute("data-state", "degraded");
    await expect(pill).toHaveAttribute("title", /^node-c has not answered( for \d+ s)?\. Queries run on the nodes/);
    await page.getByRole("button", { name: "Query", exact: true }).click();
    await expect(activeTab(page).getByTestId("cluster-availability")).toHaveText("2 of 3 nodes online");
    if (shots) await page.screenshot({ path: `${shots}/degraded-${test.info().project.name}.png` });

    // A user who may not list the members sees the live count alone.
    await page.getByRole("button", { name: "Sign out", exact: true }).click();
    await signIn(page, user, a!.url);
    await expect(pill).toHaveText("Cluster · 2 nodes");
    await expect(activeTab(page).getByTestId("cluster-availability")).toHaveText("2 nodes online");
    // hardcharger.distribution is not an administrator-only setting: a user reads the default too.
    await expect(activeTab(page).getByLabel("Distribution mode").locator('option[value=""]')).toHaveText(
      "Server default (Off)",
    );
    await expect(activeTab(page).getByLabel("Distribution mode")).toHaveValue("");
    await expect(page.getByRole("treeitem", { name: "This cluster", exact: true })).toBeVisible();
    // Monitoring a cluster needs an unrestricted administrator (moved from cluster.spec.ts,
    // whose standalone server no longer has the page).
    await page.getByRole("button", { name: "Cluster", exact: true }).click();
    await expect(page.getByRole("alert").filter({ hasText: "Cannot refresh this server" })).toContainText(
      "administrator privileges",
    );
    await expect(page.getByTestId("cluster-nodes-table")).toHaveCount(0);
  } finally {
    await admin.close();
    await page.goto("about:blank");
    for (const [i, n] of nodes.entries()) if (!stopped.has(i)) await n.stop();
    rmSync(store, { recursive: true, force: true });
  }
});
