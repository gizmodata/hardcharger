import { CircleHelp, Network, Server } from "lucide-react";
import { distributionSummary, parseDistribution } from "../lib/sqlMonitor";

/**
 * Where an execution ran. A distributed one always says so; "Ran on this node" (or "unknown")
 * only on a cluster member (`cluster`), so a server on its own shows what it did before
 * clustering existed: nothing.
 */
export function ExecutionIndicator({ distribution, cluster }: { distribution?: string | null; cluster: boolean }) {
  const parsed = parseDistribution(distribution);
  const local = distribution === null;
  if (!parsed && !cluster) return null;
  return (
    <span
      className="execution-indicator"
      data-testid="execution-indicator"
      title={
        parsed
          ? parsed.admission
            ? distributionSummary(parsed)
            : "The server distributed this execution"
          : local
            ? "The server ran this execution on this node"
            : "Execution metadata is unavailable from this server"
      }
    >
      {parsed ? <Network size={14} /> : local ? <Server size={14} /> : <CircleHelp size={14} />}
      {parsed
        ? `Distributed · ${parsed.nodes} node${parsed.nodes === 1 ? "" : "s"}`
        : local
          ? "Ran on this node"
          : "Execution unknown"}
    </span>
  );
}
