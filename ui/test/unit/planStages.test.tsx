// The plan-based planner's distribution document (server: cluster_placement.cc stage ids,
// engine.cc stage labels): stages the result statement reads itself, each under its own id,
// with a kind, an estimate, the runtime filters it tests and its attempt.
import { cleanup, render, screen } from "@testing-library/react";
import { afterEach, describe, expect, it, vi } from "vitest";
import type { StatementDocument } from "@gizmodata/chargewire";
import { DistributionDetails } from "../../src/components/DistributionDetails";
import { QueryProgress } from "../../src/components/QueryProgress";
import { QueryTimeline } from "../../src/components/QueryTimeline";
import {
  distributionProgress,
  distributionStages,
  monitorTime,
  parseDistribution,
  stageDescription,
  type Distribution,
  type MonitoredQuery,
} from "../../src/lib/sqlMonitor";

vi.mock("../../src/lib/adminConnection", () => ({ useAdminConnection: () => ({ connection: undefined }) }));
afterEach(cleanup);

const at = Date.UTC(2026, 11, 7, 19, 27, 22);
const time = (ms: number) => new Date(at + ms).toISOString().replace("T", " ").replace("Z", "+00");
const plan = (state: string, fragments: Distribution["fragments"]): Distribution =>
  parseDistribution(
    JSON.stringify({
      plan: "staged",
      planner: "plan",
      nodes: 3,
      state,
      started_at: time(0),
      fragments,
      stages: [
        // Out of order by id on purpose: s10 sorts before s2, and the filter ran first.
        {
          stage: "st-x-s10",
          what: "partial AGGREGATE",
          kind: "gather",
          state: "merging",
          nodes: 3,
          estimated_rows: 3,
          started_at: time(40),
          finished_at: time(80),
        },
        {
          stage: "st-x-rf0",
          what: "runtime filter of GET",
          kind: "runtime filter",
          on_nodes: false,
          state: "merging",
          nodes: 1,
          started_at: time(0),
          finished_at: time(10),
        },
        {
          stage: "st-x-s2",
          what: "GET",
          kind: "gather",
          filters: ["st-x-rf0"],
          attempt: 2,
          state: "merging",
          nodes: 3,
          started_at: time(10),
          finished_at: time(40),
        },
      ],
    }),
  )!;
const fragments = (states: string[]): Distribution["fragments"] => [
  { node: "node-a", stage: "st-x-rf0", state: "succeeded", rows: 1 },
  ...["node-a", "node-b", "node-c"].map((node, i) => ({
    node,
    stage: "st-x-s2",
    state: states[i] ?? "succeeded",
    rows: 100,
    arrow_bytes: 1000,
    statement_id: `q_s2_${node}`,
  })),
  ...["node-a", "node-b", "node-c"].map((node) => ({
    node,
    stage: "st-x-s10",
    state: "succeeded",
    rows: 1,
    statement_id: `q_s10_${node}`,
  })),
];

