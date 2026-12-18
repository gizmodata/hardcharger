// The admin pages' connection after the server ended its session (idle timeout): the next
// statement sets up a new session and runs again there, once, and only for session_not_found.
import { ChargewireError, type Connection } from "@gizmodata/chargewire";
import { describe, expect, it, vi } from "vitest";

import { reopening } from "../../src/lib/adminConnection";

function fakeConnection(name: string, fail?: () => Error) {
  const query = vi.fn(async (sql: string) => {
    const err = fail?.();
    if (err) throw err;
    return `${name}:${sql}`;
  });
  const execute = vi.fn(async (sql: string) => {
    const err = fail?.();
    if (err) throw err;
    return `${name}:${sql}`;
  });
  const close = vi.fn(async () => {});
  return { conn: { query, execute, close } as unknown as Connection, query, execute, close };
}

const notFound = () => new ChargewireError({ code: "session_not_found", status: 404 });

describe("reopening", () => {
  it("sets up a new session once and runs the statement there when the server lost the session", async () => {
    const lost = fakeConnection("old", notFound);
    const next = fakeConnection("new");
    const reopen = vi.fn(async () => next.conn);
    const conn = reopening(lost.conn, reopen);

    const [a, b] = await Promise.all([conn.query("SELECT 1"), conn.execute("SET x = 1")]);
    expect(a).toBe("new:SELECT 1");
    expect(b).toBe("new:SET x = 1");
    expect(reopen).toHaveBeenCalledTimes(1);
    expect(lost.close).toHaveBeenCalledTimes(1);
    // Later calls go to the new session directly.
    expect(await conn.query("SELECT 2")).toBe("new:SELECT 2");
    expect(lost.query).toHaveBeenCalledTimes(1);
    expect(reopen).toHaveBeenCalledTimes(1);
  });

  it("passes any other error through without a new session", async () => {
    const failing = fakeConnection("old", () => new ChargewireError({ code: "sql_error", status: 400 }));
    const reopen = vi.fn(async () => fakeConnection("new").conn);
    const conn = reopening(failing.conn, reopen);
    await expect(conn.query("SELECT broken")).rejects.toMatchObject({ code: "sql_error" });
    expect(reopen).not.toHaveBeenCalled();
  });

  it("reports a failed setup of the new session, and tries again at the next statement", async () => {
    const lost = fakeConnection("old", notFound);
    const next = fakeConnection("new");
    const reopen = vi
      .fn<() => Promise<Connection>>()
      .mockRejectedValueOnce(new Error("server unreachable"))
      .mockResolvedValueOnce(next.conn);
    const conn = reopening(lost.conn, reopen);
    await expect(conn.query("SELECT 1")).rejects.toThrow("server unreachable");
    expect(await conn.query("SELECT 1")).toBe("new:SELECT 1");
    expect(reopen).toHaveBeenCalledTimes(2);
  });
});
