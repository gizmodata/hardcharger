import {
  Activity,
  Network,
  Settings,
  Braces,
  Database,
  Info,
  LogOut,
  Moon,
  PanelLeftClose,
  PanelLeftOpen,
  ShieldAlert,
  Sun,
  Users,
} from "lucide-react";
import { Suspense, lazy, useState } from "react";

import { useAdminAccess } from "../lib/adminConnection";
import { localServerId } from "../lib/servers";
import { useClusterConnection } from "../lib/useClusterConnection";
import { useStoredSize } from "../lib/storedSize";
import type { Page } from "../lib/route";
import { loadModule } from "../lib/stale";
import type { Theme } from "../lib/theme";
import { useSession } from "../session";
import { AboutDialog } from "./AboutDialog";
import { ClusterPill } from "./ClusterPill";
import { ByGizmoData, TrademarkNotice, Wordmark } from "./Brand";
import { ErrorBoundary } from "./ErrorBoundary";
import { DataExplorer } from "./DataExplorer";
import { SavedQueriesPanel } from "./SavedQueriesPanel";
import { ResizeHandle } from "./ResizeHandle";
import { UploadHost } from "./UploadHost";

const panelSize = {
  key: "hardcharger-ui:side-panel-width",
  defaultPx: 288,
  minPx: 220,
  maxPx: () => Math.max(220, Math.round(window.innerWidth * 0.45)),
};
const panelHiddenKey = "hardcharger-ui:side-panel-hidden";

const panelTabKey = "hardcharger-ui:side-panel-tab";

function storedPanelTab(): "saved" | "data" {
  try {
    return window.localStorage.getItem(panelTabKey) === "saved" ? "saved" : "data";
  } catch {
    return "data";
  }
}

function storedHidden(): boolean {
  try {
    return window.localStorage.getItem(panelHiddenKey) === "1";
  } catch {
    return false;
  }
}

// The pages are loaded when first shown (the query page carries the editor, which is most of
// the app's size). A file that is gone after an upgrade becomes a StaleBuildError, which the
// page's error boundary turns into reloads and, failing those, a "new version" notice.
const ClusterPage = lazy(loadModule("cluster", () => import("./ClusterPage")));
const QueryPage = lazy(loadModule("query", () => import("./QueryPage")));
const SqlMonitorPage = lazy(loadModule("monitor", () => import("./SqlMonitorPage")));
const ServerConfigurationPage = lazy(loadModule("configuration", () => import("./ServerConfigurationPage")));
const SessionsPage = lazy(loadModule("sessions", () => import("./SessionsPage")));
// The API page carries Swagger UI: loaded only when the page is first shown.
const ApiPage = lazy(loadModule("api", () => import("./ApiPage")));

interface Props {
  theme: Theme;
  page: Page;
  go: (page: Page) => void;
}

