import { describe, expect, it } from "vitest";

import { pillView, summarizeMembers, type MemberHealth } from "../../src/lib/clusterHealth";

const member = (node_name: string, alive: boolean, heartbeat_age_seconds: number | null = 1): MemberHealth => ({
  node_name,
  url: `https://${node_name}.internal:31339`,
  alive,
  heartbeat_age_seconds,
});

describe("the header's cluster pill", () => {
  it("counts every node the server lists and says all answer", () => {
    const view = pillView(summarizeMembers([member("node-a", true), member("node-b", true), member("node-c", true)]));
    expect(view).toEqual({ text: "Cluster · 3 of 3 nodes", tone: "ok", title: "All 3 cluster nodes answer." });
  });

  it("is degraded with the count when a node does not answer, and names it in the tooltip", () => {
    const view = pillView(
      summarizeMembers([member("node-a", true), member("node-b", true), member("node-c", false, 31.6)]),
    );
    expect(view.text).toBe("Cluster · 2 of 3 nodes");
    expect(view.tone).toBe("degraded");
    expect(view.title).toBe("node-c has not answered for 32 s. Queries run on the nodes that answer.");
  });

  it("names every missing node, by URL when the server has not learnt its name", () => {
    const health = summarizeMembers([
      member("node-a", true),
      { node_name: "", url: "https://10.0.0.7:31339", alive: false, heartbeat_age_seconds: null },
      member("node-c", false, 600),
    ]);
    expect(health).toEqual({
      alive: 1,
      total: 3,
      missing: ["https://10.0.0.7:31339 has not answered", "node-c has not answered for 10 min"],
    });
  });

  it("shows the live count alone to a user who may not list the members", () => {
    expect(pillView({ alive: 2, missing: [] })).toEqual({
      text: "Cluster · 2 nodes",
      tone: "ok",
      title: "2 cluster nodes answer, this one included.",
    });
  });

  it("says so in words when the server did not answer, and while it checks", () => {
    expect(pillView(null)).toMatchObject({ text: "Cluster · status unavailable", tone: "unknown" });
    expect(pillView(undefined)).toMatchObject({ text: "Cluster", tone: "unknown" });
  });

  it("speaks of one node in the singular", () => {
    expect(pillView(summarizeMembers([member("solo", true)])).text).toBe("Cluster · 1 of 1 node");
  });
});
