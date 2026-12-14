// The editor's Profile control: the profile mode the tab's session runs
// (hardcharger.capture_query_profile), read from the server, never guessed.

import { useCallback, useEffect, useState } from "react";

import { useSession } from "../session";
import { internalQueryTag } from "./queryTags";
import { type ProfileMode, profileMode, profileSettingSql } from "./tabSession";

/**
 * What the control shows: the open session's mode, else (no session yet) the tab's choice, else
 * the mode a new session would run. Hidden (undefined) when the server has no such setting, the
 * session refused a change (null), or the tab's session is read-only (the server refuses the SET).
 */
export function profileView(o: {
  /** The open session's mode (TabSession.profile). */
  session: ProfileMode | null | undefined;
  /** The tab's choice (TabSession.profileChoice). */
  choice: ProfileMode | undefined;
  /** What a new session runs (useServerProfileDefault): null when the server has no such setting. */
  serverDefault: ProfileMode | null | undefined;
  readOnly: boolean;
}): ProfileMode | undefined {
  if (o.readOnly || o.session === null) return undefined;
  if (o.session) return o.session;
  if (o.serverDefault === null) return undefined;
  return o.choice ?? o.serverDefault;
}

/**
 * Reads, while `enabled`, the profile mode a new session on `server` runs, on the app's own
 * connection (never a tab's session). `watch`: the tab has no choice of its own, so it shows this
 * value; then it is read again when the window regains focus, and when `reread()` is called (the
 * control's focus or pointer-down), so a SET GLOBAL made elsewhere shows before it is used.
 */
export function useServerProfileDefault(
  server: string,
  enabled: boolean,
  watch: boolean,
): { value: ProfileMode | null | undefined; reread: () => void } {
  const app = useSession();
  const [value, setValue] = useState<ProfileMode | null>();
  const [asked, setAsked] = useState(0);
  const reread = useCallback(() => setAsked((n) => n + 1), []);
  useEffect(() => {
    if (!enabled) return;
    let active = true;
    void (async () => {
      try {
        const connection = server ? await app.servers.connection(server) : app.connection;
        const table = await connection.query(profileSettingSql, undefined, { queryTag: internalQueryTag });
        if (active) setValue(profileMode(table.get(0)?.toJSON()["value"]) ?? null);
      } catch (error) {
        if (active && !app.checkSignIn(error)) setValue(null);
      }
    })();
    return () => {
      active = false;
    };
  }, [app, server, enabled, asked]);
  useEffect(() => {
    if (!enabled || !watch) return;
    window.addEventListener("focus", reread);
    return () => window.removeEventListener("focus", reread);
  }, [enabled, watch, reread]);
  return { value, reread: watch ? reread : noop };
}

function noop(): void {}
