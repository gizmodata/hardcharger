import { pathOf, type Page } from "../lib/route";
import { pillView, useClusterHealth } from "../lib/clusterHealth";

/**
 * The header pill on a cluster member: "Cluster · N of M nodes", a link to the Cluster page.
 * Amber when a node does not answer, its tooltip naming the node; the words say the same.
 */
export function ClusterPill({ go }: { go: (page: Page) => void }) {
  const view = pillView(useClusterHealth(true));
  return (
    <a
      href={pathOf("cluster")}
      className={`chip chip-cluster chip-cluster-${view.tone}`}
      title={view.title}
      data-testid="header-cluster"
      data-state={view.tone}
      onClick={(event) => {
        if (event.metaKey || event.ctrlKey || event.shiftKey || event.button !== 0) return;
        event.preventDefault();
        go("cluster");
      }}
    >
      <span className="chip-cluster-dot" aria-hidden="true" />
      {view.text}
    </a>
  );
}
