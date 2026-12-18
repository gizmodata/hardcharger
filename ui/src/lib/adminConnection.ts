import { ChargewireError, type Connection, ErrorCode } from "@gizmodata/chargewire";
import { useEffect, useState } from "react";

import { errorMessage, useSession } from "../session";
import { observerQueryTag } from "./queryTags";
import { actsAsSystemAdmin, elevateSql, reportingRefusals, useSystemAdminTabs } from "./systemAdmin";

/**
 * Who may use the admin pages on this server: the administrator, or a user while one of this
 * page's editor tabs acts as System Admin (`systemAdmin`: the page's own session then says SET
 * ROLE SYSTEM ADMIN too).
 */
export function useAdminAccess(): { allowed: boolean; systemAdmin: boolean } {
  const session = useSession();
  const elevated = useSystemAdminTabs(session.systemAdmin);
  const administrator = session.isAdmin && session.identity.fullAdmin !== false;
  const systemAdmin = !administrator && session.localServer && elevated;
  return { allowed: administrator || systemAdmin, systemAdmin };
}

/**
 * A separate observer session: never polls inside an editor's transaction or queue. For a
 * user whose tab acts as System Admin, it says SET ROLE SYSTEM ADMIN itself and confirms it
 * before anything else; it is closed (which ends that on the server) once no tab acts as one,
 * and a refusal as System Admin on it has every tab ask its own session again.
 * `systemAdminOnly`: opened only for that (a page the administrator uses through the UI's own
 * session).
 */
export function useAdminConnection(page: string, server = "", systemAdminOnly = false) {
  const session = useSession();
  const access = useAdminAccess();
  const [connection, setConnection] = useState<{ server: string; value: Connection }>();
  const [error, setError] = useState<{ server: string; message: string }>();
  const allowed = !!server || access.allowed;
  const systemAdmin = !server && access.systemAdmin;
  // systemAdminOnly: a page that reads through the UI's own session for the administrator
  // (Sessions) needs a session of its own only to act as System Admin.
  const opens = systemAdminOnly ? systemAdmin : allowed;
  useEffect(() => {
    if (!opens) return;
    const controller = new AbortController();
    // Sessions whose setup finished: closed when the page leaves. One still being set up is
    // closed by the setup itself once it sees the page leave (never under a statement the
    // setup still sends, which would find it gone).
    const ready = new Set<Connection>();
    const aborted = () => controller.signal.aborted;
    /** Opens the page's session and sets it up; undefined when the page left meanwhile. */
    const setUp = async (): Promise<Connection | undefined> => {
      const conn = await session.openConnection({
        server,
        signal: controller.signal,
        queryTag: observerQueryTag(page),
        // No silent replacement: it would have none of the SETs below (see reopening).
        reconnect: false,
      });
      try {
        if (aborted()) return undefined;
        if (server) {
          const permission = await conn.query("SELECT HARDCHARGER_IS_FULL_ADMIN() AS full_admin");
          if (permission.get(0)?.toJSON()["full_admin"] !== true)
            throw new Error("Only unrestricted administrators can view query details on this server.");
        }
        let used = conn;
        if (systemAdmin) {
          if (aborted()) return undefined;
          used = reportingRefusals(conn, () => session.systemAdmin.recheck());
          await used.execute(elevateSql);
          if (aborted()) return undefined;
          if (!(await actsAsSystemAdmin(used)))
            throw new Error("This session could not act as System Admin: the server did not confirm it.");
        }
        // Only an admin can request this. Monitoring must remain usable when every
        // ordinary slot is occupied, even if admin_bypass_queue_default is false.
        if (aborted()) return undefined;
        await used.execute("SET hardcharger.bypass_queue = true");
        if (aborted()) return undefined;
        await used.execute("SET hardcharger.capture_query_profile = 'off'");
        if (aborted()) return undefined;
        ready.add(conn);
        return used;
      } finally {
        if (!ready.has(conn)) void conn.close().catch(() => {});
      }
    };
    setUp()
      .then((used) => {
        if (!used) return;
        setError(undefined);
        setConnection({
          server,
          value: reopening(used, async () => {
            const next = await setUp();
            if (!next) throw new Error("The page was closed.");
            return next;
          }),
        });
      })
      .catch((err: unknown) => {
        if (!aborted() && (server || !session.checkSignIn(err))) setError({ server, message: errorMessage(err) });
      });
    return () => {
      controller.abort();
      setConnection(undefined);
      for (const conn of ready) void conn.close().catch(() => {});
      ready.clear();
    };
  }, [session, opens, systemAdmin, page, server]);
  return {
    connection: connection?.server === server ? connection.value : undefined,
    error: error?.server === server ? error.message : undefined,
    allowed,
    systemAdmin,
  };
}

/**
 * The page's connection, kept usable when the server ends its session: a page left open past
 * the server's idle timeout (Server Configuration doesn't poll) would otherwise find it gone at
 * its next statement. The client's own silent replacement is off, since a replacement would
 * have none of the page session's SETs (queue bypass, profiling off, System Admin); instead
 * the next statement sets up a new session with `reopen` and runs again there. Only for
 * session_not_found: the server had no session to run it in, so it did not run.
 */
export function reopening(first: Connection, reopen: () => Promise<Connection>): Connection {
  let current = first;
  let replacing: Promise<Connection> | undefined;
  const replace = (lost: Connection): Promise<Connection> => {
    if (current !== lost) return Promise.resolve(current);
    replacing ??= reopen()
      .then((next) => {
        current = next;
        void lost.close().catch(() => {});
        return next;
      })
      .finally(() => {
        replacing = undefined;
      });
    return replacing;
  };
  return new Proxy(first, {
    get(_target, prop) {
      const conn = current;
      const value: unknown = Reflect.get(conn, prop, conn);
      if (typeof value !== "function") return value;
      const method = value as (...a: unknown[]) => unknown;
      if (prop !== "query" && prop !== "execute") return (...args: unknown[]) => method.apply(conn, args);
      return async (...args: unknown[]) => {
        try {
          return await method.apply(conn, args);
        } catch (err) {
          if (!(ChargewireError.is(err) && err.code === ErrorCode.sessionNotFound)) throw err;
          const next = await replace(conn);
          return (Reflect.get(next, prop, next) as (...a: unknown[]) => Promise<unknown>).apply(next, args);
        }
      };
    },
  });
}
