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
  const estimate = document?.progress?.fraction;
  const fraction =
    !distribution && typeof estimate === "number" && Number.isFinite(estimate) && estimate >= 0 && estimate <= 1
      ? estimate
      : undefined;
  const phase = cancelling
    ? "Cancelling…"
    : document?.state === "queued"
      ? "Queued…"
      : distribution
        ? distribution.admission
          ? distributionSummary(distribution)
          : fragments.length && complete === fragments.length
            ? staged && !fragments.some((f) => f.stage === "") && !merging
              ? "Preparing the next stage…"
              : "Merging / receiving results…"
            : "Distributed query running…"
        : receiving || document?.state === "succeeded"
          ? "Receiving results…"
          : "Executing query…";
  return (
    <div className="query-progress" data-testid="query-progress">
      <div className="query-progress-heading">
        {distribution ? <Network size={18} aria-hidden="true" /> : <Server size={18} aria-hidden="true" />}
        <strong>{phase}</strong>
        {fraction !== undefined && (
          <span>
            {Math.floor(fraction * 100)}% <small>(estimated)</small>
          </span>
        )}
      </div>
      <progress
        aria-label={distribution ? "Completed worker tasks" : "Estimated query progress"}
        max={distribution ? Math.max(1, fragments.length) : 1}
        value={
          distribution?.admission
            ? undefined
            : distribution && fragments.length
              ? (workDone ?? 0) * fragments.length
              : fraction
        }
      />
      {distribution && !distribution.admission && (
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
      {distribution && !distribution.admission && (
        <details>
          <summary>Worker progress</summary>
          <DistributionDetails distribution={distribution} />
        </details>
      )}
    </div>
  );
}
