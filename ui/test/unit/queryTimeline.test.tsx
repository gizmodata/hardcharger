import { afterEach, expect, it, vi } from "vitest";
import { cleanup, fireEvent, render, screen, waitFor } from "@testing-library/react";
import { QueryTimeline } from "../../src/components/QueryTimeline";
import type { MonitoredQuery } from "../../src/lib/sqlMonitor";

const at = Date.UTC(2026, 11, 4);
const query: MonitoredQuery = {
  execution_id: "q_parent",
  statement_id: "q_parent",
  session_id: "s_parent",
  username: "admin",
  sql_text: "SELECT 42",
  status: "success",
  error_message: null,
  cancel_reason: null,
  rows_fetched: 1n,
  enqueue_time: at,
  execution_start_time: at + 8,
  execution_end_time: at + 80,
  fetch_start_time: at + 80,
  fetch_end_time: at + 95,
  cursor_close_time: at + 100,
  distribution: null,
};
const connection: { query: (sql: string) => Promise<unknown> } = {
  query: async (sql: string) => {
    const row = sql.includes(" AS started")
      ? { statement_id: "q_child", started: at + 20, ended: at + 70 }
      : sql.includes(" AS catalog")
        ? { catalog: "telemetry", schema: "main" }
        : {
            profile: JSON.stringify({
              operator: [{ type: "HASH_JOIN", first_start_us: (at + 25) * 1000, last_end_us: (at + 40) * 1000 }],
            }),
          };
    return { numRows: 1, get: () => ({ toJSON: () => row }) };
  },
};
vi.mock("../../src/lib/adminConnection", () => ({ useAdminConnection: () => ({ connection }) }));
afterEach(cleanup);

it("aligns worker statements and expanded operators to the coordinator's enqueue time", async () => {
  const open = vi.fn();
  render(
    <QueryTimeline
      query={query}
      now={at + 10_000}
      server=""
      distribution={{
        plan: "split",
        state: "succeeded",
        nodes: 1,
        fragments: [{ node: "node-1", statement_id: "q_child", state: "succeeded", stage: "" }],
      }}
      openProfile={open}
    />,
  );
  const worker = await screen.findByRole("button", { name: "Open profile for node-1 · Final fragment" });
  expect([worker.style.left, worker.style.width]).toEqual(["20%", "50%"]);
  fireEvent.click(worker);
  expect(open).toHaveBeenCalledWith("q_child");
  const timeline = screen.getByRole("region", { name: "Query timeline" });
  await waitFor(() => expect(timeline.getAttribute("aria-busy")).toBe("false"));
  // This capture has operator timestamps: each statement offers its operator spans.
  expect(timeline.textContent).toContain("Expand a statement for operator spans");
  expect(screen.getByRole("button", { name: /▸ Whole query/ })).toBeTruthy();
  fireEvent.click(screen.getByRole("button", { name: /▸ Final fragment/ }));
  const join = await screen.findByTitle(/HASH_JOIN · start 25 ms · end 40 ms/);
  expect([join.style.left, join.style.width]).toEqual(["25%", "15%"]);
});

