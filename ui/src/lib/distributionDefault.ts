// The editor's Distribution control: the tab's mode, or the server's default named with its
// value ("Server default (Auto)"), read from the server as it is now, never guessed.

import { useEffect, useState } from "react";

import { useSession } from "../session";
import { internalQueryTag } from "./queryTags";
import { distributionMode, type DistributionMode } from "./tabSession";

export const distributionDefaultSql =
  "SELECT global_value FROM hardcharger_settings() WHERE name = 'hardcharger.distribution'";

const names: Record<DistributionMode, string> = { off: "Off", auto: "Auto", force: "Force" };

export interface DistributionView {
  /** The select's value: "" for the server's default, else the mode the tab's session runs. */
  value: "" | DistributionMode;
  /** The default's option: "Server default (Auto)", or "Server default" when it can't be read. */
  defaultLabel: string;
}

/**
 * What the control shows. `effective` is the mode the tab's session runs (its session document;
 * undefined before the session opens), `serverDefault` the server's current default (null: not
 * readable; undefined: not read yet), `chosen` what this tab set on its session. The control
 * never names a mode the session does not run: a session whose mode differs from the default
 * shows its own, whoever set it (the control or a SET in the tab's SQL).
 */
export function distributionView(
  effective: DistributionMode | undefined,
  serverDefault: DistributionMode | null | undefined,
  chosen: DistributionMode | undefined,
): DistributionView {
  const defaultLabel = serverDefault ? `Server default (${names[serverDefault]})` : "Server default";
  if (effective === undefined) return { value: "", defaultLabel };
  if (chosen !== undefined && chosen === effective) return { value: effective, defaultLabel };
  if (serverDefault && effective === serverDefault) return { value: "", defaultLabel };
  return { value: effective, defaultLabel };
}

/** Reads the server's default every five seconds while `enabled` (the active tab on a cluster member). */
export function useServerDistributionDefault(server: string, enabled: boolean): DistributionMode | null | undefined {
  const app = useSession();
  const [value, setValue] = useState<DistributionMode | null>();
  useEffect(() => {
    if (!enabled) return;
    let active = true;
    let timer: ReturnType<typeof setTimeout>;
    async function poll() {
      try {
        if (document.hidden) return;
        const connection = server ? await app.servers.connection(server) : app.connection;
        const table = await connection.query(distributionDefaultSql, undefined, { queryTag: internalQueryTag });
        const mode = distributionMode(table.get(0)?.toJSON()["global_value"]);
        if (active) setValue(mode ?? null);
      } catch (error) {
        if (active && !app.checkSignIn(error)) setValue(null);
      } finally {
        if (active) timer = setTimeout(() => void poll(), 5000);
      }
    }
    void poll();
    return () => {
      active = false;
      clearTimeout(timer);
    };
  }, [app, server, enabled]);
  return enabled ? value : undefined;
}
