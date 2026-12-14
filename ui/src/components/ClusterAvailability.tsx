import { useEffect, useState } from "react";
import { availabilityText, useClusterHealth } from "../lib/clusterHealth";
import { internalQueryTag } from "../lib/queryTags";
import { useSession } from "../session";

/** Mounted only in the active clustered editor. Read the planner's live membership
 * on the metadata connection so changes never touch the tab's transaction. This server's
 * count is the pill's (members for an unrestricted administrator); another server's, its live count. */
export function ClusterAvailability({ server }: { server: string }) {
  const app = useSession();
  const local = useClusterHealth(!server);
  const [count, setCount] = useState<number | null>();
  useEffect(() => {
    if (!server) return;
    let active = true;
    let timer: ReturnType<typeof setTimeout>;
    async function poll() {
      try {
        if (document.hidden) return;
        const connection = await app.servers.connection(server);
        if (!active) return;
        const result = await connection.query("SELECT HARDCHARGER_CLUSTER_SIZE()::INTEGER AS node_count", undefined, {
          queryTag: internalQueryTag,
        });
        const value: unknown = result.get(0)?.toJSON()["node_count"];
        if (active) setCount(typeof value === "number" && Number.isInteger(value) && value > 0 ? value : null);
      } catch (error) {
        if (active) {
          setCount(null);
          app.checkSignIn(error);
        }
      } finally {
        if (active) timer = setTimeout(() => void poll(), 5000);
      }
    }
    void poll();
    return () => {
      active = false;
      clearTimeout(timer);
    };
  }, [app, server]);
  const health = server ? (count == null ? count : { alive: count, missing: [] as string[] }) : local;
  return (
    <span
      className="cluster-availability"
      data-testid="cluster-availability"
      title={
        health
          ? health.missing.length
            ? `${health.missing.join("; ")}. Each statement uses the nodes that answer.`
            : `Includes this node. Each statement can use fewer nodes.`
          : undefined
      }
    >
      {health === undefined
        ? "Checking cluster…"
        : health === null
          ? "Cluster size unavailable"
          : availabilityText(health.alive, "total" in health ? health.total : undefined)}
    </span>
  );
}
