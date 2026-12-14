import { cleanup, fireEvent, render, screen } from "@testing-library/react";
import { afterEach, expect, it, vi } from "vitest";
import { DistributionDetails } from "../../src/components/DistributionDetails";
import { ExecutionIndicator } from "../../src/components/ExecutionIndicator";
import { InternalSqlDetails } from "../../src/components/InternalSqlDetails";
import { parseDistribution } from "../../src/lib/sqlMonitor";

afterEach(cleanup);
it("replaces an admission wait with the outcome, without inventing worker counts", () => {
  const wait = {
    state: "queued",
    admission: { resource: "memory", node: "worker-b", slots: 1, ahead: 0 },
    fragments: [],
  };
  const view = render(<ExecutionIndicator distribution={JSON.stringify(wait)} cluster />);
  const indicator = screen.getByTestId("execution-indicator");
  expect(indicator.textContent).toBe("Waiting for memory on worker-b");
  const race = { plan: "race", state: "succeeded", nodes: 1, fragments: [{ node: "a", state: "cancelled" }] };
  view.rerender(<ExecutionIndicator distribution={JSON.stringify({ ...race, winner: "one node" })} cluster />);
  expect(indicator.textContent).toBe("This node answered first");
  expect(indicator.title).not.toMatch(/Waiting|distributed/);
  view.rerender(<ExecutionIndicator distribution={JSON.stringify({ ...race, winner: "cluster" })} cluster />);
  expect(indicator.textContent).toBe("Cluster answered first");
});
it("distinguishes distributed, local and missing execution metadata on a cluster member", () => {
  const view = render(<ExecutionIndicator cluster />);
  expect(screen.getByTestId("execution-indicator").textContent).toBe("Execution unknown");
  view.rerender(<ExecutionIndicator distribution={null} cluster />);
  expect(screen.getByTestId("execution-indicator").textContent).toBe("Ran on this node");
  view.rerender(<ExecutionIndicator distribution={JSON.stringify({ nodes: 2, fragments: [] })} cluster />);
  expect(screen.getByTestId("execution-indicator").textContent).toBe("Distributed · 2 nodes");
  view.rerender(<ExecutionIndicator distribution="invalid" cluster />);
  expect(screen.getByTestId("execution-indicator").textContent).toBe("Execution unknown");
});
it("says nothing of where a statement ran on a server in no cluster, as before clustering", () => {
  const view = render(<ExecutionIndicator cluster={false} />);
  expect(screen.queryByTestId("execution-indicator")).toBeNull();
  view.rerender(<ExecutionIndicator distribution={null} cluster={false} />);
  expect(screen.queryByTestId("execution-indicator")).toBeNull();
  // A distributed record (a server that left its cluster since) still says so.
  view.rerender(<ExecutionIndicator distribution={JSON.stringify({ nodes: 2, fragments: [] })} cluster={false} />);
  expect(screen.getByTestId("execution-indicator").textContent).toBe("Distributed · 2 nodes");
});
it("collapses SQL by default and assigns retry SQL to its actual node", () => {
  const distribution = parseDistribution(
    JSON.stringify({
      nodes: 2,
      internal_sql: [{ node: "coordinator", kind: "merge", sql: "SELECT merge" }, null, { node: "bad" }],
      fragments: [
        {
          node: "lost",
          state: "succeeded",
          retried_on: "replacement",
          sql: "SELECT retry",
          retry_original_sql: "SELECT original",
        },
      ],
    }),
  )!;
  expect(distribution.internal_sql).toHaveLength(1);
  render(<InternalSqlDetails distribution={distribution} />);
  const details = screen.getByTestId("internal-sql");
  expect(details.hasAttribute("open")).toBe(false);
  fireEvent.click(details.querySelector("summary")!);
  expect(screen.getByRole("region", { name: "Internal SQL on coordinator" }).textContent).toContain("SELECT merge");
  expect(screen.getByRole("region", { name: "Internal SQL on lost" }).textContent).toContain("SELECT original");
  expect(screen.getByRole("region", { name: "Internal SQL on replacement" }).textContent).toContain("SELECT retry");
});
it("explains older records with no captured SQL", () => {
  render(
    <InternalSqlDetails
      distribution={{ plan: "fragments", nodes: 1, state: "succeeded", fragments: [{ node: "a", state: "succeeded" }] }}
    />,
  );
  expect(screen.getByText(/SQL was not recorded/)).toBeTruthy();
});

it("opens the dispatched worker statement after a retry and leaves older fragments without a link", () => {
  const open = vi.fn();
  render(
    <DistributionDetails
      onProfile={open}
      distribution={{
        plan: "fragments",
        nodes: 2,
        state: "succeeded",
        fragments: [
          { node: "a", retried_on: "b", state: "succeeded", statement_id: "worker-statement" },
          { node: "legacy", state: "succeeded" },
        ],
      }}
    />,
  );
  fireEvent.click(screen.getByRole("button", { name: "Open statement profile on b" }));
  expect(open).toHaveBeenCalledWith("worker-statement");
  expect(screen.queryByRole("button", { name: /legacy/ })).toBeNull();
});