export function Layout({ theme, page, go }: Props) {
  const session = useSession();
  // The query page stays mounted once shown (its tabs, editors and results live there).
  const [visitedQuery, setVisitedQuery] = useState(page === "query");
  if (page === "query" && !visitedQuery) setVisitedQuery(true);
  // So does the API page (Swagger UI has no way to unmount it, and keeps what was tried).
  const [visitedApi, setVisitedApi] = useState(page === "api");
  if (page === "api" && !visitedApi) setVisitedApi(true);
  const [about, setAbout] = useState(false);
  const [panelWidth, setPanelWidth, resetPanelWidth] = useStoredSize(panelSize);
  const [panelHidden, setPanelHidden] = useState(storedHidden);
  const togglePanel = () => {
    const next = !panelHidden;
    setPanelHidden(next);
    try {
      window.localStorage.setItem(panelHiddenKey, next ? "1" : "0");
    } catch {
      // not remembered
    }
  };
  const [panelTab, setPanelTab] = useState<"saved" | "data">(storedPanelTab);
  const choosePanelTab = (tab: "saved" | "data") => {
    setPanelTab(tab);
    try {
      window.localStorage.setItem(panelTabKey, tab);
    } catch {
      // not remembered
    }
  };
  const local = session.localServer;
  // The administrator, or a user while one of their tabs acts as System Admin (as its session
  // last answered): the admin pages are offered, and open sessions of their own that do too.
  const access = useAdminAccess();
  // A server on its own shows no Cluster page, pill or control: it looks as it did before
  // clustering. Without a local server the Cluster page monitors a remote cluster.
  const inCluster = useClusterConnection(local ? localServerId : undefined);
  const clusterPage = !local || inCluster === true;

  const nav = (target: Page, label: string, icon: React.ReactNode, disabled = false) => (
    <button
      type="button"
      className={`nav-item${page === target ? " nav-item-active" : ""}`}
      aria-current={page === target ? "page" : undefined}
      aria-label={label}
      disabled={disabled}
      title={disabled ? "Start the server with --enable-instrumentation to enable SQL Monitor" : label}
      onClick={() => go(target)}
    >
      {icon}
      <span className="nav-label">{label}</span>
    </button>
  );

  return (
    <div className="app">
      <header className={`app-header${local && inCluster ? " app-header-cluster" : ""}`}>
        <div className="header-left">
          <button
            type="button"
            className="btn btn-ghost btn-icon"
            onClick={togglePanel}
            aria-label={panelHidden ? "Show the side panel" : "Hide the side panel"}
            title={panelHidden ? "Show the side panel" : "Hide the side panel"}
            aria-expanded={!panelHidden}
            data-testid="side-panel-toggle"
          >
            {panelHidden ? <PanelLeftOpen size={16} /> : <PanelLeftClose size={16} />}
          </button>
          <a href="https://gizmodata.com" target="_blank" rel="noopener noreferrer" className="header-brand">
            <Wordmark size="header" />
          </a>
          <nav className="header-nav" aria-label="Pages">
            {nav("query", "Query", <Database size={15} />)}
            {clusterPage && nav("cluster", "Cluster", <Network size={15} />)}
            {local && nav("sessions", "Sessions", <Users size={15} />)}
            {local && access.allowed && (
              <>
                {nav(
                  "monitor",
                  "SQL Monitor",
                  <Activity size={15} />,
                  session.identity.instrumentationEnabled === false,
                )}
                {nav("configuration", "Server Configuration", <Settings size={15} />)}
              </>
            )}
            {local && nav("api", "API", <Braces size={15} />)}
          </nav>
        </div>
        <div className="header-right">
          {local && inCluster && <ClusterPill go={go} />}
          <span
            className="chip"
            title={local ? "Server version" : "Hardcharger UI version (no server behind it)"}
            data-testid="header-version"
          >
            {session.identity.version}
          </span>
          {local ? (
            <span className="chip chip-user" title="Signed in as" data-testid="header-user">
              {session.identity.user}
              <span className="chip-role">{session.identity.role}</span>
            </span>
          ) : null}
          {local && access.systemAdmin ? (
            <span
              className="chip chip-system-admin"
              title={
                "An editor tab acts as System Admin (SET ROLE SYSTEM ADMIN): it does what the administrator does. " +
                "RESET ROLE in that tab ends it."
              }
              data-testid="header-system-admin"
            >
              <ShieldAlert size={13} /> System Admin
            </span>
          ) : null}
          {local ? null : (
            <span
              className="chip chip-user"
              title="This UI has no server of its own: add servers in the schema browser"
              data-testid="header-no-server"
            >
              No local server
            </span>
          )}
          <button
            type="button"
            className="btn btn-ghost btn-icon"
            onClick={theme.toggle}
            title={theme.name === "light" ? "Dark theme" : "Light theme"}
            aria-label={theme.name === "light" ? "Dark theme" : "Light theme"}
          >
            {theme.name === "light" ? <Moon size={16} /> : <Sun size={16} />}
          </button>
          <button
            type="button"
            className="btn btn-ghost btn-icon"
            onClick={() => setAbout(true)}
            title="About this server"
            aria-label="About this server"
          >
            <Info size={16} />
          </button>
          {local && (
            <button
              type="button"
              className="btn btn-ghost"
              onClick={() => session.signOut()}
              title="Sign out"
              aria-label="Sign out"
            >
              <LogOut size={15} /> <span className="nav-label">Sign out</span>
            </button>
          )}
        </div>
      </header>
      <div className="app-body">
        {!panelHidden && (
          <>
            <aside className="sidebar" style={{ width: panelWidth }} aria-label="Side panel" data-testid="side-panel">
              <div className="panel-tabs" role="tablist" aria-label="Side panel">
                {(
                  [
                    ["saved", "Saved queries"],
                    ["data", "Data"],
                  ] as const
                ).map(([key, label]) => (
                  <button
                    key={key}
                    type="button"
                    role="tab"
                    aria-selected={panelTab === key}
                    className={`panel-tab${panelTab === key ? " panel-tab-active" : ""}`}
                    onClick={() => choosePanelTab(key)}
                  >
                    {label}
                  </button>
                ))}
              </div>
              <div className="panel-body" hidden={panelTab !== "saved"}>
                <SavedQueriesPanel />
              </div>
              <div className="panel-body" hidden={panelTab !== "data"}>
                <DataExplorer />
              </div>
              <footer className="sidebar-foot">
                <ByGizmoData />
                <TrademarkNotice />
              </footer>
            </aside>
            <ResizeHandle
              direction="column"
              label="Resize the side panel"
              sizePx={panelWidth}
              minPx={panelSize.minPx}
              maxPx={panelSize.maxPx()}
              onResize={setPanelWidth}
              onReset={resetPanelWidth}
              testId="side-panel-resize"
            />
          </>
        )}
        <main className="app-main">
          {visitedQuery && (
            <div className="page" hidden={page !== "query"}>
              <ErrorBoundary scope="page">
                <Suspense fallback={<div className="page-loading">Loading the editor…</div>}>
                  <QueryPage theme={theme.name} />
                </Suspense>
              </ErrorBoundary>
            </div>
          )}
          {page === "sessions" && local && (
            <div className="page">
              <ErrorBoundary scope="page" resetKey="sessions">
                <Suspense fallback={<div className="page-loading">Loading…</div>}>
                  <SessionsPage />
                </Suspense>
              </ErrorBoundary>
            </div>
          )}
          {visitedApi && local && (
            <div className="page" hidden={page !== "api"}>
              <ErrorBoundary scope="page" resetKey="api">
                <Suspense fallback={<div className="page-loading">Loading…</div>}>
                  <ApiPage theme={theme.name} />
                </Suspense>
              </ErrorBoundary>
            </div>
          )}
          {page === "cluster" && clusterPage && (
            <div className="page">
              <ErrorBoundary scope="page" resetKey="cluster">
                <Suspense fallback={<p className="loading-line">Loading…</p>}>
                  <ClusterPage />
                </Suspense>
              </ErrorBoundary>
            </div>
          )}
          {(page === "monitor" || page === "configuration") && local && (
            <div className="page">
              <ErrorBoundary scope="page" resetKey={page}>
                <Suspense fallback={<p className="loading-line">Loading…</p>}>
                  {page === "monitor" ? <SqlMonitorPage /> : <ServerConfigurationPage />}
                </Suspense>
              </ErrorBoundary>
            </div>
          )}
          {(page === "not-found" ||
            (!local && page !== "query" && page !== "cluster") ||
            (page === "cluster" && inCluster === false)) && (
            <div className="page error-page error-page-page">
              <h2>No such page</h2>
              <button type="button" className="btn btn-primary" onClick={() => go("query")}>
                Go to the query page
              </button>
            </div>
          )}
        </main>
      </div>
      {about && <AboutDialog onClose={() => setAbout(false)} />}
      <UploadHost />
    </div>
  );
}
