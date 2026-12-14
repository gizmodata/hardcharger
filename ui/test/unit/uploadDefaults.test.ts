import type { Connection } from "@gizmodata/chargewire";
import { describe, expect, it } from "vitest";

import { resolveDefaults, sessionWhere } from "../../src/lib/upload/run";

/** A session that answers current_database()/current_schema() and follows USE. */
function fakeSession(start: { c: unknown; s: unknown }, catalogSchemas: Record<string, string> = {}) {
  let here = { ...start };
  const executed: string[] = [];
  const conn = {
    query: async (sql: string) => {
      expect(sql).toBe("SELECT current_database() AS c, current_schema() AS s");
      return { get: () => ({ toJSON: () => here }) };
    },
    execute: async (sql: string) => {
      executed.push(sql);
      const m = /^USE "(.+)"$/.exec(sql);
      if (!m) throw new Error(`unexpected ${sql}`);
      here = { c: m[1], s: catalogSchemas[m[1]!] ?? "main" };
    },
  } as unknown as Connection;
  return { conn, executed };
}

describe("where an upload's defaults put a table", () => {
  it("is the session's own catalog and schema, as the server says", async () => {
    const { conn, executed } = fakeSession({ c: "lake", s: "staging" });
    expect(await resolveDefaults(conn, "")).toEqual({
      session: { catalog: "lake", schema: "staging" },
      target: { catalog: "lake", schema: "staging" },
    });
    expect(await resolveDefaults(conn, "lake")).toEqual({
      session: { catalog: "lake", schema: "staging" },
      target: { catalog: "lake", schema: "staging" },
    });
    expect(executed).toEqual([]);
  });

  it("in another catalog, is that catalog's default schema as the server resolves it", async () => {
    const { conn, executed } = fakeSession({ c: "lake", s: "staging" }, { other: "landing" });
    expect(await resolveDefaults(conn, "other")).toEqual({
      session: { catalog: "lake", schema: "staging" },
      target: { catalog: "other", schema: "landing" },
    });
    expect(executed).toEqual(['USE "other"']);
  });

  it("is never assumed: no answer is an error, not main", async () => {
    await expect(sessionWhere(fakeSession({ c: "lake", s: null }).conn)).rejects.toThrow(
      "did not say which catalog and schema",
    );
    await expect(sessionWhere(fakeSession({ c: "", s: "main" }).conn)).rejects.toThrow();
  });
});