describe("plan-based stages", () => {
  it("reads the server's times and orders stages by when they started", () => {
    expect(monitorTime("2026-12-07 19:27:22.920059+00")).toBe(Date.UTC(2026, 11, 7, 19, 27, 22, 920.059));
    expect(monitorTime("not a time")).toBeUndefined();
    const d = plan("merging", fragments([]));
    expect(distributionStages(d)).toEqual(["st-x-rf0", "st-x-s2", "st-x-s10"]);
    expect(stageDescription(d, "st-x-s2")).toBe("stage 2: GET (gather, tests 1 runtime filter, attempt 2)");
    expect(stageDescription(d, "st-x-rf0")).toBe("stage 1: runtime filter of GET (runtime filter, on the asking node)");
  });

  it("counts running fragments by their estimate", () => {
    const d = plan("running", fragments(["running", "succeeded", "queued"]));
    d.fragments[1]!.progress = 0.5;
    expect(distributionProgress(d)).toBeCloseTo((5 + 0.5) / 7);
    expect(distributionProgress({ ...d, fragments: [] })).toBeUndefined();
  });

  it("says the result is merging, not that a next stage is coming, once the server says so", () => {
    const doc = (distribution: Distribution) =>
      ({ statement_id: "q1", state: "running", result: null, distribution }) as unknown as StatementDocument;
    const view = render(<QueryProgress rows={0} document={doc(plan("merging", fragments([])))} />);
    expect(screen.getByText("Merging / receiving results…")).toBeTruthy();
    expect(screen.getByText(/7 of 7 worker tasks complete.* 3 of 3 stages done/)).toBeTruthy();
    const running = plan("running", fragments(["running", "succeeded", "succeeded"]));
    running.fragments[1]!.progress = 0.25;
    running.stages![2]!.state = "running";
    view.rerender(<QueryProgress rows={0} document={doc(running)} />);
    expect(screen.getByText("Distributed query running…")).toBeTruthy();
    expect(screen.getByRole("progressbar").getAttribute("value")).toBe("6.25");
    expect(screen.getByText(/2 of 3 stages done/)).toBeTruthy();
    // An older server's staged document still waits for its statement's own fragments.
    view.rerender(
      <QueryProgress
        rows={0}
        document={doc({
          plan: "staged",
          nodes: 1,
          state: "staging",
          fragments: [{ node: "a", stage: "first", state: "succeeded" }],
        })}
      />,
    );
    expect(screen.getByText("Preparing the next stage…")).toBeTruthy();
  });

  it("shows a race's winner", () => {
    const d = { ...plan("succeeded", fragments([])), winner: "cluster", head_start_ms: 250 };
    render(<QueryProgress rows={0} document={{ statement_id: "q", state: "running", distribution: d }} />);
    expect(screen.getByText("Race: the cluster answered first (head start 250 ms).")).toBeTruthy();
  });

  it("lists fragments in stage order and shows exchange bytes only when a stage reports them", () => {
    const d = plan("merging", fragments([]));
    const view = render(<DistributionDetails distribution={d} />);
    const table = screen.getByRole("table", { name: "Distributed fragments" });
    expect(table.textContent).not.toContain("Sent");
    const firstCells = [...table.querySelectorAll("tbody tr td:first-child")].map((c) => c.textContent);
    expect(firstCells[0]).toMatch(/^stage 1: runtime filter/);
    expect(firstCells[1]).toMatch(/^stage 2: GET/);
    expect(firstCells.at(-1)).toMatch(/^stage 3: partial AGGREGATE/);
    expect(table.querySelector("caption")?.textContent).toContain("3 stages ·");
    const exchange = {
      ...d,
      fragments: d.fragments.map((f, i) =>
        i === 1 ? { ...f, bytes_sent: 2048, send_ms: 12, bytes_received: 4096 } : f,
      ),
    };
    view.rerender(<DistributionDetails distribution={exchange} />);
    expect(table.textContent).toContain("2,048 B in 12 ms");
    expect(table.textContent).toContain("4,096 B");
  });

  it("puts every stage on the query's timeline, the filter apart", () => {
    const query = {
      execution_id: "q_parent",
      statement_id: "q_parent",
      session_id: "s",
      username: "admin",
      sql_text: "SELECT 1",
      status: "success",
      error_message: null,
      cancel_reason: null,
      rows_fetched: 1n,
      enqueue_time: at,
      execution_start_time: at,
      execution_end_time: at + 90,
      fetch_start_time: at + 90,
      fetch_end_time: at + 95,
      cursor_close_time: at + 100,
      distribution: null,
    } as MonitoredQuery;
    const d = plan("merging", fragments([]));
    d.fragments[1]!.retried_on = "node-c";
    render(<QueryTimeline query={query} distribution={d} now={at + 1000} server="" openProfile={() => {}} />);
    const stages = screen.getByTestId("timeline-stages");
    const bars = [...stages.querySelectorAll(".timeline-bar")] as HTMLElement[];
    expect(bars.map((b) => [b.style.left, b.style.width])).toEqual([
      ["0%", "10%"],
      ["10%", "30%"],
      ["40%", "40%"],
    ]);
    expect(bars[0]!.classList.contains("filter")).toBe(true);
    expect(bars[1]!.getAttribute("aria-label")).toMatch(
      /stage 2: GET .* · 2 nodes · 300 rows · 3,000 Arrow bytes · retried · merging/,
    );
    // Worker statements are labelled by their stage too.
    const labels = [...document.querySelectorAll(".timeline-task .timeline-label")].map((l) => l.textContent);
    expect(labels.filter((l) => /stage 3: partial AGGREGATE/.test(l ?? "")).length).toBe(3);
  });
});
