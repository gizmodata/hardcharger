import { cleanup, fireEvent, render, screen } from "@testing-library/react";
import { afterEach, expect, it } from "vitest";
import { ClusterNodes } from "../../src/components/ClusterNodes";

afterEach(cleanup);
it("collapses the monitor cluster table while retaining its summary across refreshes", () => {
  const view = render(<ClusterNodes clusterId="example" members={[]} collapsible />);
  const toggle = screen.getByRole("button", { name: /Cluster/ });
  expect(toggle.getAttribute("aria-expanded")).toBe("true");
  fireEvent.click(toggle);
  expect(toggle.getAttribute("aria-expanded")).toBe("false");
  expect(screen.queryByRole("table")).toBeNull();
  view.rerender(<ClusterNodes clusterId="example" members={[]} collapsible />);
  expect(toggle.getAttribute("aria-expanded")).toBe("false");
  fireEvent.click(toggle);
  expect(screen.getByRole("table")).toBeTruthy();
});
it("leaves the dedicated cluster page's table expanded without a toggle", () => {
  render(<ClusterNodes clusterId="example" members={[]} />);
  expect(screen.queryByRole("button")).toBeNull();
  expect(screen.getByRole("table")).toBeTruthy();
});