it("says plainly when a node records no timings, never querying a catalog built from nulls", async () => {
  // node-2 runs without instrumentation: its catalog and schema come back NULL.
  const asked: string[] = [];
  connection.query = async (sql: string) => {
    asked.push(sql);
    const off = sql.includes("'node-2')");
    const row = sql.includes(" AS started")
      ? { statement_id: "q_one", started: at + 20, ended: at + 70 }
      : sql.includes(" AS catalog")
        ? off
          ? { enabled: false, catalog: null, schema: null }
          : { enabled: true, catalog: "telemetry", schema: "main" }
        : { profile: null };
    return { numRows: 1, get: () => ({ toJSON: () => row }) };
  };
  render(
    <QueryTimeline
      query={query}
      now={at + 10_000}
      server=""
      distribution={{
        plan: "split",
        state: "succeeded",
        nodes: 2,
        fragments: [
          { node: "node-1", statement_id: "q_one", state: "succeeded", stage: "" },
          { node: "node-2", statement_id: "q_two", state: "succeeded", stage: "" },
        ],
      }}
      openProfile={vi.fn()}
    />,
  );
  expect(await screen.findByRole("button", { name: "Open profile for node-1 · Final fragment" })).toBeTruthy();
  const note = await screen.findByRole("note");
  expect(note.textContent).toBe(
    "node-2 records no timings: instrumentation is off on that node. Turn on enable_instrumentation there to see its statements on this timeline.",
  );
  expect(screen.getByText("Not recorded")).toBeTruthy();
  // No statement has operator spans (node-1 captured no profile, node-2 records none): nothing to expand.
  const timeline = screen.getByRole("region", { name: "Query timeline" });
  await waitFor(() => expect(timeline.getAttribute("aria-busy")).toBe("false"));
  expect(screen.queryAllByRole("button", { name: /^[▸▾]/ })).toHaveLength(0);
  expect(timeline.textContent).not.toContain("Expand a statement");
  expect(document.body.textContent).not.toMatch(/null/i);
  expect(asked.some((sql) => sql.includes('"null"'))).toBe(false);
  expect(asked.filter((sql) => sql.includes("execution_details")).every((sql) => sql.includes('"telemetry"'))).toBe(
    true,
  );
});

it("offers no operator spans for a capture without operator timestamps", async () => {
  connection.query = async (sql: string) => {
    const row = sql.includes(" AS started")
      ? { statement_id: "q_child", started: at + 20, ended: at + 70 }
      : sql.includes(" AS catalog")
        ? { enabled: true, catalog: "telemetry", schema: "main" }
        : { profile: JSON.stringify({ operator: [{ type: "HASH_JOIN", operator_timing: 0.01 }] }) };
    return { numRows: 1, get: () => ({ toJSON: () => row }) };
  };
  render(
    <QueryTimeline
      query={query}
      now={at + 10_000}
      server=""
      distribution={{
        plan: "split",
        state: "succeeded",
        nodes: 1,
        fragments: [{ node: "node-1", statement_id: "q_child", state: "succeeded", stage: "" }],
      }}
      openProfile={vi.fn()}
    />,
  );
  expect(await screen.findByRole("button", { name: "Open profile for node-1 · Final fragment" })).toBeTruthy();
  const timeline = screen.getByRole("region", { name: "Query timeline" });
  await waitFor(() => expect(timeline.getAttribute("aria-busy")).toBe("false"));
  expect(screen.queryAllByRole("button", { name: /^[▸▾]/ })).toHaveLength(0);
  expect(timeline.textContent).not.toContain("Expand a statement");
  expect(timeline.textContent).toContain("Select a bar to open its profile.");
  expect(screen.getByText("Final fragment")).toBeTruthy();
});

it("says when a statement's operator timestamps could not be read", async () => {
  connection.query = async (sql: string) => {
    if (!sql.includes(" AS started") && !sql.includes(" AS catalog")) throw new Error("node-1 is unreachable");
    const row = sql.includes(" AS started")
      ? { statement_id: "q_child", started: at + 20, ended: at + 70 }
      : { enabled: true, catalog: "telemetry", schema: "main" };
    return { numRows: 1, get: () => ({ toJSON: () => row }) };
  };
  render(
    <QueryTimeline
      query={query}
      now={at + 10_000}
      server=""
      distribution={{
        plan: "split",
        state: "succeeded",
        nodes: 1,
        fragments: [{ node: "node-1", statement_id: "q_child", state: "succeeded", stage: "" }],
      }}
      openProfile={vi.fn()}
    />,
  );
  const said = await screen.findAllByText("Operator timestamps unavailable: node-1 is unreachable");
  expect(said.every((s) => s.getAttribute("role") === "status")).toBe(true);
  expect(screen.queryAllByRole("button", { name: /^[▸▾]/ })).toHaveLength(0);
});
