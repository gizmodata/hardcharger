import type { StatementDocument, TransactionState } from "@gizmodata/chargewire";
import { confirmDialog } from "../lib/dialogs";
import {
  ChartGantt,
  Check,
  Copy,
  FileUp,
  Info,
  ListOrdered,
  Network,
  Play,
  RotateCcw,
  Save,
  ShieldAlert,
  Square,
  Undo2,
} from "lucide-react";
import { type ReactNode, useCallback, useEffect, useMemo, useRef, useState } from "react";

import { useClusterConnection } from "../lib/useClusterConnection";
import { listingsFor } from "../lib/catalogs";
import { copyText } from "../lib/clipboard";
import type { monaco } from "../lib/monaco";
import { type ScriptRun, cancelNote, messageFor, runScript } from "../lib/script";
import { isTransactionStatement, mayChangeCatalog, splitStatements, statementPreview } from "../lib/sql";
import { type TabDoc, rowLimits } from "../lib/tabs";
import { readOnlyBox, runReadOnly } from "../lib/readOnlyBox";
import {
  CatalogRefusedError,
  distributionMode,
  profileMode,
  ReadOnlyRefusedError,
  type SessionInfo,
  SettingsLostError,
  TabSession,
  TransactionLostError,
  type Where,
} from "../lib/tabSession";
import type { ThemeName } from "../lib/theme";
import { uploadUnavailable } from "../lib/upload/availability";
import { requestUpload } from "../lib/upload/request";
import { errorMessage, readOnlyDefault, useSession } from "../session";
import { ClusterAvailability } from "./ClusterAvailability";
import { BenchmarkQueries } from "./BenchmarkQueries";
import { QueryProgress } from "./QueryProgress";
import { ExecutionIndicator } from "./ExecutionIndicator";
import { internalQueryTag } from "../lib/queryTags";
import { QueryDetailsLink } from "./QueryDetailsLink";
import { ResultView } from "./ResultView";
import { distributionView, useServerDistributionDefault } from "../lib/distributionDefault";
import { profileView, useServerProfileDefault } from "../lib/profileSetting";
import { type EditorApi, SqlEditor } from "./SqlEditor";

export interface TabStatus {
  running: boolean;
  failed: boolean;
  transaction: TransactionState;
  sessionId?: string;
  /** The Read-only box is checked, or awaiting the server's answer. */
  readOnly: boolean;
}

/** What the query page can do to a tab: put text at its cursor, run SQL in it. */
export interface TabHandle {
  insert: (text: string) => void;
  focus: () => void;
  /** The editor's text now: the tab's copy follows it a render later. */
  text: () => string;
}

type Run =
  | { kind: "idle" }
  | {
      kind: "running";
      startedAt: number;
      statement: number;
      total: number;
      rows: number;
      cancelling: boolean;
      document?: StatementDocument;
      receiving?: boolean;
      /** The run asked for a read-only session the server had not confirmed yet (one opening). */
      askedReadOnly?: boolean;
    }
  | { kind: "done"; run: ScriptRun; startedAt: number; server: string };

interface Props {
  tab: TabDoc;
  active: boolean;
  theme: ThemeName;
  editorHeight: number;
  /** The user's own catalog and schema, for a tab that picked none. */
  defaults: Where;
  onChange: (patch: Partial<TabDoc>) => void;
  onStatus: (status: TabStatus) => void;
  onNewTab: () => void;
  onBenchmarkQuery: (query: { title: string; sql: string; catalog: string; schema: string }) => void;
  canOpenTab: boolean;
  onCloseTab: () => void;
  /** Ctrl/⌘+S and Save: the tab's saved query (asking a name the first time). */
  onSave?: (sql: string) => void;
  /** Save as…: a copy under a new name. */
  onSaveAs?: (sql: string) => void;
  /** The roles the user may act with (Run as); empty: no picker. */
  roles: readonly string[];
  /** The name of the other server this tab is on (shown in the toolbar); absent: this server. */
  serverName?: string;
  /** Connected servers this tab can switch to. */
  connections: readonly { id: string; label: string }[];
  onReady: (handle: TabHandle | undefined) => void;
  /** Run the whole text once the editor is ready (a table preview), then call onRunStarted. */
  runOnOpen?: boolean;
  onRunStarted?: () => void;
  /** Called after a run that may have created, dropped or attached something. */
  onCatalogChanged?: () => void;
  catalogVersion: number;
  /** The bar under the editor that resizes it (shared by every tab). */
  resizeHandle?: ReactNode;
}

const plural = (n: number, word: string) => `${n.toLocaleString()} ${word}${n === 1 ? "" : "s"}`;

function duration(ms: number): string {
  return ms < 1000 ? `${Math.round(ms)} ms` : `${(ms / 1000).toFixed(ms < 10_000 ? 2 : 1)} s`;
}

/**
 * One editor tab: its editor, toolbar and results, and its own Chargewire session (TabSession).
 * Tabs stay mounted while hidden, so a run in a background tab keeps going.
 */
