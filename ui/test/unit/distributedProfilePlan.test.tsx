import type { Connection } from "@gizmodata/chargewire";
import { cleanup, fireEvent, render, screen, within, waitFor } from "@testing-library/react";
import { afterEach, expect, it, vi } from "vitest";
import { DistributedProfilePlan } from "../../src/components/DistributedProfilePlan";
import type { Distribution } from "../../src/lib/sqlMonitor";

afterEach(cleanup);
it("compares corresponding worker operators on a stable scale and identifies unavailable and different plans", async () => {
  const distribution: Distribution = {
    plan: "staged",
    nodes: 4,
    state: "succeeded",
    fragments: ["a", "b", "c", "d"].map((node) => ({
      node,
      statement_id: "q_" + node,
      stage: "",
      state: "succeeded",
      duration_ms: 100,
      rows: 20,
    })),
  };
  distribution.fragments.push(
    ...distribution.fragments.map((f) => ({ ...f, stage: "exchange", statement_id: f.node + "_exchange" })),
  );
  const query = vi.fn(async (sql: string) => {
    const row = sql.includes("AS enabled")
      ? { enabled: true, catalog: "telemetry", schema: "main" }
      : {
          finished: true,
          profile: sql.includes("q_d")
            ? null
            : JSON.stringify({
                operator: [
                  {
                    type: "RESULT_COLLECTOR",
                    children: [
                      {
                        type: "TABLE_SCAN",
                        extra_info: { Table: sql.includes("q_c") ? "orders" : "customer" },
                        timing: sql.includes("q_a") ? 0 : sql.includes("a_exchange") ? 0.02 : 0.08,
                        intermediate_rows: 20,
                      },
                    ],
                  },
                ],
              }),
        };
    return { get: () => ({ toJSON: () => row }) };
  });
  render(
    <DistributedProfilePlan
      distribution={distribution}
      connection={{ query } as unknown as Connection}
      coordinator={(compare) => <button onClick={compare}>Compare final</button>}
    />,
  );
  const final = screen.getByRole("region", { name: "Final worker fragments" });
  const exchange = screen.getByRole("region", { name: "exchange" });
  await within(final).findByText("d · No profile was captured.");
  await waitFor(() => expect(within(exchange).getAllByRole("img")).toHaveLength(12));
  const root = within(final).getByText("RESULT_COLLECTOR").closest("details")!;
  expect(within(root).getAllByRole("img")).toHaveLength(3);
  const checkboxes = screen.getAllByRole<HTMLInputElement>("checkbox");
  expect(checkboxes).toHaveLength(4);
  expect(checkboxes.every((el) => el.checked)).toBe(true);
  expect(within(final).getByText("Branch · c")).toBeTruthy();
  const group = within(final).getByText("Branch · a, b").closest("details")!;
  expect(within(group).getByRole("img", { name: "a · 0 ms" })).toBeTruthy();
  expect(within(group).getByRole("img", { name: "b · 80 ms" })).toBeTruthy();
  const exchangeStep = within(exchange).getByText("TABLE_SCAN").closest("details")!;
  expect(within(exchangeStep).getAllByRole("img")).toHaveLength(4);
  fireEvent.click(exchangeStep.querySelector("summary")!);
  expect(exchangeStep.open).toBe(true);
  expect(within(exchangeStep.querySelector("dl")!).getByText("20 ms")).toBeTruthy();
  for (const node of ["b", "c", "d"]) fireEvent.click(screen.getByRole("checkbox", { name: node }));
  expect(within(exchangeStep).getAllByRole("img")).toHaveLength(1);
  const view = screen.getByLabelText<HTMLSelectElement>("Worker bar view");
  expect(view.value).toBe("overlay");
  expect(within(exchangeStep).getByRole("img").firstElementChild).toHaveProperty("style.width", "20%");
  fireEvent.change(view, { target: { value: "parallel" } });
  expect(within(exchangeStep).getByRole("img").firstElementChild).toHaveProperty("style.width", "25%");
  fireEvent.change(view, { target: { value: "overlay" } });
  expect(within(group).queryByRole("img", { name: "b · 80 ms" })).toBeNull();
  fireEvent.change(screen.getByLabelText("Comparison metric"), { target: { value: "rows" } });
  expect(within(group).getByRole("img", { name: "a · 20" })).toBeTruthy();
  expect(within(exchangeStep).getByRole("img", { name: "a · 20" })).toBeTruthy();
  expect(within(exchangeStep).getByRole("img").firstElementChild).toHaveProperty("style.width", "100%");
  expect(query).toHaveBeenCalledTimes(16);
});
