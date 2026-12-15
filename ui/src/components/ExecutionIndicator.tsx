import { CircleHelp, Network, Server } from "lucide-react";
import { distributionSummary, parseDistribution } from "../lib/sqlMonitor";

/**
 * A wait can precede the first fragment. A race records just one fragment
 * for the whole cluster contender. Neither supplies a useful worker count.
 */
export function ExecutionIndicator({ distribution, cluster }: { distribution?: string | null; cluster: boolean }) {
  const parsed = parseDistribution(distribution);
  const local = distribution === null || parsed?.winner === "one node";
  if (!parsed && !cluster) return null;
  const summary = parsed && (parsed.admission || parsed.winner) ? distributionSummary(parsed) : undefined;
  return (
    <span
      className="execution-indicator"
      data-testid="execution-indicator"
      title={
        summary ??
        (parsed
          ? "The server distributed this execution"
          : local
            ? "The server ran this execution on this node"
            : "Execution metadata is unavailable from this server")
      }
    >
      {local ? <Server size={14} /> : parsed ? <Network size={14} /> : <CircleHelp size={14} />}
      {summary ??
        (parsed
          ? `Distributed · ${parsed.nodes} node${parsed.nodes === 1 ? "" : "s"}`
          : local
            ? "Ran on this node"
            : "Execution unknown")}
    </span>
  );
}