export function EditorTab(props: Props) {
  const { tab, active, theme, editorHeight, onChange, onStatus } = props;
  const app = useSession();
  const tabSession = useMemo(
    () =>
      new TabSession(
        (where) =>
          app.openConnection({
            catalog: where.catalog,
            schema: where.schema,
            readOnly: where.readOnly,
            reconnect: false,
            server: tab.server,
            queryTag: null,
          }),
        async (conn) => {
          const row: unknown = (
            await conn.query("SELECT HARDCHARGER_CURRENT_SESSION() AS s", undefined, { queryTag: internalQueryTag })
          )
            .get(0)
            ?.toJSON();
          const id = (row as { s?: unknown } | undefined)?.s;
          return typeof id === "string" ? id : undefined;
        },
      ),
    [app, tab.server],
  );
  const [run, setRun] = useState<Run>({ kind: "idle" });
  // Runs finished in this tab (tests wait on it; data-runs).
  const [finished, setFinished] = useState(0);
  const [shown, setShown] = useState<number | "messages">(0);
  // Expand: the results fill the tab (the editor and its toolbar fold away) until Restore.
  const [expanded, setExpanded] = useState(false);
  const [notice, setNotice] = useState<string | undefined>();
  const cluster = useClusterConnection(tab.server);
  // The server's default as it is now, shown in the Distribution control ("Server default (Auto)").
  const serverDistribution = useServerDistributionDefault(tab.server, !!cluster && active);
  const [changingDistribution, setChangingDistribution] = useState(false);
  const distributionChange = useRef(false);
  // What a new session runs, shown before the tab's session opens.
  const { value: serverProfile, reread: rereadServerProfile } = useServerProfileDefault(
    tab.server,
    active,
    tabSession.profileChoice === undefined,
  );
  const [changingProfile, setChangingProfile] = useState(false);
  // Re-renders after a profile choice on a tab whose session isn't open yet (no new info then).
  const [, setProfileShown] = useState<string>();
  const profileChange = useRef(false);
  const [info, setInfo] = useState<SessionInfo | undefined>();
  const [changingMode, setChangingMode] = useState(false);
  const changingModeRef = useRef(false);
  const [catalogs, setCatalogs] = useState<string[] | undefined>();
  const [schemaList, setSchemaList] = useState<{ catalog: string; names: string[] } | undefined>();
  const [listingError, setListingError] = useState<string | undefined>();
  const editor = useRef<EditorApi | undefined>(undefined);
  const controller = useRef<AbortController | undefined>(undefined);
  const mounted = useRef(false);
  const latest = useRef(props);
  useEffect(() => {
    latest.current = props;
  });

  /**
   * The connection's default for new sessions ("Read-only sessions" when it was added; on this
   * server, "Start sessions read-only" at sign-in).
   */
  const connectionDefaultOf = (p: Props) => readOnlyDefault(app, p.tab.server, app.servers.find(p.tab.server)?.saved);
  /**
   * Where the tab's statements run, read when they start (a stale render's copy could ask an
   * open session for a mode it was not opened with). readOnly is what runReadOnly says: an open
   * session keeps the mode the server gave it; a new one (a replacement too) opens as the tab asks.
   */
  const whereOf = (p: Props): Where => ({
    catalog: p.tab.catalog || p.defaults.catalog,
    schema: p.tab.schema || p.defaults.schema,
    role: p.tab.role,
    readOnly: runReadOnly(tabSession.open, tabSession.readOnly, p.tab.readOnly ?? connectionDefaultOf(p)),
    // A session opened now (a replacement too) follows the tab's choice.
    openReadOnly: p.tab.readOnly ?? connectionDefaultOf(p),
  });
  const where = whereOf(props);
  const connectionDefault = connectionDefaultOf(props);
  const sessionId = info?.serverId ?? info?.id ?? "";
  const schemas = schemaList && schemaList.catalog === where.catalog ? schemaList.names : undefined;
  const transaction = info?.transaction ?? "none";
  const inTransaction = transaction !== "none";
  const running = run.kind === "running" || changingMode;
  const distribution = distributionView(info?.distribution, serverDistribution, tabSession.chosenDistribution);
  // A new server default changes what a session without its own mode runs: read the session
  // again so the control shows what it runs now, not what it ran at the last statement.
  useEffect(() => {
    if (
      !serverDistribution ||
      !tabSession.open ||
      controller.current ||
      distributionChange.current ||
      profileChange.current
    )
      return;
    let live = true;
    void tabSession
      .refresh(whereOf(latest.current))
      .catch(() => tabSession.info)
      .then((next) => {
        if (live && next) setInfo(next);
      });
    return () => {
      live = false;
    };
    // whereOf reads the latest props; a new default is the only trigger.
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [serverDistribution, tabSession]);
  const failed = run.kind === "done" && run.run.statements.some((s) => s.status === "error");

  const box = readOnlyBox({
    open: tabSession.open,
    sessionReadOnly: info?.readOnly,
    confirmed: tabSession.readOnly,
    requested: tab.readOnly ?? connectionDefault,
    connectionDefault,
    switching: changingMode,
    runAskedReadOnly: run.kind === "running" && run.askedReadOnly === true,
    running,
    inTransaction,
  });
  const tabReadOnly = box.checked || box.pending;
  const profile = profileView({
    session: tabSession.profile,
    choice: tabSession.profileChoice,
    serverDefault: serverProfile,
    readOnly: tabReadOnly || info?.readOnly === true,
  });
  const uploadOff = uploadUnavailable({ connectionReadOnly: connectionDefault, tabReadOnly });

  useEffect(() => {
    onStatus({ running, failed, transaction, sessionId, readOnly: tabReadOnly });
  }, [running, failed, transaction, sessionId, tabReadOnly, onStatus]);

  // The tab's session ends with the tab (closing it, or signing out).
  useEffect(() => {
    mounted.current = true;
    return () => {
      mounted.current = false;
      controller.current?.abort();
      void tabSession.close();
    };
  }, [tabSession]);

  // A fresh remote tab uses that connection's defaults immediately, before its first run.
  // Read the shared metadata session so this does not open the editor's own session.
  const connected = props.connections.some((connection) => connection.id === tab.server);
  useEffect(() => {
    if (!tab.server || !connected || tab.catalog || tab.schema) return;
    let live = true;
    app.servers
      .connection(tab.server)
      .then((conn) => conn.getSession())
      .then(
        (doc) => {
          const current = latest.current.tab;
          // A run or a manual selection made while the request was pending takes precedence.
          if (!live || tabSession.open || current.catalog || current.schema) return;
          const options = doc.options ?? {};
          latest.current.onChange({
            catalog: typeof options["catalog"] === "string" ? options["catalog"] : "",
            schema: typeof options["schema"] === "string" ? options["schema"] : "",
          });
        },
        (err: unknown) => {
          if (live) setListingError(errorMessage(err));
        },
      );
    return () => {
      live = false;
    };
  }, [app, tab.server, tab.catalog, tab.schema, connected, tabSession]);

  // The catalogs the user may see, and the schemas of the tab's catalog, for the pickers
  // (Chargewire metadata, as access control filters it).
  const listings = useMemo(() => listingsFor(app, tab.role, tab.server), [app, tab.role, tab.server]);
  useEffect(() => {
    let live = true;
    listings.catalogs().then(
      (names) => {
        if (!live) return;
        // DuckDB's own `system` catalog has nothing to work in (the schema browser hides it too).
        setCatalogs(names.filter((n) => n !== "system"));
        setListingError(undefined);
      },
      (err: unknown) => {
        if (!live || app.checkSignIn(err)) return;
        setCatalogs([]);
        setListingError(errorMessage(err));
      },
    );
    return () => {
      live = false;
    };
  }, [app, listings, props.catalogVersion]);

  const listSchemas = useCallback((catalog: string) => listings.schemas(catalog), [listings]);

  useEffect(() => {
    let live = true;
    const catalog = where.catalog;
    if (!catalog) return;
    listSchemas(catalog).then(
      (names) => live && setSchemaList({ catalog, names }),
      (err: unknown) => {
        if (!live || app.checkSignIn(err)) return;
        setSchemaList({ catalog, names: [] });
        setListingError(errorMessage(err));
      },
    );
    return () => {
      live = false;
    };
  }, [app, listSchemas, where.catalog, props.catalogVersion]);

  /** After a run: the session's transaction, and its catalog and schema (a USE shows here). */
  const readSession = useCallback(async () => {
    try {
      const at = whereOf(latest.current);
      const next = await tabSession.refresh(at);
      setInfo(next);
      if (next && (next.catalog !== at.catalog || next.schema !== at.schema)) {
        latest.current.onChange({ catalog: next.catalog, schema: next.schema });
      }
    } catch (err) {
      if (app.checkSignIn(err)) return;
      setInfo(undefined);
      if (err instanceof TransactionLostError || err instanceof SettingsLostError) setNotice(err.message);
    }
    // where is read when called; the tab's values are current then.
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [app, tabSession, where.catalog, where.schema]);

  // Whether this tab's session acts as System Admin, as it last answered (TabSession asks it
  // again whenever that may have changed). Tabs on this server tell the page, which offers the
  // admin pages while one does. Something refused as System Admin elsewhere (an admin page's
  // own session) has the tab ask again: now when idle, else when its run ends.
  const systemAdmin = info?.systemAdmin === true;
  const askSystemAdminAgain = useCallback(() => {
    tabSession.askSystemAdminAgain();
    setInfo(tabSession.info);
    if (!controller.current && !changingModeRef.current) void readSession();
  }, [tabSession, readSession]);
  useEffect(() => {
    if (tab.server) return;
    app.systemAdmin.report(tab.id, systemAdmin, askSystemAdminAgain);
  }, [app, tab.id, tab.server, systemAdmin, askSystemAdminAgain]);
  useEffect(() => {
    const tabs = app.systemAdmin;
    const id = tab.id;
    return () => tabs.forget(id);
  }, [app, tab.id, tab.server]);

  const execute = useCallback(
    async (statements: string[], range: monaco.IRange | undefined) => {
      if (
        controller.current ||
        distributionChange.current ||
        profileChange.current ||
        changingModeRef.current ||
        statements.length === 0
      )
        return;
      const abort = new AbortController();
      controller.current = abort;
      const startedAt = performance.now();
      setNotice(undefined);
      const at = whereOf(latest.current);
      setRun({
        kind: "running",
        startedAt,
        statement: 0,
        total: statements.length,
        rows: 0,
        cancelling: false,
        askedReadOnly: at.readOnly === true && !tabSession.readOnly,
      });
      editor.current?.highlight(range);
      let result: ScriptRun;
      try {
        result = await runScript({
          statements,
          rowLimit: tab.rowLimit,
          signal: abort.signal,
          execute: (sql, signal, onProgress) => tabSession.stream(at, sql, signal, onProgress),
          onProgress: (p) => setRun((r) => (r.kind === "running" ? { ...r, ...p } : r)),
          // A transaction statement or a failure changes the transaction: know it before the
          // next statement, in case the server loses the session in between.
          afterStatement: async (s) => {
            setRun((r) => (r.kind === "running" ? { ...r, statement: s.index + 1, rows: 0 } : r));
            if (s.status === "error" || s.status === "cancelled" || isTransactionStatement(s.sql)) {
              setInfo(await tabSession.refresh(at).catch(() => tabSession.info));
            }
          },
        });
      } finally {
        controller.current = undefined;
        editor.current?.highlight(undefined);
      }
      const stopped = result.stoppedAt === undefined ? undefined : result.statements[result.stoppedAt];
      if (stopped?.status === "error" && app.checkSignIn(stopped.error)) return;
      setRun({ kind: "done", run: result, startedAt, server: tab.server });
      setShown(result.resultSets.length > 0 ? result.resultSets.length - 1 : 0);
      if (result.resultSets.length === 0 && statements.length > 1) setShown("messages");
      await readSession();
      const notes: string[] = [];
      const replaced = tabSession.takeReplacedNote();
      if (replaced) notes.push(replaced);
      const catalogNote = tabSession.takeCatalogNote();
      if (catalogNote) notes.push(catalogNote);
      if (stopped?.status === "cancelled") {
        notes.push(cancelNote(result));
        if (tabSession.info?.transaction === "aborted") {
          notes.push("Cancelling aborted the open transaction: run Rollback to continue.");
        }
      }
      if (notes.length) setNotice(notes.join(" "));
      if (mayChangeCatalog(statements.join(";\n"))) latest.current.onCatalogChanged?.();
      setFinished((n) => n + 1);
    },
    // where and tab are read when a run starts (whereOf(latest.current)).
    // eslint-disable-next-line react-hooks/exhaustive-deps
    [app, tabSession, readSession, tab.rowLimit],
  );

  const runCurrent = useCallback(() => {
    const current = editor.current?.current();
    if (!current) {
      setNotice("Nothing to run: the cursor is not in a statement.");
      return;
    }
    void execute(current.statements, current.range);
  }, [execute]);

  const runAll = useCallback(() => {
    const all = editor.current?.all();
    if (!all) return;
    void execute(all.statements, all.range);
  }, [execute]);

  const cancel = () => {
    const c = controller.current;
    if (!c) return;
    setRun((r) => (r.kind === "running" ? { ...r, cancelling: true } : r));
    c.abort();
  };

  // A table preview opens with its SELECT and runs it once the editor is there.
  const [editorReady, setEditorReady] = useState(false);
  useEffect(() => {
    if (!props.runOnOpen || !editorReady) return;
    props.onRunStarted?.();
    runAll();
    // fires once per request; onRunStarted clears it
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [props.runOnOpen, editorReady]);

  useEffect(() => {
    if (active) editor.current?.focus();
  }, [active]);

  const pickCatalog = async (catalog: string) => {
    if (inTransaction) return;
    try {
      const names = await listSchemas(catalog);
      if (!mounted.current) return;
      onChange({ catalog, schema: names.includes("main") ? "main" : (names[0] ?? "") });
    } catch (err) {
      if (mounted.current && !app.checkSignIn(err)) setNotice(errorMessage(err));
    }
  };

  const pickSchema = (schema: string) => {
    if (!inTransaction) onChange({ catalog: where.catalog, schema });
  };

  // The tab's catalog and schema (a picker, the schema browser's "Use this catalog") become
  // the open session's at once; a session opens on them.
  useEffect(() => {
    const now = tabSession.info;
    if (
      !tabSession.open ||
      !now ||
      (now.catalog === where.catalog && now.schema === where.schema && now.role === where.role)
    ) {
      return;
    }
    if (now.transaction !== "none") return;
    let live = true;
    tabSession.setWhere(where).then(
      () => {
        if (live) setInfo(tabSession.info);
      },
      (err: unknown) => {
        if (!live || app.checkSignIn(err)) return;
        setNotice(errorMessage(err));
        // A catalog the server keeps for querying by name: the pickers go back to the session's.
        const kept = tabSession.info;
        if (err instanceof CatalogRefusedError && kept) {
          setInfo(kept);
          latest.current.onChange({ catalog: kept.catalog, schema: kept.schema });
        }
      },
    );
    return () => {
      live = false;
    };
    // where's parts are the dependencies.
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [where.catalog, where.schema, where.role, tabSession, app]);

  const switchConnection = (server: string) => {
    if (controller.current || distributionChange.current || profileChange.current || inTransaction) return;
    if (server === tab.server) return;
    if (!props.connections.some((connection) => connection.id === server)) return;
    // QueryPage remounts this tab on its new server, closing the old session and clearing
    // its results. Read Monaco directly so even the latest keystroke survives the switch.
    onChange({
      server,
      catalog: "",
      schema: "",
      role: "",
      readOnly: undefined,
      sql: editor.current?.value() ?? tab.sql,
    });
  };

  const changeReadOnly = async (checked: boolean) => {
    if (controller.current || distributionChange.current || profileChange.current || changingModeRef.current) return;
    if (!tabSession.open) {
      // The choice for the next session; a tab whose last session was read-only keeps that
      // for the next one until New session.
      if (!tabSession.readOnly) onChange({ readOnly: checked });
      return;
    }
    // One way, on an open session: only a tick does anything, and the server decides.
    if (!checked || inTransaction || info?.readOnly || tabSession.readOnly) return;
    changingModeRef.current = true;
    setChangingMode(true);
    try {
      setInfo(await tabSession.enableReadOnly(whereOf(latest.current)));
      onChange({ readOnly: true });
      setNotice("Read-only is enabled for this session.");
    } catch (err) {
      if (err instanceof ReadOnlyRefusedError) {
        // The server said no and left the session as it was: still open, still read-write.
        if (app.checkSignIn(err.cause)) return;
        setInfo(tabSession.info);
        setNotice(err.message);
      } else {
        if (app.checkSignIn(err)) return;
        setInfo(undefined);
        setNotice(errorMessage(err));
      }
    } finally {
      changingModeRef.current = false;
      setChangingMode(false);
    }
  };

  const pickDistribution = async (value: string) => {
    const mode = distributionMode(value);
    if (!mode && value !== "") return;
    // The server's default on a tab without a session yet: nothing to change.
    if (!mode && !tabSession.open) return;
    if (controller.current || distributionChange.current || profileChange.current) return;
    if (changingModeRef.current || tabReadOnly) return;
    distributionChange.current = true;
    setChangingDistribution(true);
    setNotice(undefined);
    try {
      await tabSession.setDistribution(where, mode);
      setInfo(tabSession.info);
      const note = tabSession.takeCatalogNote() ?? tabSession.takeReplacedNote();
      if (note) setNotice(note);
    } catch (err) {
      setInfo(tabSession.info);
      if (!app.checkSignIn(err)) setNotice(errorMessage(err));
    } finally {
      distributionChange.current = false;
      setChangingDistribution(false);
    }
  };

  const pickProfile = async (value: string) => {
    const mode = profileMode(value);
    if (!mode) return;
    if (controller.current || distributionChange.current || profileChange.current) return;
    if (changingModeRef.current || inTransaction || tabReadOnly) return;
    profileChange.current = true;
    setChangingProfile(true);
    setNotice(undefined);
    try {
      await tabSession.setProfile(whereOf(latest.current), mode);
      setInfo(tabSession.info);
      const note = tabSession.takeCatalogNote() ?? tabSession.takeReplacedNote();
      if (note) setNotice(note);
    } catch (err) {
      setInfo(tabSession.info);
      if (!app.checkSignIn(err)) setNotice(errorMessage(err));
    } finally {
      profileChange.current = false;
      setChangingProfile(false);
      setProfileShown(`${tabSession.profileChoice}/${tabSession.profile}`);
    }
  };

  const newSession = async () => {
    if (
      inTransaction &&
      !(await confirmDialog("The open transaction will be rolled back.", {
        title: "End this session?",
        okLabel: "End session",
        danger: true,
      }))
    ) {
      return;
    }
    await tabSession.close();
    setInfo(undefined);
    setNotice("Session ended. The next run starts a new one.");
  };

  const statementCount = useMemo(() => splitStatements(tab.sql).length, [tab.sql]);
  const done = run.kind === "done" ? run.run : undefined;
  const resultSets = done?.resultSets ?? [];
  const showTabs = !!done && (resultSets.length > 1 || done.statements.length > 1);
  const shownSet = typeof shown === "number" ? resultSets[shown] : undefined;
  const shownStatement = shownSet
    ? done?.statements[shownSet.statement]
    : done?.statements.length === 1
      ? done.statements[0]
      : undefined;
  const stopped = done?.stoppedAt === undefined ? undefined : done.statements[done.stoppedAt];
  const lockedTitle = inTransaction
    ? "Locked while a transaction is open: commit or roll back to change it"
    : undefined;

  return (
    <div
      className={`editor-tab${expanded ? " editor-tab-expanded" : ""}`}
      hidden={!active}
      data-testid="editor-tab"
      data-tab-id={tab.id}
      data-runs={finished}
      data-running={running || undefined}
    >
      <div className="editor-area" style={{ height: editorHeight }}>
        <SqlEditor
          completion={() => ({
            cache: listings,
            catalog: latest.current.tab.catalog || latest.current.defaults.catalog,
            schema: latest.current.tab.schema || latest.current.defaults.schema,
          })}
          value={tab.sql}
          theme={theme}
          onChange={(sql) => onChange({ sql })}
          onRun={runCurrent}
          onRunAll={runAll}
          onNewTab={props.onNewTab}
          onCloseTab={props.onCloseTab}
          {...(props.onSave ? { onSave: () => props.onSave?.(editor.current?.value() ?? tab.sql) } : {})}
          onReady={(api) => {
            editor.current = api;
            setEditorReady(!!api);
            // The tab on show starts with the cursor in its editor.
            if (api && latest.current.active) requestAnimationFrame(() => api.focus());
            props.onReady(
              api
                ? { insert: (text) => api.insert(text), focus: () => api.focus(), text: () => api.value() }
                : undefined,
            );
          }}
        />
      </div>
      {props.resizeHandle}
      <div className="toolbar">
        {run.kind === "running" ? (
          <button
            type="button"
            className="btn btn-danger"
            onClick={cancel}
            disabled={run.cancelling}
            data-testid="cancel-button"
            title="Stop the running statement on the server"
          >
            <Square size={13} /> {run.cancelling ? "Cancelling…" : "Cancel"}
          </button>
        ) : (
          <button
            type="button"
            className="btn btn-primary"
            disabled={changingMode || changingDistribution}
            onClick={runCurrent}
            data-testid="run-button"
            title="Run the statement at the cursor, or the selection (Ctrl/⌘+Enter)"
          >
            <Play size={14} /> Run
          </button>
        )}
        {statementCount > 1 && (
          <button
            type="button"
            className="btn btn-secondary"
            onClick={runAll}
            disabled={running || changingDistribution || changingMode}
            data-testid="run-all-button"
            title="Run every statement in order on this tab's session, stopping at the first error (⇧+Ctrl/⌘+Enter)"
          >
            <ListOrdered size={14} /> Run all ({statementCount.toLocaleString()})
          </button>
        )}
        <label className="toolbar-field" title={lockedTitle}>
          Catalog
          <select
            aria-label="Catalog"
            value={where.catalog}
            disabled={inTransaction || changingDistribution || !catalogs}
            onChange={(e) => void pickCatalog(e.target.value)}
          >
            {!catalogs && <option value={where.catalog}>Loading…</option>}
            {catalogs && where.catalog && !catalogs.includes(where.catalog) && (
              <option value={where.catalog}>{where.catalog}</option>
            )}
            {catalogs?.map((c) => (
              <option key={c} value={c}>
                {c}
              </option>
            ))}
          </select>
        </label>
        <label className="toolbar-field" title={lockedTitle}>
          Schema
          <select
            aria-label="Schema"
            value={where.schema}
            disabled={inTransaction || changingDistribution || !schemas}
            onChange={(e) => pickSchema(e.target.value)}
          >
            {!schemas && <option value={where.schema}>Loading…</option>}
            {schemas && where.schema && !schemas.includes(where.schema) && (
              <option value={where.schema}>{where.schema}</option>
            )}
            {schemas?.map((s) => (
              <option key={s} value={s}>
                {s}
              </option>
            ))}
          </select>
        </label>
        {cluster && (
          <label
            className="toolbar-field"
            title={
              lockedTitle ??
              "Only this tab: Off runs here; Auto distributes when worthwhile; Force requires a distributed plan."
            }
          >
            <Network size={14} aria-hidden="true" /> Distribution
            <select
              aria-label="Distribution mode"
              value={distribution.value}
              disabled={
                running || changingDistribution || changingProfile || changingMode || inTransaction || tabReadOnly
              }
              onChange={(e) => void pickDistribution(e.target.value)}
            >
              <option value="">{distribution.defaultLabel}</option>
              <option value="off">Off</option>
              <option value="auto">Auto</option>
              <option value="force">Force</option>
            </select>
          </label>
        )}
        {profile && (
          <label
            className="toolbar-field"
            title={
              lockedTitle ??
              "Only this tab: records each statement's query profile for SQL Monitor's profile and timeline. Detailed costs more."
            }
          >
            <ChartGantt size={14} aria-hidden="true" /> Profile
            <select
              aria-label="Query profile"
              value={profile}
              disabled={running || changingProfile || changingDistribution || inTransaction}
              onChange={(e) => void pickProfile(e.target.value)}
              onFocus={rereadServerProfile}
              onPointerDown={rereadServerProfile}
            >
              <option value="off">Off</option>
              <option value="standard">Standard</option>
              <option value="detailed">Detailed</option>
            </select>
          </label>
        )}
        {cluster && active && <ClusterAvailability server={tab.server} />}
        <BenchmarkQueries
          listings={listings}
          catalog={where.catalog}
          schema={where.schema}
          version={props.catalogVersion}
          active={active}
          disabled={!props.canOpenTab}
          onOpen={props.onBenchmarkQuery}
        />
        <button
          type="button"
          className="btn btn-secondary"
          onClick={() =>
            requestUpload({ catalog: where.catalog, schema: where.schema, role: tab.role, server: tab.server })
          }
          title={uploadOff ?? "Load a CSV / Excel / Parquet / JSON / Arrow file into a table"}
          data-testid="upload-button"
          disabled={running || uploadOff !== undefined}
        >
          <FileUp size={14} /> Upload data
        </button>
        <label
          className="toolbar-field"
          title={
            running
              ? "Wait for the run to finish or cancel it before changing connection"
              : (lockedTitle ?? "The connection this tab runs on")
          }
        >
          Connection
          <select
            aria-label="Connection"
            data-testid="tab-connection"
            value={tab.server}
            disabled={running || changingDistribution || inTransaction}
            onChange={(e) => switchConnection(e.target.value)}
          >
            {!props.connections.some((connection) => connection.id === tab.server) && (
              <option value={tab.server} disabled>
                {props.serverName ?? "Choose a connection"}
              </option>
            )}
            {props.connections.map((connection) => (
              <option key={connection.id} value={connection.id}>
                {connection.label}
              </option>
            ))}
          </select>
        </label>
        {systemAdmin && (
          <span
            className="chip chip-system-admin"
            data-testid="tab-system-admin"
            title={
              "This tab's session acts as System Admin (SET ROLE SYSTEM ADMIN): it does what the administrator " +
              "does, and no grant, row policy or mask applies to it. RESET ROLE ends it."
            }
          >
            <ShieldAlert size={13} /> System Admin
          </span>
        )}
        {props.roles.length > 0 && !tab.server && (
          <label className="toolbar-field" title={lockedTitle ?? "The role this tab acts with (SET ROLE)"}>
            Run as
            <select
              aria-label="Run as"
              value={tab.role}
              disabled={inTransaction || changingDistribution}
              onChange={(e) => onChange({ role: e.target.value })}
            >
              <option value="">All my roles</option>
              {tab.role && !props.roles.includes(tab.role) && <option value={tab.role}>{tab.role}</option>}
              {props.roles.map((r) => (
                <option key={r} value={r}>
                  {r}
                </option>
              ))}
            </select>
          </label>
        )}
        <label className="toolbar-field">
          Row limit
          <select
            aria-label="Row limit"
            value={tab.rowLimit}
            onChange={(e) => onChange({ rowLimit: Number(e.target.value) })}
          >
            {rowLimits.map((n) => (
              <option key={n} value={n}>
                {n.toLocaleString()}
              </option>
            ))}
          </select>
        </label>
        {props.onSave && (
          <span className="button-pair">
            <button
              type="button"
              className="btn btn-secondary"
              onClick={() => props.onSave?.(editor.current?.value() ?? tab.sql)}
              title="Save the tab's SQL as a saved query (Ctrl/⌘+S)"
              data-testid="save-button"
            >
              <Save size={14} /> Save
            </button>
            <button
              type="button"
              className="btn btn-secondary"
              onClick={() => props.onSaveAs?.(editor.current?.value() ?? tab.sql)}
              title="Save a copy under a new name"
              aria-label="Save as…"
            >
              Save as…
            </button>
          </span>
        )}
        <span className="toolbar-spacer" />
        <span className="toolbar-hint">
          Ctrl/⌘+Enter runs the statement at the cursor (or the selection) · ⇧ runs all · Alt+N new tab · Alt+W close
          tab
        </span>
      </div>

      <div className="session-bar" data-testid="session-bar">
        {info && (
          <button
            type="button"
            className="chip chip-button mono"
            data-testid="session-chip"
            title={`Session ${sessionId}: the server's log lines, audit records and KILL SESSION name it so (Chargewire session ${info.id}). Click to copy.`}
            onClick={() =>
              void copyText(sessionId).then((ok) =>
                setNotice(ok ? "Session id copied." : "The browser refused the copy."),
              )
            }
          >
            Session {sessionId.replace(/^s_/, "").slice(0, 8)} <Copy size={11} />
          </button>
        )}
        <div className="session-mode" data-testid="read-only-mode" data-state={box.state}>
          <label>
            <input
              type="checkbox"
              ref={(input) => {
                // Neither checked nor unchecked while the server's answer is awaited.
                if (input) input.indeterminate = box.pending;
              }}
              checked={box.checked}
              aria-busy={box.pending || undefined}
              disabled={box.disabled || changingDistribution}
              onChange={(e) => void changeReadOnly(e.target.checked)}
            />
            <span>Read-only</span>
          </label>
          <span className="session-mode-note">{box.note}</span>
        </div>
        {transaction === "open" && (
          <>
            <span className="badge badge-warn" data-testid="in-transaction">
              In transaction
            </span>
            <button
              type="button"
              className="btn btn-ghost btn-sm"
              disabled={running || changingDistribution || changingMode}
              onClick={() => void execute(["COMMIT"], undefined)}
            >
              <Check size={14} /> Commit
            </button>
            <button
              type="button"
              className="btn btn-ghost btn-sm"
              disabled={running || changingDistribution || changingMode}
              onClick={() => void execute(["ROLLBACK"], undefined)}
            >
              <Undo2 size={14} /> Rollback
            </button>
          </>
        )}
        {transaction === "aborted" && (
          <>
            <span className="badge badge-danger" data-testid="transaction-failed">
              Transaction failed — Rollback to continue
            </span>
            <button
              type="button"
              className="btn btn-ghost btn-sm"
              disabled={running || changingDistribution || changingMode}
              onClick={() => void execute(["ROLLBACK"], undefined)}
            >
              <Undo2 size={14} /> Rollback
            </button>
          </>
        )}
        <span className="toolbar-spacer" />
        <button
          type="button"
          className="btn btn-ghost btn-sm"
          disabled={running || changingDistribution || changingMode}
          onClick={() => void newSession()}
          title="End this tab's session (rolling back an open transaction); the next run starts a new one"
        >
          <RotateCcw size={13} /> New session
        </button>
      </div>

      {notice && (
        <div className="notice" role="status" data-testid="tab-notice">
          <Info size={14} />
          <span>{notice}</span>
        </div>
      )}
      {listingError && <p className="listing-note">Catalog and schema lists are unavailable: {listingError}</p>}

      <section className="results" aria-label="Query results">
        <div className="results-bar">
          <Status run={run} />
          {shownStatement && <ExecutionIndicator distribution={shownStatement.distribution} cluster={!!cluster} />}
          {done && (
            <QueryDetailsLink
              executionId={
                (shownSet
                  ? done.statements[shownSet.statement]
                  : done.statements.length === 1
                    ? done.statements[0]
                    : undefined
                )?.executionId
              }
              server={run.kind === "done" ? run.server : ""}
            />
          )}
        </div>
        {stopped?.status === "error" && (
          <div className="result-error" role="alert" data-testid="query-error">
            <strong>
              {done && done.statements.length > 1
                ? `Statement ${stopped.index + 1} of ${done.statements.length} failed`
                : errorCode(stopped.error)}
            </strong>
            <pre>{errorMessage(stopped.error)}</pre>
          </div>
        )}
        {showTabs && done && (
          <div className="result-tabs" role="tablist" aria-label="Result sets">
            {resultSets.map((rs, i) => (
              <button
                key={rs.statement}
                type="button"
                role="tab"
                aria-selected={shown === i}
                className={`result-tab${shown === i ? " result-tab-active" : ""}`}
                title={done.statements[rs.statement]?.sql}
                onClick={() => setShown(i)}
              >
                Result {i + 1}
                <span className="result-tab-detail">
                  {" "}
                  · {statementPreview(done.statements[rs.statement]?.sql ?? "", 32)} ({plural(rs.table.numRows, "row")})
                </span>
              </button>
            ))}
            <button
              type="button"
              role="tab"
              aria-selected={shown === "messages"}
              className={`result-tab${shown === "messages" ? " result-tab-active" : ""}`}
              onClick={() => setShown("messages")}
            >
              Messages
            </button>
          </div>
        )}
        <div className="results-body">
          {done && shown === "messages" && showTabs ? (
            <ol className="run-messages" data-testid="messages">
              {done.statements.map((s) => (
                <li key={s.index} className={`run-message message-${s.status}`}>
                  <span className="message-n">{s.index + 1}.</span>
                  <span className="message-sql mono" title={s.sql}>
                    {statementPreview(s.sql, 120)}
                  </span>
                  <span className="message-result">
                    {messageFor(s)}
                    {s.status !== "not-run" ? ` · ${duration(s.elapsedMs)}` : ""}
                  </span>
                  {s.status !== "not-run" && <ExecutionIndicator distribution={s.distribution} cluster={!!cluster} />}
                  <QueryDetailsLink executionId={s.executionId} server={run.kind === "done" ? run.server : ""} />
                </li>
              ))}
            </ol>
          ) : shownSet ? (
            <ResultView
              key={`${run.kind === "done" ? run.startedAt : 0}:${shown}`}
              table={shownSet.table}
              truncatedAt={shownSet.truncated ? tab.rowLimit : undefined}
              expanded={expanded}
              onExpand={setExpanded}
            />
          ) : done && done.statements.some((s) => s.omitted) && typeof shown === "number" ? (
            <div className="result-message">
              This result set was too large to keep with the others. Run that statement on its own to see it.
            </div>
          ) : done && stopped === undefined ? (
            <div className="result-message" data-testid="query-message">
              {doneMessage(done)}
            </div>
          ) : run.kind === "idle" ? (
            <div className="result-message result-empty">Run a query to see its results here.</div>
          ) : run.kind === "running" ? (
            <QueryProgress
              document={run.document}
              rows={run.rows}
              receiving={run.receiving}
              cancelling={run.cancelling}
            />
          ) : null}
        </div>
      </section>
    </div>
  );
}

function errorCode(err: unknown): string {
  const code = (err as { code?: unknown } | undefined)?.code;
  return typeof code === "string" ? code.replaceAll("_", " ") : "error";
}

function doneMessage(run: ScriptRun): string {
  const last = run.statements.at(-1);
  if (run.statements.length > 1) return `${plural(run.statements.length, "statement")} ran.`;
  if (last?.status === "update") {
    return last.rowsAffected === null || last.rowsAffected === undefined
      ? "Done."
      : `${plural(last.rowsAffected, "row")} changed.`;
  }
  return "Done.";
}

function Status({ run }: { run: Run }) {
  const startedAt = run.kind === "running" ? run.startedAt : 0;
  const [now, setNow] = useState(startedAt);
  useEffect(() => {
    if (run.kind !== "running") return;
    const t = window.setInterval(() => setNow(performance.now()), 100);
    return () => window.clearInterval(t);
  }, [run.kind]);
  let text = "";
  if (run.kind === "running") {
    const which = run.total > 1 ? ` statement ${Math.min(run.statement + 1, run.total)} of ${run.total},` : "";
    text = `${run.cancelling ? "Cancelling" : "Running"}…${which} ${duration(Math.max(0, now - run.startedAt))}${run.rows ? `, ${plural(run.rows, "row")}` : ""}`;
  } else if (run.kind === "done") {
    const r = run.run;
    const stopped = r.stoppedAt === undefined ? undefined : r.statements[r.stoppedAt];
    const parts: string[] = [];
    const last = r.resultSets.at(-1);
    if (r.statements.length === 1) {
      const s = r.statements[0]!;
      if (s.status === "rows") parts.push(plural(s.rows ?? 0, "row"));
      else if (s.status === "update" && s.rowsAffected != null) parts.push(`${plural(s.rowsAffected, "row")} affected`);
    } else {
      parts.push(plural(r.statements.filter((s) => s.status !== "not-run").length, "statement"));
      if (last) parts.push(plural(r.resultSets.length, "result set"));
    }
    const verb =
      stopped?.status === "error" ? "Failed after" : stopped?.status === "cancelled" ? "Cancelled after" : "in";
    text = `${parts.join(" · ")}${parts.length ? " " : ""}${verb} ${duration(r.elapsedMs)}`;
  }
  return (
    <span className="results-status" data-testid="results-status" aria-live="polite">
      {text}
    </span>
  );
}
