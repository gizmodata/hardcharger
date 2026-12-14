import { describe, expect, it } from "vitest";

import { distributionStages, distributionSummary, monitorSql, parseDistribution } from "../../src/lib/sqlMonitor";

describe("distributed statements in the SQL Monitor", () => {
  it("reads the server's distribution record and says what it did", () => {
    const text = JSON.stringify({
      plan: "fragments",
      nodes: 2,
      state: "merging",
      started_at: "2026-11-04T03:00:00Z",
      fragments: [
        { node: "node-a", url: "https://a:31339", state: "succeeded", rows: 5, duration_ms: 12 },
        { node: "node-b", url: "https://b:31339", state: "succeeded", rows: 5, duration_ms: 15, retried_on: "node-a" },
      ],
    });
    const distribution = parseDistribution(text)!;
    expect(distribution.nodes).toBe(2);
    expect(distribution.fragments.map((f) => f.node)).toEqual(["node-a", "node-b"]);
    expect(distributionSummary(distribution)).toBe("2 nodes");
    expect(
      distributionSummary({
        ...distribution,
        fragments: [distribution.fragments[0]!, { node: "node-b", state: "failed", error: "x" }],
      }),
    ).toBe("2 nodes · 1 failed");
    expect(
      distributionSummary({
        ...distribution,
        state: "running",
        fragments: distribution.fragments.map((f) => ({ ...f, state: "running" })),
      }),
    ).toBe("2 nodes · 2 running");
    expect(
      distributionSummary({
        plan: "write",
        nodes: 1,
        state: "registering",
        fragments: [{ node: "node-a", state: "succeeded" }],
      }),
    ).toBe("1 node");
  });
  it("lists a staged statement's stages in order, the statement's own fragments last", () => {
    const distribution = parseDistribution(
      JSON.stringify({
        plan: "staged",
        nodes: 2,
        state: "merging",
        fragments: [
          { node: "node-a", state: "succeeded", rows: 3, stage: "" },
          { node: "node-b", state: "succeeded", rows: 2, stage: "" },
          { node: "node-a", state: "succeeded", rows: 40, stage: "st-1" },
          { node: "node-b", state: "succeeded", rows: 57, stage: "st-1" },
        ],
        stages: [
          { stage: "st-1", state: "merging", nodes: 2, what: "the subquery in WHERE" },
          { stage: "", state: "merging", nodes: 2 },
        ],
      }),
    )!;
    expect(distributionStages(distribution)).toEqual(["st-1", ""]);
    expect(distribution.stages?.map((s) => s.what)).toEqual(["the subquery in WHERE", undefined]);
    expect(distribution.fragments[2]!.stage).toBe("st-1");
    expect(distributionSummary(distribution)).toBe("2 nodes");
    const plain = parseDistribution(
      JSON.stringify({ plan: "fragments", nodes: 1, state: "merging", fragments: [{ node: "a", state: "succeeded" }] }),
    )!;
    expect(distributionStages(plain)).toEqual([]);
  });
  it("keeps a race's outcome: the winner, the head start and how the cluster's side stood", () => {
    const race = {
      plan: "race",
      state: "succeeded",
      nodes: 1,
      winner: "one node",
      cluster_side: "running",
      head_start_ms: 1,
      fragments: [{ node: "n0", state: "cancelled", race: "cluster", won: false }],
    };
    const distribution = parseDistribution(JSON.stringify(race))!;
    expect(distribution.winner).toBe("one node");
    expect(distribution.head_start_ms).toBe(1);
    expect(distribution.cluster_side).toBe("running");
    expect(parseDistribution(JSON.stringify({ ...race, cluster_side: 3 }))!.cluster_side).toBeUndefined();
  });
  it("is nothing for a statement run on one node, or for text that isn't the record", () => {
    expect(parseDistribution(null)).toBeUndefined();
    expect(parseDistribution("")).toBeUndefined();
    expect(parseDistribution("not json")).toBeUndefined();
    expect(parseDistribution('{"plan":"fragments"}')).toBeUndefined();
  });
  it("asks the monitor's query for the record, live and from history alike", () => {
    const sql = monitorSql("instr", "main", 10, false);
    expect(sql.match(/CAST\(distribution AS VARCHAR\) AS distribution/g)).toHaveLength(2);
  });
});
