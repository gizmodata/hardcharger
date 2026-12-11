import { type Distribution, type InternalSql, type InternalParameter } from "../lib/sqlMonitor";
import { useState } from "react";
import { copyText } from "../lib/clipboard";
import { SqlText } from "./SqlText";

function Parameters({ parameters }: { parameters: InternalParameter[] }) {
  const [copied, setCopied] = useState(false);
  const count = parameters.reduce((n, p) => n + ("omitted" in p ? p.omitted : 1), 0);
  return (
    <details className="internal-sql-parameters">
      <summary>
        Parameters · {count} bind{count === 1 ? "" : "s"}
      </summary>
      <button
        type="button"
        className="btn btn-ghost btn-sm"
        onClick={() => void copyText(JSON.stringify(parameters, null, 2)).then(setCopied)}
      >
        {copied ? "Copied parameters" : "Copy captured parameters"}
      </button>
      {parameters.map((p, i) =>
        "omitted" in p ? (
          <p key={i} role="status">
            {p.omitted} additional parameters omitted by the capture limit.
          </p>
        ) : (
          <div key={p.name} className="internal-sql-parameter">
            <strong className="mono">${p.name}</strong>
            {p.truncated && <p role="status">Captured value truncated; execution used the full value.</p>}
            {p.kind === "sql" ? (
              <SqlText sql={p.value} />
            ) : (
              <pre className="value-text" tabIndex={0}>
                {p.value}
              </pre>
            )}
          </div>
        ),
      )}
    </details>
  );
}

function SqlEntry({ entry }: { entry: InternalSql }) {
  return (
    <details className="internal-sql-entry">
      <summary>
        {entry.kind}
        {entry.stage ? ` · ${entry.stage}` : ""}
      </summary>
      <SqlText sql={entry.sql} internal />
      {!!entry.parameters?.length && <Parameters parameters={entry.parameters} />}
    </details>
  );
}

export function InternalSqlDetails({ distribution }: { distribution: Distribution }) {
  const byNode = new Map<string, InternalSql[]>();
  const add = (entry: InternalSql) => byNode.set(entry.node, [...(byNode.get(entry.node) ?? []), entry]);
  for (const entry of distribution.internal_sql ?? []) add({ ...entry, kind: `Coordinator ${entry.kind}` });
  for (const fragment of distribution.fragments) {
    const stage = distribution.stages?.find((s) => s.stage === fragment.stage)?.what ?? fragment.stage;
    if (fragment.retry_original_sql)
      add({
        node: fragment.node,
        kind: "Original attempt",
        sql: fragment.retry_original_sql,
        parameters: fragment.retry_original_parameters,
        stage,
      });
    const node = fragment.retried_on ?? fragment.node;
    if (fragment.sql)
      add({
        node,
        kind: fragment.retried_on ? `Retry for ${fragment.node}` : `Fragment · ${fragment.state}`,
        sql: fragment.sql,
        parameters: fragment.parameters,
        stage,
      });
    else if (!byNode.has(node)) byNode.set(node, []);
  }
  const count = [...byNode.values()].reduce((n, entries) => n + entries.length, 0);
  return (
    <details className="internal-sql" data-testid="internal-sql">
      <summary>
        Internal SQL · {count} recorded statement{count === 1 ? "" : "s"}
      </summary>
      <p className="page-sub">
        Statements submitted by the coordinator, grouped by execution node. SQL follows the server’s redaction and
        length limits. Bound filenames and nested SQL are under Parameters; copied SQL needs those binds to run. Peer
        session setup and nested worker calls are not separate entries.
      </p>
      {!count && (
        <p role="status">
          SQL was not recorded for this execution. Older server versions retain fragment timings only.
        </p>
      )}
      {!!distribution.internal_sql_omitted && (
        <p role="status">
          {distribution.internal_sql_omitted} additional coordinator statements omitted by the capture limit.
        </p>
      )}
      {[...byNode].map(([node, entries]) => (
        <section key={node} aria-label={`Internal SQL on ${node}`}>
          <h4>{node}</h4>
          {entries.length ? (
            entries.map((entry, i) => <SqlEntry key={`${i}:${entry.sql}`} entry={entry} />)
          ) : (
            <p>No dispatched SQL was captured for this node.</p>
          )}
        </section>
      ))}
    </details>
  );
}
