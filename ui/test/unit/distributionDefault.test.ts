import { describe, expect, it } from "vitest";

import { availabilityText } from "../../src/lib/clusterHealth";
import { distributionView } from "../../src/lib/distributionDefault";

describe("the editor's Distribution control", () => {
  it("names the server's default with its value before the tab's session opens", () => {
    expect(distributionView(undefined, "auto", undefined)).toEqual({
      value: "",
      defaultLabel: "Server default (Auto)",
    });
  });

  it("follows a changed default, and a session running it shows the default", () => {
    expect(distributionView("off", "off", undefined)).toEqual({ value: "", defaultLabel: "Server default (Off)" });
  });

  it("shows the mode the session runs when it differs from the default, whoever set it", () => {
    expect(distributionView("auto", "off", undefined)).toEqual({ value: "auto", defaultLabel: "Server default (Off)" });
    // Chosen here as Force, then the tab's SQL set Auto: the control says Auto.
    expect(distributionView("auto", "off", "force")).toEqual({ value: "auto", defaultLabel: "Server default (Off)" });
  });

  it("keeps a mode chosen in the tab even when it equals the default", () => {
    expect(distributionView("auto", "auto", "auto")).toEqual({ value: "auto", defaultLabel: "Server default (Auto)" });
  });

  it("says 'Server default' alone when the default can't be read, and shows the session's mode as is", () => {
    expect(distributionView(undefined, null, undefined)).toEqual({ value: "", defaultLabel: "Server default" });
    expect(distributionView("auto", null, undefined)).toEqual({ value: "auto", defaultLabel: "Server default" });
    expect(distributionView(undefined, undefined, undefined).defaultLabel).toBe("Server default");
  });
});

describe("the editor's node count", () => {
  it("counts as the header's pill does", () => {
    expect(availabilityText(3, 3)).toBe("3 of 3 nodes online");
    expect(availabilityText(2, 3)).toBe("2 of 3 nodes online");
    expect(availabilityText(2)).toBe("2 nodes online");
    expect(availabilityText(1, 1)).toBe("1 of 1 node online");
  });
});
