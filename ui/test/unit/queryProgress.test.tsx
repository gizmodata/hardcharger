import { render, screen, cleanup } from "@testing-library/react";
import { afterEach, expect, it } from "vitest";
import type { StatementDocument } from "@gizmodata/chargewire";
import { QueryProgress } from "../../src/components/QueryProgress";

afterEach(cleanup);
const doc = (fields: Partial<StatementDocument>) =>
  ({ statement_id: "q1", state: "running", result: null, ...fields }) as StatementDocument;

it("reports the admission wait instead of zero worker tasks", () => {
  const distribution = {
    plan: "staged",
    nodes: 2,
    state: "queued",
    fragments: [],
    admission: { node: "worker-b", resource: "fifo", ahead: 1, slots: 2 },
  };
  render(<QueryProgress rows={0} document={doc({ distribution })} />);
  expect(screen.getByText("Waiting for capacity on worker-b · 1 statement ahead")).toBeTruthy();
  expect(screen.getByRole("progressbar").hasAttribute("value")).toBe(false);
  expect(screen.queryByText(/0 of 0/)).toBeNull();
});

it.each(["one node", "cluster"])("reports the %s race winner while receiving rows", (winner) => {
  const distribution = {
    plan: "race",
    nodes: 1,
    state: "succeeded",
    winner,
    fragments: [{ node: "worker-a", state: winner === "cluster" ? "succeeded" : "cancelled" }],
  };
  render(<QueryProgress rows={1} receiving document={doc({ distribution })} />);
  expect(screen.getByText("Receiving results…")).toBeTruthy();
  expect(
    screen.getByText(winner === "cluster" ? /the cluster answered first/ : /this node alone answered first/),
  ).toBeTruthy();
  expect(screen.getByRole("progressbar").hasAttribute("value")).toBe(false);
  expect(screen.queryByText(/of 1 worker|Distributed query running|Waiting for/)).toBeNull();
});

it("shows unknown progress without inventing a percentage", () => {
  render(<QueryProgress rows={0} document={doc({})} />);
  expect(screen.getByRole("progressbar").hasAttribute("value")).toBe(false);
  expect(screen.queryByText(/estimated/)).toBeNull();
});
it("shows a DuckDB estimate while receiving rows", () => {
  render(<QueryProgress rows={25} receiving document={doc({ progress: { fraction: 0.42 } })} />);
  expect(screen.getByRole("progressbar").getAttribute("value")).toBe("0.42");
  expect(screen.getByText("Receiving results…")).toBeTruthy();
});
it("counts worker tasks across stages without calling them overall query percent", () => {
  render(
    <QueryProgress
      rows={0}
      document={doc({
        progress: { fraction: 0.9 },
        distribution: {
          plan: "staged",
          nodes: 2,
          state: "running",
          fragments: [
            { node: "a", stage: "first", state: "succeeded" },
            { node: "a", stage: "second", state: "running", progress: 0.3 },
            { node: "b", stage: "second", state: "running" },
          ],
        },
      })}
    />,
  );
  expect(screen.getByText(/1 of 3 worker tasks complete/)).toBeTruthy();
  expect(screen.getByRole("progressbar").getAttribute("max")).toBe("3");
  expect(screen.queryByText(/90%/)).toBeNull();
});

it("does not imply the whole query is done when its first named stage finishes", () => {
  render(
    <QueryProgress
      rows={0}
      document={doc({
        distribution: {
          plan: "fragments",
          nodes: 1,
          state: "staging",
          fragments: [{ node: "a", stage: "first", state: "succeeded" }],
        },
      })}
    />,
  );
  expect(screen.getByText("Preparing the next stage…")).toBeTruthy();
  expect(screen.getByText(/1 of 1 worker tasks complete/)).toBeTruthy();
});
