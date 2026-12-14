// The header's cluster pill: how many of this server's cluster nodes answer, in the server's
// own words. Only a cluster member shows it (useClusterConnection); a server on its own looks
// as it did before clustering existed.

import { useEffect, useState } from "react";

import { useSession } from "../session";
import { internalQueryTag } from "./queryTags";

/** One row of hardcharger_cluster_members(), as far as the pill needs it. */
export interface MemberHealth {
  node_name: string | null;
  url: string | null;
  alive: boolean;
  heartbeat_age_seconds: number | null;
}

export interface ClusterHealth {
  /** Nodes that answer, this one included. */
  alive: number;
  /**
   * Every node the server knows (hardcharger_cluster_members(), unrestricted administrators
   * only). Undefined for anyone else, who sees the live count alone (HARDCHARGER_CLUSTER_SIZE()).
   */
  total?: number;
  /** The nodes that do not answer, each in a sentence ("node-c has not answered for 30 s"). */
  missing: string[];
}

const membersSql = "SELECT node_name, url, alive, heartbeat_age_seconds FROM hardcharger_cluster_members()";
const sizeSql = "SELECT HARDCHARGER_CLUSTER_SIZE()::INTEGER AS node_count";

function silentFor(seconds: number | null): string {
  if (seconds == null || !Number.isFinite(seconds)) return "";
  if (seconds < 90) return ` for ${Math.round(seconds)} s`;
  if (seconds < 90 * 60) return ` for ${Math.round(seconds / 60)} min`;
  return ` for ${Math.round(seconds / 3600)} h`;
}

/** The pill's numbers from the server's member rows (the Cluster page counts them the same way). */
export function summarizeMembers(members: MemberHealth[]): ClusterHealth {
  const missing = members
    .filter((m) => !m.alive)
    .map((m) => `${m.node_name || m.url || "A node"} has not answered${silentFor(m.heartbeat_age_seconds)}`);
  return { alive: members.length - missing.length, total: members.length, missing };
}

export interface PillView {
  text: string;
  tone: "ok" | "degraded" | "unknown";
  title: string;
}

/** What the pill says: the count and the words carry the state, the colour only repeats it. */
export function pillView(health: ClusterHealth | null | undefined): PillView {
  if (health === undefined) return { text: "Cluster", tone: "unknown", title: "Checking the cluster…" };
  if (health === null)
    return {
      text: "Cluster · status unavailable",
      tone: "unknown",
      title: "This server did not say how many cluster nodes answer. Open the Cluster page for details.",
    };
  const nodes = (n: number) => `node${n === 1 ? "" : "s"}`;
  if (health.total === undefined)
    return {
      text: `Cluster · ${health.alive} ${nodes(health.alive)}`,
      tone: "ok",
      title: `${health.alive} cluster ${nodes(health.alive)} answer, this one included.`,
    };
  const degraded = health.missing.length > 0;
  return {
    text: `Cluster · ${health.alive} of ${health.total} ${nodes(health.total)}`,
    tone: degraded ? "degraded" : "ok",
    title: degraded
      ? `${health.missing.join("; ")}. Queries run on the nodes that answer.`
      : `All ${health.total} cluster ${nodes(health.total)} answer.`,
  };
}

/** Polls this server's cluster every five seconds while `enabled` (a cluster member). */
export function useClusterHealth(enabled: boolean): ClusterHealth | null | undefined {
  const app = useSession();
  const [health, setHealth] = useState<ClusterHealth | null>();
  const fullAdmin = app.isAdmin && app.identity.fullAdmin !== false;
  useEffect(() => {
    if (!enabled) return;
    let active = true;
    let timer: ReturnType<typeof setTimeout>;
    async function poll() {
      try {
        if (document.hidden) return;
        if (fullAdmin) {
          const table = await app.connection.query(membersSql, undefined, { queryTag: internalQueryTag });
          const rows = [...table].map((r) => (r as unknown as { toJSON: () => MemberHealth }).toJSON());
          if (active) setHealth(summarizeMembers(rows));
        } else {
          const table = await app.connection.query(sizeSql, undefined, { queryTag: internalQueryTag });
          const value: unknown = table.get(0)?.toJSON()["node_count"];
          if (active)
            setHealth(
              typeof value === "number" && Number.isInteger(value) && value > 0 ? { alive: value, missing: [] } : null,
            );
        }
      } catch (error) {
        if (active && !app.checkSignIn(error)) setHealth(null);
      } finally {
        if (active) timer = setTimeout(() => void poll(), 5000);
      }
    }
    void poll();
    return () => {
      active = false;
      clearTimeout(timer);
    };
  }, [app, enabled, fullAdmin]);
  return enabled ? health : undefined;
}

/** The editor's "3 of 3 nodes online", counted as the pill counts: members, or the live count alone. */
export function availabilityText(alive: number, total?: number): string {
  const nodes = (n: number) => `node${n === 1 ? "" : "s"}`;
  return total === undefined ? `${alive} ${nodes(alive)} online` : `${alive} of ${total} ${nodes(total)} online`;
}
