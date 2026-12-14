import { distributionStages, distributionSummary, stageDescription, type Distribution } from "../lib/sqlMonitor";

/** What a distributed statement did on each node: the fragments the asking node ran, by
 * stage when parts of the statement ran first. */
export function DistributionDetails({
  distribution,
  onProfile,
}: {
  distribution: Distribution;
  onProfile?: (id: string) => void;
}) {
  const showProfiles = Boolean(onProfile && distribution.fragments.some((fragment) => fragment.statement_id));
  const stages = distributionStages(distribution);
  const staged = stages.length > 1 || (stages.length === 1 && stages[0] !== "");
  const stageLabel = (stage: string | undefined): string => stageDescription(distribution, stage);
  // Exchange stages report what moved between the nodes; older servers and gather stages don't.
  const exchanged = distribution.fragments.some((f) => f.bytes_sent != null || f.bytes_received != null);
  const ordered = staged
    ? [...distribution.fragments].sort((a, b) => stages.indexOf(a.stage ?? "") - stages.indexOf(b.stage ?? ""))
    : distribution.fragments;
  return (
    <div className="query-timings-scroll" data-testid="distribution-details">
      <table className="query-timings" aria-label="Distributed fragments">
        <caption>
          {distribution.plan === "write"
            ? "Distributed write"
            : distribution.plan === "pass_through"
              ? "Pass-through scan"
              : "Distributed query"}{" "}
          · {distributionSummary(distribution)}
          {staged
            ? ` · ${stages.filter((s) => s !== "").length} stage${stages.filter((s) => s !== "").length === 1 ? "" : "s"}${distribution.planner === "plan" ? "" : " first"}`
            : ""}{" "}
          · {distribution.state}
        </caption>
        <thead>
          <tr>
            {staged ? <th scope="col">Stage</th> : null}
            <th scope="col">Node</th>
            <th scope="col">State</th>
            <th scope="col">Progress</th>
            <th scope="col">Rows</th>
            <th scope="col">Arrow bytes</th>
            <th scope="col">Spill bytes</th>
            {exchanged && <th scope="col">Sent</th>}
            {exchanged && <th scope="col">Received</th>}
            <th scope="col">Read time</th>
            <th scope="col">Took</th>
            <th scope="col">Note</th>
            {showProfiles && <th scope="col">Profile</th>}
          </tr>
        </thead>
        <tbody>
          {ordered.map((f, i) => (
            <tr key={`${f.node}-${i}`}>
              {staged ? <td>{stageLabel(f.stage)}</td> : null}
              <th scope="row">{f.node}</th>
              <td>{f.state}</td>
              <td>
                {f.state === "succeeded"
                  ? "Complete"
                  : typeof f.progress === "number" && Number.isFinite(f.progress) && f.progress >= 0 && f.progress <= 1
                    ? `${Math.floor(f.progress * 100)}% (estimated)`
                    : "—"}
              </td>
              <td className="mono">{f.rows?.toLocaleString() ?? "—"}</td>
              <td className="mono">{f.arrow_bytes?.toLocaleString() ?? "—"}</td>
              <td className="mono">{f.spill_bytes?.toLocaleString() ?? "—"}</td>
              {exchanged && (
                <td className="mono">
                  {f.bytes_sent == null
                    ? "—"
                    : `${f.bytes_sent.toLocaleString()} B${f.send_ms == null ? "" : ` in ${f.send_ms.toLocaleString()} ms`}`}
                </td>
              )}
              {exchanged && (
                <td className="mono">
                  {f.bytes_received == null
                    ? "—"
                    : `${f.bytes_received.toLocaleString()} B${f.receive_ms == null ? "" : ` in ${f.receive_ms.toLocaleString()} ms`}`}
                </td>
              )}
              <td className="mono">{f.read_ms == null ? "—" : `${f.read_ms.toLocaleString()} ms`}</td>
              <td className="mono">{f.duration_ms == null ? "—" : `${f.duration_ms.toLocaleString()} ms`}</td>
              <td>
                {f.error ??
                  (f.retried_on
                    ? `retried on ${f.retried_on}`
                    : f.attempt && f.attempt > 1
                      ? `attempt ${f.attempt}`
                      : f.partition != null
                        ? `partition ${f.partition}${f.client_url ? `, read at ${f.client_url}` : ""}`
                        : (f.file ?? ""))}
              </td>
              {showProfiles && (
                <td>
                  {f.statement_id && (
                    <button
                      type="button"
                      className="btn btn-ghost"
                      aria-label={`Open ${stageLabel(f.stage)} profile on ${f.retried_on || f.node}`}
                      onClick={() => onProfile?.(f.statement_id!)}
                    >
                      Open profile
                    </button>
                  )}
                  {f.producer_statement_id && (
                    <button
                      type="button"
                      className="btn btn-ghost"
                      onClick={() => onProfile?.(f.producer_statement_id!)}
                    >
                      Open producer profile
                    </button>
                  )}
                </td>
              )}
            </tr>
          ))}
        </tbody>
      </table>
    </div>
  );
}
