import type { StatementDocument } from "@gizmodata/chargewire";
import { Network, Server } from "lucide-react";
import { distributionProgress, distributionStages, distributionSummary, parseDistribution } from "../lib/sqlMonitor";
import { DistributionDetails } from "./DistributionDetails";

export function QueryProgress({
  document,
  rows,
  receiving,
  cancelling,
}: {
  document?: StatementDocument;
  rows: number;
  receiving?: boolean;
  cancelling?: boolean;
}) {
  const distribution = parseDistribution(document?.distribution ? JSON.stringify(document.distribution) : undefined);
  const fragments = distribution?.fragments ?? [];
  const complete = fragments.filter((f) => f.state === "succeeded").length;
  const staged = fragments.some((f) => !!f.stage);
  // The plan-based planner's result statement reads its stages itself: none is "" and none
  // finishing means a next stage is still to come unless the server says it is merging.
  const merging = distribution?.planner === "plan" && distribution.state === "merging";
  const stageCount = distribution?.planner === "plan" ? distributionStages(distribution).length : 0;
  const stagesDone =
    distribution?.planner === "plan"
      ? (distribution.stages ?? []).filter((s) => s.state === "merging" || s.state === "succeeded").length
      : 0;
  const workDone = distribution ? distributionProgress(distribution) : undefined;
  // Race fragments describe the cluster contender only. A cancelled one
  // can mean the local execution has already produced a successful answer.
  const tasks = distribution && !distribution.admission && !distribution.winner;
  const estimate = document?.progress?.fraction;
  const fraction =
    !distribution && typeof estimate === "number" && Number.isFinite(estimate) && estimate >= 0 && estimate <= 1
      ? estimate
      : undefined;
  function phase() {
    if (cancelling) return "Cancelling…";
    if (document?.state === "queued") return "Queued…";
    if (!distribution) return receiving || document?.state === "succeeded" ? "Receiving results…" : "Executing query…";
    if (distribution.winner) return "Receiving results…";
    if (distribution.admission) return distributionSummary(distribution);
    if (!fragments.length || complete !== fragments.length) return "Distributed query running…";
    return staged && !fragments.some((f) => f.stage === "") && !merging
      ? "Preparing the next stage…"
      : "Merging / receiving results…";
  }
  const Icon = distribution && distribution.winner !== "one node" ? Network : Server;
  return (
    <div className="query-progress" data-testid="query-progress">
      <div className="query-progress-heading">
        <Icon size={18} aria-hidden="true" />
        <strong>{phase()}</strong>
        {fraction !== undefined && (
          <span>
            {Math.floor(fraction * 100)}% <small>(estimated)</small>
          </span>
        )}
      </div>
      <progress
        aria-label={tasks ? "Completed worker tasks" : "Estimated query progress"}
        max={tasks ? Math.max(1, fragments.length) : 1}
        value={tasks && fragments.length ? (workDone ?? 0) * fragments.length : fraction}
      />
      {tasks && (
        <p>
          {complete} of {fragments.length} {staged ? "worker tasks" : "workers"} complete
          {staged ? " across the stages started so far" : ""}.
          {stageCount > 0 && ` ${Math.min(stagesDone, stageCount)} of ${stageCount} stages done.`}
        </p>
      )}
      {distribution?.winner && (
        <p>
          Race: {distribution.winner === "cluster" ? "the cluster" : "this node alone"} answered first
          {typeof distribution.head_start_ms === "number" ? ` (head start ${distribution.head_start_ms} ms)` : ""}.
        </p>
      )}
      {rows > 0 && <p>{rows.toLocaleString()} rows received</p>}
      {tasks && (
        <details>
          <summary>Worker progress</summary>
          <DistributionDetails distribution={distribution} />
        </details>
      )}
    </div>
  );
}
