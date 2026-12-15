import { clusterSetup, clusterOptions, clusterJoining, guidedClusterKeys, localClusterNodes, localClusterNote } from "./cluster";
import { invoke, isTauri } from "@tauri-apps/api/core";
import { listen } from "@tauri-apps/api/event";
import { stringify } from "yaml";
import { version as appVersion } from "../package.json";
import { connectionPanel, bindConnectionPanel } from "./connectionPanel";
import { localAdminCard, localAdminDialog, bindLocalAdmin, forgetRevealedPassword, confirmingNewPassword, type LocalAdminStatus } from "./localAdmin";
import { updateBadge, updateAbout, updateDialogs, bindUpdates, startUpdates } from "./updates";
import { defaultNetwork, minPasswordCharacters, storedSecret, networkErrors, certificateCovers, lostAddress, normalHost, isGizmoDataCloudHost, type NetworkSettings, type NetworkInfo, type GeneratedCertificate, type WorkspaceTrust } from "./network";
import { parseConfiguration, exportConfiguration, optionChoices, choiceValue, duckdbEntries, type ServerOption } from "./configuration";
import "./style.css";
import "./palette.css";

/** A remote server, as the SQL workspace's Add a server dialog saves it (never a password). */
interface RemoteServer { id: string; name: string; host: string; port: number; tls: boolean; prefix: string; trust: boolean; fingerprint: string; username: string; timeout: number }
interface Settings { port: number; start_on_open: boolean; server_options: Record<string, unknown>; network?: NetworkSettings; remote_servers?: RemoteServer[] }
interface Status {
  running: boolean; pid: number | null; port: number; endpoint: string;
  database: string; logFile: string; uptimeSeconds: number; databaseBytes: number;
  version: string; error: string | null; settings: Settings;
  settingsPending?: boolean; generatedCertificate?: GeneratedCertificate | null;
  pendingNetwork?: boolean | null;
  /** A server this app started in an earlier run that is still running (issue #28). */
  leftover?: { pid: number; host: string; port: number } | null;
  /** Only this computer: the administrator's user name (the password only on Reveal or Copy). */
  localAdmin?: LocalAdminStatus | null;
  /** Network access with a saved administrator password under 12 characters (set before 2.14.0). */
  networkPasswordShort?: boolean;
}

const native = isTauri();
const linux = native && navigator.platform.startsWith("Linux");
const designPreview = !native && new URLSearchParams(location.search).get("preview") === "1";
const app = document.querySelector<HTMLDivElement>("#app")!;
let tab = "server";
let busy = false;
let current: Status | null = null;
let error = "";
let login = false;
let schema: ServerOption[] = [];
let settingsNotice = "";
let settingsSearch = "";
let draft: Record<string, string> | null = null;
let draftDirty = false;
let pendingUpdate: Promise<void> = Promise.resolve();
let markedNetwork: boolean | null = null;
/** The remote servers as edited (rows added or removed since the last render); null: as saved. */
let remoteRows: RemoteServer[] | null = null;
let detectedNetwork: NetworkInfo | null = null;
let generatedCertificate: GeneratedCertificate | null = null;
let fieldErrors: Record<string, string> = {};
let workspaceTrust: WorkspaceTrust | null = null;
let pendingControl: "stop" | "restart" | null = null;
let liveTail = localStorage.getItem("hardcharger-desktop:live-tail") !== "false";
let logsText: string | null = null;
let logsUpdated = "";
let logsLoading = false;
let logScroll = 0;
let logFollowing = true;
let pendingImport: Record<string, unknown> | null = null;
let theme = localStorage.getItem("hardcharger-desktop:theme") ?? "system";
/** The app's text size (every window's zoom, #55); null until the native side answers. */
let zoom: { level: number; levels: number[] } | null = null;
const mac = navigator.userAgent.includes("Mac");
document.documentElement.dataset.theme = theme;

const icons: Record<string, string> = {
  server: '<rect x="3" y="3" width="18" height="7" rx="2"/><rect x="3" y="14" width="18" height="7" rx="2"/><path d="M7 6.5h.01M7 17.5h.01M11 6.5h6M11 17.5h6"/>',
  workspace: '<path d="m5 6 5 6-5 6m8 0h6"/>',
  logs: '<path d="M8 6h13M8 12h13M8 18h13M3 6h.01M3 12h.01M3 18h.01"/>',
  settings: '<path d="M12 8a4 4 0 1 0 0 8 4 4 0 0 0 0-8Z"/><path d="m9 3-1 3-3 1-2 3 2 2-1 3 2 3h3l2 3 3-1 1-3 3-1 2-3-2-2 1-3-2-3h-3l-2-2Z"/>',
  arrow: '<path d="M5 12h14m-6-6 6 6-6 6"/>',
  play: '<path d="m8 5 11 7-11 7Z"/>',
  stop: '<rect x="6" y="6" width="12" height="12" rx="1"/>',
  restart: '<path d="M20 11a8 8 0 1 0-2 7M20 4v7h-7"/>',
  folder: '<path d="M3 7V5a1 1 0 0 1 1-1h5l2 3h9a1 1 0 0 1 1 1v11a1 1 0 0 1-1 1H4a1 1 0 0 1-1-1Z"/>',
  shield: '<path d="m12 3 8 4v5c0 5-8 9-8 9s-8-4-8-9V7Z"/><path d="m8 12 3 3 5-6"/>',
  info: '<circle cx="12" cy="12" r="9"/><path d="M12 11v6m0-10h.01"/>',
};
const icon = (name: string) => `<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">${icons[name] ?? icons.info}</svg>`;
const esc = (text: string | number) => String(text).replace(/[&<>"']/g, c => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" })[c]!);
const picture = (name: string, alt: string, className = "") => `<span class="brand-image ${className}"><img class="brand-light" src="/brand/${name}-light.${name === "header" ? "svg" : "webp"}" alt="${alt}"><img class="brand-dark" src="/brand/${name}-dark.${name === "header" ? "svg" : "webp"}" alt="${alt}"></span>`;
const uptime = (n: number) => n < 60 ? `${n}s` : n < 3600 ? `${Math.floor(n / 60)}m ${n % 60}s` : `${Math.floor(n / 3600)}h ${Math.floor(n % 3600 / 60)}m`;
const bytes = (n: number) => n < 1024 * 1024 ? `${(n / 1024).toFixed(0)} KB` : `${(n / 1024 / 1024).toFixed(1)} MB`;

function button(action: string, label: string, glyph: string, primary = false, disabled = false) {
  return `<button data-action="${action}" class="button ${["start", "stop", "restart"].includes(action) ? `control-${action}` : ""} ${primary ? "primary" : ""}" ${disabled || busy || !native ? "disabled" : ""}>${icon(glyph)}${label}</button>`;
}

function formValues(): Record<string, string> | null {
  const form = document.querySelector<HTMLFormElement>("#settings-form");
  if (!form) return null;
  return Object.fromEntries(Array.from(form.elements).filter((e): e is HTMLInputElement | HTMLSelectElement | HTMLTextAreaElement =>
    (e instanceof HTMLInputElement || e instanceof HTMLSelectElement || e instanceof HTMLTextAreaElement) && !!e.name
  ).map(e => [e.name, e instanceof HTMLInputElement && e.type === "checkbox" ? e.checked ? "on" : "" : e.value]));
}

function rememberDraft() { if (draftDirty) draft = formValues() ?? draft; }

function restoreDraft() {
  if (!draftDirty || !draft) return;
  const form = document.querySelector<HTMLFormElement>("#settings-form");
  for (const [name, value] of Object.entries(draft)) {
    const field = form?.elements.namedItem(name);
    if (field instanceof HTMLInputElement && field.type === "checkbox") field.checked = value === "on";
    else if (field instanceof HTMLInputElement || field instanceof HTMLSelectElement || field instanceof HTMLTextAreaElement) field.value = value;
  }
  form?.querySelectorAll<HTMLInputElement>("[data-override]").forEach(input => {
    const field = document.getElementById(`option:${input.dataset.override}`) as HTMLInputElement | null;
    if (field) field.disabled = !input.checked || !!current?.running || busy;
  });
}

function markDirty() {
  draftDirty = true;
  draft = formValues() ?? draft;
  const network = draft?.["network-mode"] === "network";
  if (native && (!current?.settingsPending || markedNetwork !== network)) {
    if (current) current.settingsPending = true;
    markedNetwork = network;
    pendingUpdate = pendingUpdate.then(() => invoke<void>("settings_pending", { pending: true, network }));
    void pendingUpdate.catch(showFormError);
  }
  const notice = document.querySelector<HTMLElement>(".pending-settings");
  if (notice) {
    notice.hidden = false;
    const text = notice.querySelector("p");
    if (text) text.textContent = "Changes are not saved. Save before starting; network setup never falls back to local mode.";
  }
  document.querySelector<HTMLElement>("#save-state")?.replaceChildren(document.createTextNode("Unsaved changes"));
  // "Settings saved" no longer describes the form once it changes again.
  settingsNotice = "";
  document.querySelector(".settings-notice")?.remove();
  if (!lostAddress(effectiveNetwork(), detectedNetwork)) document.querySelector(".address-change")?.remove();
  updateCoverage();
}

/** The network settings the form currently describes: the unsaved draft, else the saved ones. */
function effectiveNetwork(): NetworkSettings | undefined {
  const saved = current?.settings.network;
  if (!saved || !draftDirty || !draft) return saved;
  return { ...saved, enabled: draft["network-mode"] === "network", server_name: draft["network-name"] ?? saved.server_name };
}

/** The certificate this app generated for the given certificate path, if it made that one. */
function knownCertificate(path: string): GeneratedCertificate | null {
  return [generatedCertificate, current?.generatedCertificate].find(c => c && c.certificate === path.trim()) ?? null;
}

/** Why the form's generated certificate won't work for its server address, or "". */
function coverageProblem(values: Record<string, string> | null): string {
  if (!values || values["network-mode"] !== "network" || values["network-transport"] !== "tls") return "";
  const name = (values["network-name"] ?? "").trim();
  const certificate = knownCertificate(values["network-cert"] ?? "");
  if (!name || !certificate || certificateCovers(certificate, name)) return "";
  return `This certificate doesn't cover ${name}: it was generated for an earlier address. Generate a new certificate, or clients will refuse the connection.`;
}

function updateCoverage() {
  const warning = document.querySelector<HTMLElement>("#certificate-coverage");
  if (!warning) return;
  const problem = coverageProblem(formValues() ?? draft);
  warning.textContent = problem;
  warning.hidden = !problem;
}

function readSettings(): Settings {
  rememberDraft();
  const data = formValues() ?? draft;
  if (!data) throw new Error("Review and save your settings before starting.");
  const port = Number(data.port);
  if (!Number.isInteger(port) || port < 1024 || port > 65535) throw new Error("Choose a port between 1024 and 65535.");
  const options: Record<string, unknown> = {};
  const clusterSupported = schema.some(o => o.name === "cluster_port");
  for (const option of schema.filter(o => !o.managed && o.name !== "port")) {
    if (clusterSupported && guidedClusterKeys.has(option.name)) continue;
    if (data[`use:${option.name}`] !== "on") continue;
    const text = data[`option:${option.name}`] ?? "";
    const choices = optionChoices(option);
    if (choices?.length && choiceValue(option, text) === undefined) throw new Error(`${option.name} must be one of: ${choices.join(", ")}.`);
    if (option.secret && text === "" && current?.settings.server_options[option.name] === "__HARDCHARGER_STORED_SECRET__") options[option.name] = "__HARDCHARGER_STORED_SECRET__";
    else if (option.type === "integer") {
      const value = Number(text);
      if (!text.trim() || !Number.isSafeInteger(value)) throw new Error(`${option.name} must be an integer.`);
      options[option.name] = value;
    } else if (option.type === "boolean") options[option.name] = text === "true";
    else if (option.type === "list") {
      const entries = text.split("\n").filter(v => v !== "");
      options[option.name] = option.name === "duckdb" ? duckdbEntries(entries, option) : entries;
    }
    else options[option.name] = text;
  }
  const previous = current?.settings.network ?? defaultNetwork;
  const network: NetworkSettings = {
    enabled: data["network-mode"] === "network", listen_address: data["network-listen"].trim(),
    server_name: data["network-name"].trim(), tls: data["network-transport"] === "tls",
    tls_cert: data["network-cert"].trim(), tls_key: data["network-key"].trim(), username: data["network-user"].trim(),
    password: data["network-password"] || (previous.password === storedSecret ? previous.password : ""),
  };
  if (clusterSupported) {
    Object.assign(options, clusterOptions(data, { ...current?.settings.server_options, rbac_store_uri: options.rbac_store_uri }, port, network.enabled));
  }
  const remote_servers = readRemoteServers(data);
  fieldErrors = networkErrors(network);
  const coverage = coverageProblem(data);
  if (coverage && !fieldErrors["network-cert"]) fieldErrors["network-cert"] = coverage;
  if (Object.keys(fieldErrors).length) {
    tab = "settings";
    render();
    throw new Error(`Network setup is incomplete. ${Object.values(fieldErrors).join(" ")}`);
  }
  return { port, start_on_open: data.start === "on", server_options: options, network, remote_servers };
}

/** The remote servers as the form holds them: a row per saved or added server, URL required. */
function readRemoteServers(data: Record<string, string>): RemoteServer[] {
  const out: RemoteServer[] = [];
  currentRemoteRows(data).forEach((row, i) => {
    const name = row.name.trim(), host = row.host.trim();
    if (!name && !host) return; // an empty row is dropped
    const label = name || host || String(i + 1);
    if (!host) throw new Error(`Remote server ${label}: enter its host.`);
    if (/[\s/\\@?#]/.test(host)) throw new Error(`Remote server ${label}: the host is a name or an address, without a scheme, path or spaces.`);
    if (!Number.isInteger(row.port) || row.port < 1 || row.port > 65535) throw new Error(`Remote server ${label}: the port is a number from 1 to 65535.`);
    const fingerprint = row.trust ? row.fingerprint.trim() : "";
    if (fingerprint && !/^[0-9a-f]{64}$/i.test(fingerprint.replace(/[:\s-]/g, ""))) throw new Error(`Remote server ${label}: the fingerprint must be the certificate's SHA-256 (64 hex digits), or empty to see it when the workspace first connects.`);
    out.push({ ...row, name: name || host, host, trust: row.tls && row.trust, fingerprint });
  });
  return out;
}

/** The remote-server rows as the form shows them now (edited values included). */
function currentRemoteRows(data: Record<string, string> = formValues() ?? {}): RemoteServer[] {
  const rows = remoteRows ?? current?.settings.remote_servers ?? [];
  return rows.map((row, i) => {
    const tls = data[`remote-tls-${i}`] !== undefined ? data[`remote-tls-${i}`] === "on" : row.tls;
    return {
      ...row,
      name: data[`remote-name-${i}`] ?? row.name,
      host: data[`remote-host-${i}`] ?? row.host,
      port: data[`remote-port-${i}`] !== undefined ? Number(data[`remote-port-${i}`]) : row.port,
      tls,
      trust: tls && (data[`remote-trust-${i}`] !== undefined ? data[`remote-trust-${i}`] === "on" : row.trust),
      fingerprint: data[`remote-fingerprint-${i}`] ?? row.fingerprint,
    };
  });
}

function remoteServersView(s: Status | null) {
  const rows = remoteRows ? currentRemoteRows() : s?.settings.remote_servers ?? [];
  const disabled = !native || busy ? "disabled" : "";
  // The section sits beside the settings form: its fields belong to the form by attribute.
  // The same fields as the workspace's Add a server dialog: host and port, Use TLS, Trust.
  const row = (r: RemoteServer, i: number) => `<div class="remote-row" data-remote-row="${i}">
      <label class="field remote-name"><span>Display name</span><input form="settings-form" name="remote-name-${i}" value="${esc(r.name)}" placeholder="Warehouse" ${disabled}></label>
      <label class="field remote-host"><span>Host</span><input form="settings-form" name="remote-host-${i}" value="${esc(r.host)}" placeholder="db.example.com" spellcheck="false" ${disabled}></label>
      <label class="field remote-port"><span>Port</span><input form="settings-form" name="remote-port-${i}" type="number" min="1" max="65535" value="${r.port}" ${disabled}></label>
      <div class="remote-checks"><label class="check-row"><input form="settings-form" type="checkbox" name="remote-tls-${i}" ${r.tls ? "checked" : ""} ${disabled}><span>Use TLS</span></label>
      <label class="check-row"><input form="settings-form" type="checkbox" name="remote-trust-${i}" ${r.trust ? "checked" : ""} ${disabled || !r.tls ? "disabled" : ""}><span>Trust this server's certificate</span></label>
      <span class="remote-lock remote-lock-${!r.tls ? "plaintext" : r.trust ? "fingerprint" : "verified"}" title="${!r.tls ? "Plain HTTP: nothing is encrypted" : r.trust ? "TLS, the certificate trusted by its fingerprint" : "TLS, verified against trusted roots"}">${!r.tls ? "Not encrypted" : r.trust ? "Trusted by fingerprint" : "Verified"}</span></div>
      <label class="field remote-fingerprint" ${r.trust ? "" : "hidden"}><span>SHA-256 fingerprint (optional)</span><input form="settings-form" name="remote-fingerprint-${i}" value="${esc(r.fingerprint)}" placeholder="aa:bb:… (empty: shown when the workspace first connects)" spellcheck="false" ${disabled}></label>
      <button type="button" class="button" data-remove-remote="${i}" ${disabled}>Remove</button>
    </div>`;
  return `<section class="card detail-card remote-servers" aria-label="Remote servers"><div class="section-heading"><div><h3>Remote servers</h3><p>Other Hardcharger servers the SQL workspace lists, with the same fields as its Add a server dialog. Addresses and how each certificate is trusted; you sign in to each one in the workspace, where Remember password keeps a password in your keychain. Saved with the settings; the local server need not run.</p></div></div>
    ${rows.length ? rows.map(row).join("") : '<p class="muted" data-no-remotes>No remote servers yet.</p>'}
    <button type="button" class="button" id="add-remote" ${disabled}>Add a remote server</button>
  </section>`;
}

function displayFieldErrors() {
  for (const name of ["network-listen", "network-name", "network-user", "network-password", "network-cert", "network-key"]) {
    const field = document.querySelector<HTMLInputElement>(`[name="${name}"]`);
    const text = document.getElementById(`${name}-error`);
    field?.setAttribute("aria-invalid", String(!!fieldErrors[name]));
    field?.setAttribute("aria-describedby", `${name}-error`);
    if (text) { text.textContent = fieldErrors[name] ?? ""; text.hidden = !fieldErrors[name]; }
  }
}

async function stopLeftover() {
  busy = true; error = ""; render();
  try { current = await invoke<Status>("stop_leftover"); }
  catch (e) { showError(e); }
  finally { busy = false; render(); }
}

async function discardSettings() {
  if (busy) return;
  try {
    await pendingUpdate.catch(() => {});
    if (native) await invoke("settings_pending", { pending: false });
    if (current) { current.settingsPending = false; current.pendingNetwork = null; }
    markedNetwork = null; remoteRows = null;
    draft = null; draftDirty = false; fieldErrors = {}; generatedCertificate = null; error = ""; settingsNotice = "";
    render();
  } catch (e) { showError(e); }
}

async function detectNetwork() {
  try { detectedNetwork = await invoke<NetworkInfo>("network_info"); render(); }
  catch (e) { showFormError(e); }
}

/** Re-reads this computer's addresses in the background; renders only when they changed. */
async function loadNetwork() {
  try {
    const info = await invoke<NetworkInfo>("network_info");
    if (!info || !Array.isArray(info.addresses)) return;
    const changed = JSON.stringify(info) !== JSON.stringify(detectedNetwork);
    detectedNetwork = info;
    // Never re-render under the user's cursor or a dialog; the next render shows it.
    if (changed && !busy && !pendingControl && !workspaceTrust && !document.activeElement?.closest("#settings-form")) render();
  } catch { /* the Detect button reports errors */ }
}

/**
 * Moves a server whose saved IP address this computer lost (DHCP gave it a new one) to the
 * detected one: also the listen address when it was pinned to the old one, and a new certificate
 * when the old one was generated here (it can't cover the new address). Saves unless other
 * unsaved changes are pending, which stay for the user to review.
 */
async function switchAddress(address: string) {
  if (busy || current?.running) return;
  const hadEdits = draftDirty;
  tab = "settings"; error = ""; render();
  const form = document.querySelector<HTMLFormElement>("#settings-form");
  const field = (name: string) => form?.elements.namedItem(name) as HTMLInputElement | null;
  const name = field("network-name"), listen = field("network-listen");
  if (!name) return;
  const lost = normalHost(name.value);
  name.value = address;
  if (listen && normalHost(listen.value) === lost) listen.value = address;
  markDirty();
  const values = formValues();
  const regenerate = values?.["network-transport"] === "tls" && (!values["network-cert"]?.trim() || !!knownCertificate(values["network-cert"]));
  if (regenerate) {
    await generateCertificate();
    if (error) return;
  }
  if (hadEdits) return; // the pending-settings banner asks for a review and save
  try { if (!await saveSettings(readSettings())) return; }
  catch (e) { showFormError(e); return; }
  settingsNotice = `Now using ${address}.${regenerate ? " A new certificate was generated, so clients need its new trust certificate (Hardcharger-local-CA.crt, in the certificate folder below)." : " Make sure your TLS certificate covers this address."} Start the server when you're ready.`;
  render();
}

/** A network setup whose administrator password is under 12 characters (saved before 2.14.0). */
function passwordNotice(s: Status | null) {
  if (!s?.networkPasswordShort || !s.settings.network?.enabled) return "";
  return `<div class="pending-settings password-short" role="status"><div><strong>Change the administrator password</strong><p>The network administrator password is shorter than ${minPasswordCharacters} characters, the least Hardcharger accepts for new passwords. It still works, so nothing stops; choose a longer one in Settings.${s.running ? " Stop the server to change it." : ""}</p></div><button data-change-password class="button">Change password</button></div>`;
}

function addressNotice(s: Status | null) {
  const lost = lostAddress(effectiveNetwork(), detectedNetwork);
  if (!lost) return "";
  const { saved, replacement } = lost;
  const running = s?.running ?? false;
  return `<div class="pending-settings address-change" role="status"><div><strong>This computer's address changed</strong><p>The server is set up for ${esc(saved)}, which this computer no longer has. It now has ${esc(replacement.address)} (${esc(replacement.interface)}).${running ? " Stop the server to switch." : ""}</p></div><button data-switch-address="${esc(replacement.address)}" class="button primary" ${running || busy || !native ? "disabled" : ""}>Use ${esc(replacement.address)}</button></div>`;
}

async function generateCertificate() {
  const name = (formValues()?.["network-name"] ?? "").trim();
  if (!name) { fieldErrors["network-name"] = "Choose a detected address or enter the name clients will use first."; displayFieldErrors(); showFormError(fieldErrors["network-name"]); return; }
  markDirty(); busy = true; error = ""; render();
  try {
    await pendingUpdate;
    generatedCertificate = await invoke<GeneratedCertificate>("generate_certificate", { serverName: name });
    draft!["network-cert"] = generatedCertificate.certificate;
    draft!["network-key"] = generatedCertificate.privateKey;
    const form = document.querySelector<HTMLFormElement>("#settings-form");
    (form?.elements.namedItem("network-cert") as HTMLInputElement).value = generatedCertificate.certificate;
    (form?.elements.namedItem("network-key") as HTMLInputElement).value = generatedCertificate.privateKey;
    delete fieldErrors["network-cert"]; delete fieldErrors["network-key"];
  } catch (e) { error = String(e); }
  finally { busy = false; render(); }
}

function render() {
  rememberDraft();
  const previousLogs = document.querySelector<HTMLElement>("#log-output");
  if (previousLogs) { logScroll = previousLogs.scrollTop; logFollowing = previousLogs.scrollHeight - previousLogs.scrollTop - previousLogs.clientHeight < 40; }
  const s = current;
  const running = s?.running ?? false;
  app.innerHTML = `
    <aside class="sidebar">
      <div class="identity">${picture("header", "Hardcharger™")}<span class="edition">DESKTOP</span></div>
      <div class="nav-label">WORKSPACE</div>
      <nav aria-label="Main navigation">
        <button data-tab="server" title="Local server" class="nav-item ${tab === "server" ? "active" : ""}">${icon("server")}<span class="nav-text">Local server</span><span class="nav-dot ${running ? "running" : ""}"></span></button>
        <button data-action="workspace" class="nav-item" title="${running ? "Open the SQL workspace on the local server" : "Open the SQL workspace for your remote servers (the local server is stopped)"}" ${!native || busy ? "disabled" : ""}>${icon("workspace")}<span class="nav-text">SQL workspace</span><span class="external">↗</span></button>
        <button data-tab="logs" title="Logs" class="nav-item ${tab === "logs" ? "active" : ""}">${icon("logs")}<span class="nav-text">Logs</span></button>
      </nav>
      <div class="nav-label second">APPLICATION</div>
      <nav aria-label="Application navigation">
        <button data-tab="settings" title="Settings" class="nav-item ${tab === "settings" ? "active" : ""}">${icon("settings")}<span class="nav-text">Settings</span></button>
        <button data-tab="about" title="About Hardcharger" class="nav-item ${tab === "about" ? "active" : ""}">${icon("info")}<span class="nav-text">About Hardcharger</span></button>
      </nav>
      <div class="sidebar-bottom"><span class="connection"><span class="nav-dot ${running ? "running" : ""}"></span>${running ? "Local server running" : "Local server stopped"}</span><a class="by-marketing" data-marketing-link href="https://gizmodata.com" target="_blank" rel="noopener noreferrer">by <strong>GizmoData™</strong></a></div>
    </aside>
    <main>
      <header><span>Hardcharger <span class="slash">/</span> ${tab === "server" ? "Local server" : tab === "about" ? "About" : tab[0].toUpperCase() + tab.slice(1)}</span><div class="header-right">${updateBadge()}<span class="pill">${designPreview ? "Design preview · sample status" : "On this computer"}</span><button id="theme" class="theme-button" aria-label="Change color theme" title="Theme: ${theme}">${theme === "dark" ? "☾" : theme === "light" ? "☀" : "◐"}</button></div></header>
      <div class="content">
        <div id="error" role="alert" ${error || s?.error ? "" : "hidden"}>${esc(error || s?.error || "")}</div>
        <div class="pending-settings leftover-server" role="status" ${!running && s?.leftover ? "" : "hidden"}><div><strong>A server from a previous run is still running</strong><p>Hardcharger server PID ${s?.leftover?.pid ?? ""} kept running on port ${s?.leftover?.port ?? ""} after the app closed. Stop it to free the port, then start the server.</p></div><button data-stop-leftover class="button" ${busy ? "disabled" : ""}>Stop it</button></div>
        <div class="pending-settings" role="status" ${draftDirty || s?.settingsPending ? "" : "hidden"}><div><strong>Unsaved server settings</strong><p>${draft ? draft["network-mode"] === "network" ? "Network access requested. Save and complete setup before starting; the server will not fall back to local mode." : "Save or explicitly discard your changes before starting." : "A previous setup was not saved. Review Settings or explicitly discard it before starting."}</p></div><button data-review-settings class="button">Review settings</button><button data-discard-settings class="button" ${busy ? "disabled" : ""}>Discard changes</button></div>
        ${tab === "server" || tab === "settings" ? addressNotice(s) + passwordNotice(s) : ""}
        ${tab === "server" ? serverView(s) : tab === "settings" ? settingsView(s) : tab === "logs" ? logsView() : aboutView()}
      </div>
      <footer><span>${esc(s?.version ?? "Hardcharger")} <span class="footer-dot">·</span> Chargewire</span><span>Fast, secure, remote DuckDB.</span></footer>
    </main>${trustDialog()}${controlDialog()}${localAdminDialog(s)}${updateDialogs(running, s?.settings.start_on_open ?? true)}`;
  const controlConfirmation = document.querySelector<HTMLDialogElement>("#server-control-confirmation");
  if (controlConfirmation) {
    controlConfirmation.showModal();
    const cancel = () => {
      const requested = pendingControl;
      pendingControl = null;
      render();
      (document.querySelector<HTMLButtonElement>(`[data-action="${requested}"]`) ?? document.querySelector<HTMLButtonElement>(`[data-tab="${tab}"]`))?.focus();
    };
    controlConfirmation.addEventListener("cancel", e => { e.preventDefault(); cancel(); });
    document.querySelector("#cancel-server-control")?.addEventListener("click", cancel);
    document.querySelector("#confirm-server-control")?.addEventListener("click", () => {
      const requested = pendingControl;
      pendingControl = null;
      if (requested) void action(requested, true);
    });
  }
  bindConnectionPanel(current, render);
  bindLocalAdmin(render, status => { current = status as Status; render(); }, showError);
  bindUpdates(render, () => current?.running ?? false);
  const logOutput = document.querySelector<HTMLElement>("#log-output");
  if (logOutput) logOutput.scrollTop = logFollowing ? logOutput.scrollHeight : logScroll;
  document.querySelector("#live-tail")?.addEventListener("change", e => {
    liveTail = (e.target as HTMLInputElement).checked;
    localStorage.setItem("hardcharger-desktop:live-tail", String(liveTail));
    render();
    if (liveTail) void refreshLogs();
  });
  const trust = document.querySelector<HTMLDialogElement>("#workspace-trust");
  if (trust) {
    trust.showModal();
    trust.addEventListener("cancel", e => { e.preventDefault(); if (!busy) { workspaceTrust = null; error = ""; render(); } });
    document.querySelector("#cancel-workspace-trust")?.addEventListener("click", () => { workspaceTrust = null; error = ""; render(); });
    document.querySelector("#approve-workspace-trust")?.addEventListener("click", () => void approveWorkspaceTrust());
    document.querySelector("#retry-workspace-trust")?.addEventListener("click", () => void retryWorkspaceTrust());
    document.querySelector("#show-workspace-certificate")?.addEventListener("click", () => {
      if (workspaceTrust) void invoke("show_certificate_folder", { certificate: workspaceTrust.certificate.certificate }).catch(showError);
    });
  }
  app.querySelectorAll<HTMLButtonElement>("[data-tab]").forEach(b => b.addEventListener("click", () => { tab = b.dataset.tab!; error = ""; forgetRevealedPassword(); render(); if (tab === "logs") void refreshLogs(); }));
  app.querySelectorAll<HTMLButtonElement>("[data-action]").forEach(b => b.addEventListener("click", () => void action(b.dataset.action!)));
  app.querySelectorAll<HTMLAnchorElement>("[data-marketing-link]").forEach(link => link.addEventListener("click", e => {
    if (!native) return;
    e.preventDefault();
    void invoke("open_marketing_link", { url: link.getAttribute("href") }).catch(showError);
  }));
  document.querySelector("#theme")?.addEventListener("click", () => {
    theme = theme === "system" ? "dark" : theme === "dark" ? "light" : "system";
    localStorage.setItem("hardcharger-desktop:theme", theme);
    document.documentElement.dataset.theme = theme;
    render();
  });
  document.querySelector("#settings-form")?.addEventListener("submit", e => {
    e.preventDefault();
    if (busy) return;
    try {
      void saveSettings(readSettings());
    } catch (e) { showFormError(e); }
  });
  const form = document.querySelector<HTMLFormElement>("#settings-form");
  const markChange = (e: Event) => {
    if ((e.target as HTMLInputElement).name) markDirty();
  };
  form?.addEventListener("input", markChange);
  form?.addEventListener("change", markChange);
  restoreDraft();
  const updateCluster = () => {
    const mode = document.querySelector<HTMLSelectElement>("#cluster-mode")?.value;
    const fields = document.querySelector<HTMLElement>("#cluster-setup-fields");
    if (fields) fields.hidden = mode !== "join";
    const local = document.querySelector<HTMLElement>("#local-cluster-fields");
    if (local) local.hidden = mode !== "local";
  };
  updateCluster();
  document.querySelector("#cluster-mode")?.addEventListener("change", updateCluster);
  document.querySelector("[data-review-settings]")?.addEventListener("click", () => { tab = "settings"; render(); });
  document.querySelector("[data-change-password]")?.addEventListener("click", () => {
    tab = "settings"; render();
    const field = document.querySelector<HTMLInputElement>('[name="network-password"]');
    field?.scrollIntoView({ block: "center" }); field?.focus();
  });
  document.querySelector("[data-discard-settings]")?.addEventListener("click", () => void discardSettings());
  document.querySelector("[data-stop-leftover]")?.addEventListener("click", () => void stopLeftover());
  const updateNetwork = () => {
    const network = document.querySelector<HTMLSelectElement>("#network-mode")?.value === "network";
    const name = form?.elements.namedItem("network-name") as HTMLInputElement | null;
    if (network && name && !name.value && detectedNetwork?.addresses[0]) name.value = detectedNetwork.addresses[0].address;
    const fields = document.querySelector<HTMLElement>("#network-fields");
    if (fields) fields.hidden = document.querySelector<HTMLSelectElement>("#network-mode")?.value !== "network";
    const tls = document.querySelector<HTMLSelectElement>("#network-transport")?.value === "tls";
    const certificates = document.querySelector<HTMLElement>("#network-tls-fields");
    if (certificates) certificates.hidden = !tls;
    const plain = document.querySelector<HTMLElement>("#network-plaintext-note");
    if (plain) plain.hidden = tls;
    for (const name of ["network-listen", "network-name", "network-user", "network-password", "network-cert", "network-key"]) {
      const input = form?.elements.namedItem(name) as HTMLInputElement | null;
      if (!input) continue;
      input.required = network && (name !== "network-password" || !current?.settings.network?.password) && (!["network-cert", "network-key"].includes(name) || tls);
      input.setAttribute("aria-required", String(input.required));
      const required = document.querySelector<HTMLElement>(`[data-required="${name}"]`);
      if (required) required.hidden = !input.required;
    }
  };
  document.querySelector("#network-mode")?.addEventListener("change", updateNetwork);
  document.querySelector("#network-transport")?.addEventListener("change", updateNetwork);
  updateNetwork();
  displayFieldErrors();
  updateCoverage();
  document.querySelectorAll<HTMLButtonElement>("[data-address]").forEach(b => b.addEventListener("click", () => {
    const input = form?.elements.namedItem("network-name") as HTMLInputElement;
    if (input) { input.value = b.dataset.address!; markDirty(); input.focus(); }
  }));
  document.querySelector("#detect-network")?.addEventListener("click", () => void detectNetwork());
  document.querySelector<HTMLButtonElement>("[data-switch-address]")?.addEventListener("click", e => void switchAddress((e.currentTarget as HTMLButtonElement).dataset.switchAddress!));
  document.querySelector("#generate-certificate")?.addEventListener("click", () => void generateCertificate());
  document.querySelector("#show-certificate")?.addEventListener("click", () => {
    const certificate = generatedCertificate ?? current?.generatedCertificate;
    if (certificate) void invoke("show_certificate_folder", { certificate: certificate.certificate }).catch(showError);
  });
  document.querySelectorAll<HTMLInputElement>("[data-override]").forEach(input => input.addEventListener("change", () => {
    const field = document.getElementById(`option:${input.dataset.override}`) as HTMLInputElement;
    if (field) field.disabled = !input.checked;
  }));
  const search = document.querySelector<HTMLInputElement>("#settings-search");
  search?.addEventListener("input", () => { settingsSearch = search.value; filterOptions(); });
  search?.addEventListener("keydown", e => { if (e.key === "Enter") e.preventDefault(); });
  document.querySelector("#clear-settings-search")?.addEventListener("click", () => {
    settingsSearch = "";
    if (search) { search.value = ""; search.focus(); }
    filterOptions();
  });
  filterOptions();
  document.querySelector("#import-yaml")?.addEventListener("change", e => void importYaml((e.target as HTMLInputElement).files?.[0]));
  // Remote servers: rows added or removed re-render from the edited list (the form's other
  // fields keep their draft values).
  document.querySelector("#add-remote")?.addEventListener("click", () => {
    rememberDraft();
    remoteRows = [...currentRemoteRows(), { id: crypto.randomUUID(), name: "", host: "", port: 31337, tls: true, prefix: "", trust: false, fingerprint: "", username: "", timeout: 0 }];
    markDirty(); render();
    document.querySelector<HTMLInputElement>(`[name="remote-name-${remoteRows.length - 1}"]`)?.focus();
  });
  // A row's port follows its host while it is a default (31337, or 443 for a GizmoData Cloud
  // host, whose clusters answer there) and nobody typed one, as the workspace's dialog does.
  app.querySelectorAll<HTMLInputElement>('[name^="remote-port-"]').forEach(port => port.addEventListener("input", () => {
    port.dataset.typed = "1";
  }));
  app.querySelectorAll<HTMLInputElement>('[name^="remote-host-"]').forEach(host => host.addEventListener("input", () => {
    const port = app.querySelector<HTMLInputElement>(`[name="remote-port-${host.name.slice("remote-host-".length)}"]`);
    if (!port || port.dataset.typed === "1" || (port.value !== "31337" && port.value !== "443")) return;
    port.value = isGizmoDataCloudHost(host.value) ? "443" : "31337";
  }));
  // Use TLS and Trust change what the row shows (Trust needs TLS; the fingerprint goes with Trust).
  app.querySelectorAll<HTMLInputElement>('[name^="remote-tls-"], [name^="remote-trust-"]').forEach(box => box.addEventListener("change", () => {
    rememberDraft();
    remoteRows = currentRemoteRows();
    if (draft) for (const key of Object.keys(draft)) if (key.startsWith("remote-")) delete draft[key];
    markDirty(); render();
  }));
  app.querySelectorAll<HTMLButtonElement>("[data-remove-remote]").forEach(b => b.addEventListener("click", () => {
    rememberDraft();
    const rows = currentRemoteRows();
    rows.splice(Number(b.dataset.removeRemote), 1);
    remoteRows = rows;
    if (draft) for (const key of Object.keys(draft)) if (key.startsWith("remote-")) delete draft[key];
    markDirty(); render();
  }));
  document.querySelector("#choose-import")?.addEventListener("click", () => document.querySelector<HTMLInputElement>("#import-yaml")?.click());
  document.querySelector("#export-yaml")?.addEventListener("click", exportYaml);
  document.querySelector("#apply-import")?.addEventListener("click", () => {
    if (!pendingImport || !current) return;
    const options = { ...pendingImport };
    const port = "port" in options ? Number(options.port) : current.settings.port;
    delete options.port;
    const preserved = Object.fromEntries(Object.entries(current.settings.server_options).filter(([key]) => schema.find(o => o.name === key)?.secret));
    try { void saveSettings({ ...readSettings(), port, server_options: { ...preserved, ...options } }); }
    catch (e) { showFormError(e); }
  });
  document.querySelector("#cancel-import")?.addEventListener("click", () => { pendingImport = null; render(); });
  document.querySelector("#text-size")?.addEventListener("change", e => {
    const level = Number((e.target as HTMLSelectElement).value);
    void invoke<{ level: number; levels: number[] }>("set_zoom_level", { level }).then(state => { zoom = state; }).catch(showError);
  });
  document.querySelector("#launch-login")?.addEventListener("change", e => {
    const requested = (e.target as HTMLInputElement).checked;
    void invoke<boolean>("launch_at_login", { enabled: requested }).then(v => { login = v; }).catch(showError);
  });
}

function serverView(s: Status | null) {
  const running = s?.running ?? false;
  return `<div class="page-heading"><div><p class="eyebrow">YOUR DATA, ON YOUR DESKTOP</p><h1>Local server</h1><p>One place to run your server and explore your data.</p></div></div>
    <section class="hero card">
      <div class="hero-content"><div class="status-label ${running ? "online" : "offline"}"><span class="nav-dot ${running ? "running" : ""}"></span>${busy ? "Working…" : running ? "RUNNING" : s ? "STOPPED" : "CONNECTING"}</div>
        <h2>${running ? "Ready for your next query." : "Your engine. Ready to go."}</h2>
        <p>${running ? "Your local Hardcharger server is up. Open the SQL workspace to query, import, and explore." : "Start Hardcharger to open your database and work with the full SQL workspace, or open the workspace now for the remote servers you saved in Settings."}</p>
        <div class="hero-actions">${running ? button("workspace", "Open SQL workspace", "arrow", true) : button("start", draftDirty ? "Save settings and start" : "Start server", "play", true, !s) + button("workspace", "Open SQL workspace", "arrow", false, !s)}<span class="private-note">${icon("shield")}${draftDirty || s?.settingsPending ? "Settings pending · start blocked until saved" : s?.settings.network?.enabled ? s.settings.network.tls ? "Network access · TLS" : "Network access · HTTP" : "Local connections only"}</span></div>
      </div>${picture("mascot", "Hardcharger charging bull mascot", "hero-mascot")}
    </section>
    <div class="stats"><section class="card stat"><span class="stat-label">SERVER ADDRESS</span><strong class="mono" title="${esc(s?.endpoint ?? "")}">${esc(s?.endpoint ?? "Loading…")}</strong><span>Chargewire endpoint${s?.settings.network?.enabled ? ` · listening on ${esc(s.settings.network.listen_address)}` : ""}</span></section><section class="card stat"><span class="stat-label">UPTIME</span><strong>${running ? uptime(s!.uptimeSeconds) : "—"}</strong><span>${running ? "Since the last start" : "Server is stopped"}</span></section><section class="card stat"><span class="stat-label">DATABASE SIZE</span><strong>${s ? bytes(s.databaseBytes) : "—"}</strong><span>Stored on this computer</span></section></div>
    ${localClusterNodes(s?.settings.server_options ?? {}) ? `<section class="card detail-card" aria-label="Local cluster"><h3>Local cluster · ${localClusterNodes(s!.settings.server_options)} nodes</h3><p>${running ? "This server and its workers run on this computer. Open Cluster in the SQL workspace to see the nodes, stop or start a worker, and create a TPC-H sample." : "Start the server to start the local cluster's workers with it. They stop when the server stops."}</p><p class="muted">${esc(localClusterNote)}</p>${button("workspace", "Open SQL workspace", "workspace", false, !s)}</section>` : ""}
    ${clusterJoining(s?.settings.server_options ?? {}) ? `<section class="card detail-card" aria-label="Configured cluster"><h3>Cluster node · ${esc(String(s?.settings.server_options.cluster_node_name ?? ""))}</h3><p>Cluster ${esc(String(s?.settings.server_options.cluster_id ?? ""))} · ${esc(String(s?.settings.server_options.cluster_role ?? "both"))}</p><p class="muted">${running ? "Open Cluster in the SQL workspace to check live membership and work across nodes." : "Membership is configured; start the server to join. Stopping this app disconnects its node."}</p>${button("workspace", "Open SQL workspace", "workspace", false, !s)}</section>` : ""}
    ${localAdminCard(s, busy || !native)}
    ${connectionPanel(s)}
    <section class="card detail-card"><div class="section-heading"><div><h3>Server controls</h3><p>Manage the server running on this computer.</p></div><span class="pill">${running ? `PID ${s?.pid}` : "Offline"}</span></div><div class="control-actions">${button("start", "Start", "play", false, running || !s)}${button("stop", "Stop", "stop", false, !running)}${button("restart", "Restart", "restart", false, !running)}<span class="control-note">Stopping closes the SQL workspace.</span></div><div class="database-row">${icon("folder")}<div><strong>Hardcharger.duckdb</strong><span title="${esc(s?.database ?? "")}">${esc(s?.database ?? "Loading database location…")}</span></div>${button("folder", "Show folder", "folder")}</div></section>
    <div class="resident-note">${icon("info")}<p>${linux ? "<strong>Closing minimizes the dashboard.</strong> Use the window switcher to return. Choose <strong>Hardcharger → Quit Hardcharger</strong> to stop the server and exit." : "<strong>Close the window. Keep the engine running.</strong> Hardcharger stays in your menu bar or system tray. Choose <strong>Quit Hardcharger</strong> there to stop the server and exit."}</p></div>`;
}

function settingsView(s: Status | null) {
  return `<div class="page-heading"><div><p class="eyebrow">MAKE IT YOURS</p><h1>Settings</h1><p>A few preferences for your local server.</p></div></div>
    <div class="save-settings-bar"><span id="save-state">${draftDirty || s?.settingsPending ? "Unsaved changes" : s?.running ? "Stop the server to edit" : "Saved settings · changes apply at the next start"}</span><button form="settings-form" type="submit" class="button primary" ${s?.running || !native || busy ? "disabled" : ""}>Save settings</button></div>
    ${settingsNotice ? `<p class="settings-notice" role="status">${esc(settingsNotice)}</p>` : ""}
    <section class="card detail-card"><div class="section-heading"><div><h3>Configuration YAML</h3><p>Import server settings, or export a configuration for another machine.</p></div></div><div class="yaml-actions"><button id="choose-import" class="button" ${s?.running || !native || busy ? "disabled" : ""}>${icon("folder")}Import YAML</button><input id="import-yaml" type="file" accept=".yaml,.yml,.json" hidden><button id="export-yaml" class="button" ${!s ? "disabled" : ""}>Export YAML</button><span class="muted">Exports leave out passwords and other secrets.</span></div>${pendingImport ? `<div class="import-review"><h3>Review imported settings</h3><p class="muted">These settings replace your custom values. Existing stored secrets are kept unless the file supplies replacements. The server validates the configuration when it starts.</p><pre>${esc(stringify(Object.fromEntries(Object.entries(pendingImport).map(([key, value]) => [key, schema.find(o => o.name === key)?.secret ? "[secret supplied]" : value]))))}</pre><button id="apply-import" class="button primary">Apply imported settings</button> <button id="cancel-import" class="button">Cancel</button></div>` : ""}</section>
    <form id="settings-form" novalidate class="card detail-card"><div class="section-heading"><div><h3>Local server</h3><p>${s?.running ? "Stop the server to change these settings." : "Changes apply the next time the server starts."}</p></div></div>
      <label class="field"><span>Port</span><input name="port" type="number" min="1024" max="65535" required value="${s?.settings.port ?? 31337}" ${s?.running || !native || busy ? "disabled" : ""}><small>Used by the SQL workspace and Chargewire clients.</small></label>
      <label class="check-row"><input name="start" type="checkbox" ${s?.settings.start_on_open ? "checked" : ""} ${s?.running || !native || busy ? "disabled" : ""}><span><strong>Start server when Hardcharger opens</strong><small>Your database is ready when you need it.</small></span></label>
      ${networkView(s)}
      ${schema.some(o => o.name === "cluster_port") ? clusterSetup(s?.settings.server_options ?? {}, !!s?.running || !native || busy) : ""}
      <h3 class="options-heading">Server options</h3><p class="muted">Defaults come from this server build. Enable an override to change a value.</p>
      <div class="settings-search"><label for="settings-search">Search setting names</label><div class="settings-search-input"><input id="settings-search" type="search" placeholder="e.g. memory_limit" value="${esc(settingsSearch)}" autocomplete="off" aria-controls="server-options" aria-describedby="settings-search-status"><button id="clear-settings-search" class="button" type="button" hidden>Clear</button></div><p id="settings-search-status" class="muted" role="status" aria-live="polite"></p></div>
      <div id="server-options">
      ${optionGroups(s)}
      </div>
    </form>
    ${remoteServersView(s)}
    <section class="card detail-card"><div class="section-heading"><div><h3>Application</h3><p>Keep Hardcharger close at hand.</p></div></div><label class="check-row"><input id="launch-login" type="checkbox" ${login ? "checked" : ""} ${!native ? "disabled" : ""}><span><strong>Launch at login</strong><small>${linux ? "Start with the dashboard minimized when you sign in." : "Open quietly in the menu bar or system tray when you sign in."}</small></span></label>${textSizeField()}<p class="muted">The window can close while the server keeps running. Quit Hardcharger to stop it cleanly.</p></section>`;
}

function textSizeField() {
  const levels = zoom?.levels ?? [0.5, 0.75, 0.85, 1, 1.15, 1.25, 1.5, 1.75, 2, 2.5, 3];
  const level = zoom?.level ?? 1;
  const key = mac ? "⌘" : "Ctrl+";
  return `<label class="field text-size"><span>Text size</span><select id="text-size" ${!native || !zoom ? "disabled" : ""}>${levels.map(l => `<option value="${l}" ${l === level ? "selected" : ""}>${Math.round(l * 100)}%${l === 1 ? " (actual size)" : ""}</option>`).join("")}</select><small>Makes every Hardcharger window bigger or smaller, the SQL workspace and query details included, and is remembered. Shortcuts: ${key}+ bigger, ${key}− smaller, ${key}0 actual size (View menu).</small></label>`;
}

function networkView(s: Status | null) {
  const saved = s?.settings.network ?? defaultNetwork;
  const n = s?.settingsPending && s.pendingNetwork === true && !draft ? { ...saved, enabled: true } : saved;
  const disabled = s?.running || !native || busy ? "disabled" : "";
  const required = (name: string) => `<span class="required-label" data-required="${name}">Required</span>`;
  const fieldError = (name: string) => `<small id="${name}-error" class="field-error" hidden></small>`;
  const certificate = generatedCertificate ?? s?.generatedCertificate;
  const certificatePath = draftDirty ? draft?.["network-cert"] : n.tls_cert;
  const generated = certificate && certificate.certificate === certificatePath ? certificate : null;
  return `<section class="network-settings" aria-label="Network access">
    <h3>Network access</h3><p class="muted">Choose who can reach the server on this computer. Complete the required fields, then use <strong>Save settings</strong> above. Start uses the saved configuration and never falls back to local mode.</p>
    <label class="field"><span>Connections</span><select id="network-mode" name="network-mode" aria-label="Connections" ${disabled}><option value="local" ${!n.enabled ? "selected" : ""}>Only this computer</option><option value="network" ${n.enabled ? "selected" : ""}>Allow network connections</option></select></label>
    <div id="network-fields" ${!n.enabled ? "hidden" : ""}>
      <div class="network-setup-steps"><strong>Network setup</strong><ol><li>Choose the address clients will use.</li><li>Generate a certificate or supply your own certificate and key.</li><li>Set an administrator password, save, then start the server.</li></ol></div>
      <div class="detected-network"><button id="detect-network" class="button" type="button" ${disabled}>Detect this computer's addresses</button>${detectedNetwork ? `<p class="muted">Choose a LAN address reachable from your clients. A detected hostname still needs working DNS or mDNS on their network.</p><div class="address-choices">${detectedNetwork.addresses.map(a => `<button class="button" type="button" data-address="${esc(a.address)}" ${disabled}>Use ${esc(a.address)} <span class="muted">${esc(a.interface)}</span></button>`).join("")}${detectedNetwork.hostname ? `<button class="button" type="button" data-address="${esc(detectedNetwork.hostname)}" ${disabled}>Use ${esc(detectedNetwork.hostname)} (hostname)</button>` : ""}</div>${!detectedNetwork.addresses.length ? '<p class="muted">No LAN addresses detected. Check your network connection or enter an address below.</p>' : ""}` : ""}</div>
      <div class="network-grid">
        <label class="field"><span>Listen IP address ${required("network-listen")}</span><input name="network-listen" aria-label="Listen IP address" value="${esc(n.listen_address)}" placeholder="0.0.0.0" ${disabled}><small>0.0.0.0 listens on all IPv4 interfaces; use a specific LAN IP to limit it.</small>${fieldError("network-listen")}</label>
        <label class="field"><span>Server DNS name or IP ${required("network-name")}</span><input name="network-name" aria-label="Server DNS name or IP" value="${esc(n.server_name)}" placeholder="Choose a detected address or enter your own" ${disabled}><small>The address clients use, for example 192.168.1.20. A DNS name must resolve to this computer. The TLS certificate must cover this address.</small>${fieldError("network-name")}</label>
        <label class="field"><span>Transport</span><select id="network-transport" name="network-transport" aria-label="Transport" ${disabled}><option value="tls" ${n.tls ? "selected" : ""}>TLS — encrypted (recommended)</option><option value="http" ${!n.tls ? "selected" : ""}>HTTP — unencrypted private network</option></select></label>
      </div>
      <p id="network-plaintext-note" class="network-warning" ${n.tls ? "hidden" : ""}>HTTP sends passwords, queries, and results without encryption. Use it only on a trusted private network.</p>
      <div id="network-tls-fields" ${!n.tls ? "hidden" : ""}>
        <div class="certificate-actions"><button id="generate-certificate" class="button" type="button" ${disabled}>Generate certificate and key</button><p class="muted">Optional: generate a private certificate for this computer, valid for one year. Certificate paths below fill automatically. Regenerating creates a new trust certificate for clients.</p></div>
        <p id="certificate-coverage" class="network-warning" role="status" hidden></p>
        <div class="network-grid">
          <label class="field"><span>TLS certificate chain (PEM path) ${required("network-cert")}</span><input name="network-cert" aria-label="TLS certificate chain (PEM path)" value="${esc(n.tls_cert)}" placeholder="/path/to/server.pem" ${disabled}>${fieldError("network-cert")}</label>
          <label class="field"><span>TLS private key (PEM path) ${required("network-key")}</span><input name="network-key" aria-label="TLS private key (PEM path)" value="${esc(n.tls_key)}" placeholder="/path/to/server.key" ${disabled}>${fieldError("network-key")}</label>
        </div>
        ${generated ? `<div class="certificate-info"><h3>Certificate generated · expires ${esc(generated.expires)}</h3><p class="muted">Covers: ${generated.names.map(esc).join(", ")}</p><p>Share only <strong>Hardcharger-local-CA.crt</strong> with clients. Never share <strong>server.key</strong>.</p><button id="show-certificate" class="button" type="button">Show trust certificate folder</button><p class="muted">Trust certificate SHA-256: <code>${esc(generated.fingerprint)}</code></p><p class="muted">For the desktop SQL workspace and browsers, import the public CA certificate into the operating system's trusted certificates. The app does not change your system trust automatically. On macOS use Keychain Access; on Windows use the certificate import wizard.</p><p class="muted">The CLI can use <code>--tls-roots /path/to/Hardcharger-local-CA.crt</code>. For a temporary test on a trusted network it also supports <code>--tls-skip-verify</code>; that keeps encryption but skips checking the server's identity. Certificate verification stays on by default.</p></div>` : '<p class="muted">Certificate verification stays enabled. For the desktop SQL workspace and client browsers, trust your private CA in the operating system, or use an already trusted certificate. Private keys stay in their files.</p>'}
      </div>
      <div class="network-grid">
        <label class="field"><span>Administrator user name ${required("network-user")}</span><input name="network-user" aria-label="Administrator user name" value="${esc(n.username)}" autocomplete="off" ${disabled}>${fieldError("network-user")}</label>
        <label class="field"><span>Administrator password ${required("network-password")}</span><input name="network-password" aria-label="Administrator password" type="password" autocomplete="new-password" minlength="${minPasswordCharacters}" placeholder="${n.password ? "Saved in OS credential store — leave blank to keep" : `At least ${minPasswordCharacters} characters`}" ${disabled}>${s?.networkPasswordShort ? `<p class="network-warning" role="status" id="network-password-short">The saved password is shorter than ${minPasswordCharacters} characters, the least Hardcharger accepts for new passwords. It still works; type a new one here and save to change it.</p>` : ""}<small>${n.password ? "Already saved; leave blank to keep it. " : ""}At least ${minPasswordCharacters} characters. Stored in the OS credential store. Other users can sign in through the server's configured access control or identity provider.</small>${fieldError("network-password")}</label>
      </div>
    </div>
  </section>`;
}

function optionGroups(s: Status | null) {
  const groups = [...new Set(schema.map(o => o.group))];
  return groups.map(group => `<details class="option-group"><summary>${esc(group)}<span></span></summary>${schema.filter(o => o.group === group).map(option => {
    if (option.name === "port" || (schema.some(o => o.name === "cluster_port") && guidedClusterKeys.has(option.name))) return "";
    const value = s?.settings.server_options[option.name];
    const custom = value !== undefined;
    const stored = value === "__HARDCHARGER_STORED_SECRET__";
    const text = stored ? "" : value !== undefined ? Array.isArray(value) ? value.join("\n") : String(value) : option.default;
    const disabled = s?.running || !native || busy || option.managed;
    let input = "";
    const id = `option:${option.name}`;
    const choices = optionChoices(option);
    const selected = choices?.length ? choiceValue(option, text) : undefined;
    if (option.managed) input = `<span class="managed-label">Managed by desktop app</span>`;
    else if (choices?.length) input = `<select id="${id}" name="${id}" ${disabled || !custom ? "disabled" : ""}>${selected === undefined ? `<option value="" selected disabled>Choose a valid value${custom ? ` (saved: ${esc(text)})` : ""}</option>` : ""}${choices.map(choice => `<option value="${esc(choice)}" ${selected === choice ? "selected" : ""}>${esc(choice)}</option>`).join("")}</select>`;
    else if (option.type === "list") input = `<textarea id="${id}" name="${id}" rows="2" placeholder="One value per line" ${disabled || !custom ? "disabled" : ""}>${esc(text)}</textarea>`;
    else input = `<input id="${id}" name="${id}" type="${option.secret ? "password" : option.type === "integer" ? "number" : "text"}" value="${esc(text)}" placeholder="${stored ? "Saved in OS credential store" : "Server default"}" autocomplete="off" ${disabled || !custom ? "disabled" : ""}>`;
    return `<div class="server-option" data-option-name="${esc(option.name)}"><div class="option-description"><label for="${id}">${esc(option.name)}</label><p>${esc(option.description)}</p>${option.secret && !option.managed ? '<small>Stored in your OS credential store.</small>' : ""}</div><div class="option-value">${!option.managed ? `<label class="override"><input name="use:${option.name}" data-override="${option.name}" type="checkbox" ${custom ? "checked" : ""} ${disabled ? "disabled" : ""}>Override</label>` : ""}${input}</div></div>`;
  }).join("")}</details>`).join("");
}

function filterOptions() {
  const query = settingsSearch.trim().toLowerCase();
  let total = 0, matches = 0;
  // Hide existing rows instead of rebuilding the form, preserving unsaved values.
  app.querySelectorAll<HTMLDetailsElement>(".option-group").forEach(group => {
    const rows = Array.from(group.querySelectorAll<HTMLElement>("[data-option-name]"));
    let visible = 0;
    rows.forEach(row => {
      row.hidden = !row.dataset.optionName!.toLowerCase().includes(query);
      if (!row.hidden) visible++;
    });
    total += rows.length;
    matches += visible;
    group.hidden = visible === 0;
    const count = group.querySelector("summary span");
    if (count) count.textContent = query ? `${visible} of ${rows.length} options` : `${rows.length} options`;
    if (query) {
      group.dataset.beforeSearch ??= String(group.open);
      group.open = visible > 0;
    } else if (group.dataset.beforeSearch !== undefined) {
      group.open = group.dataset.beforeSearch === "true";
      delete group.dataset.beforeSearch;
    }
  });
  const status = document.querySelector("#settings-search-status");
  if (status) status.textContent = query
    ? matches ? `${matches} of ${total} settings match.` : "No settings match. Try another name or clear the search."
    : `${total} settings. Search by any part of a setting name.`;
  const clear = document.querySelector<HTMLButtonElement>("#clear-settings-search");
  if (clear) clear.hidden = settingsSearch.length === 0;
}

async function importYaml(file: File | undefined) {
  if (!file || !current) return;
  try {
    if (file.size > 1024 * 1024) throw new Error("Configuration files must be smaller than 1 MB.");
    pendingImport = parseConfiguration(await file.text(), schema); settingsNotice = ""; error = ""; render();
  } catch (e) { showError(e); }
}

function exportYaml() {
  if (!current) return;
  const yaml = exportConfiguration(current.port, current.settings.server_options, schema);
  const blob = new Blob([yaml], { type: "application/yaml" });
  const url = URL.createObjectURL(blob);
  const a = document.createElement("a"); a.href = url; a.download = "hardcharger.yaml"; a.click();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
}

function logsView() {
  return `<div class="page-heading"><div><p class="eyebrow">UNDER THE HOOD</p><h1>Server logs</h1><p>Startup, connections, and server activity.</p></div>${button("logs", "Refresh", "restart")}</div><div class="logs-toolbar"><label class="tail-toggle"><input id="live-tail" type="checkbox" ${liveTail ? "checked" : ""} ${!native ? "disabled" : ""}>Live tail</label><span id="log-tail-status" class="muted" role="status">${liveTail ? "Live · updates every 2 seconds" : "Paused · use Refresh for a snapshot"}${logsUpdated ? ` · Updated ${esc(logsUpdated)}` : ""}</span></div><p class="muted">Scroll up to read older lines without being moved back to the bottom. Turn off Live tail to pause updates.</p><section class="card log-card"><pre id="log-output" tabindex="0" aria-label="Server log output">${designPreview ? "Design preview. Live server logs appear in the desktop app." : esc(logsText ?? "Loading logs…")}</pre></section>`;
}

function aboutView() {
  return `<section class="card about-card" aria-label="About Hardcharger">${picture("mascot", "Hardcharger™", "about-mascot")}<p class="about-tagline">Fast, secure, remote DuckDB.</p>${updateAbout(current?.version) || `<p>${esc(current?.version ?? "Desktop app")} · by GizmoData™</p>`}<div class="about-divider"></div><p>The Hardcharger server and its SQL workspace,<br>together on your desktop.</p><div class="marketing-links"><a class="button primary" data-marketing-link href="https://gizmodata.com/hardcharger" target="_blank" rel="noopener noreferrer">Explore Hardcharger ${icon("arrow")}</a><a class="button" data-marketing-link href="https://gizmodata.com" target="_blank" rel="noopener noreferrer">Visit GizmoData ${icon("arrow")}</a></div><p><a data-marketing-link href="https://docs.hardcharger.gizmodata.com" target="_blank" rel="noopener noreferrer">Documentation</a></p><p class="muted">Apache License 2.0<br>Hardcharger™ and GizmoData™ are trademarks of GizmoData LLC.</p></section>`;
}

function showError(e: unknown) {
  if (String(e).includes("WORKSPACE_CA_TRUST_REQUIRED")) { void promptWorkspaceTrust(); return; }
  error = String(e); render();
}

function trustDialog() {
  if (!workspaceTrust) return "";
  const t = workspaceTrust;
  const supported = ["macos", "windows"].includes(t.platform);
  const linux = t.platform === "linux";
  const description = linux
    ? "The SQL workspace needs to verify the certificate authority (CA) for this server. Linux Preview leaves certificate trust to your administrator."
    : "The server is running with TLS. The SQL workspace needs your permission to trust the local certificate authority Hardcharger generated for this server.";
  const scope = t.platform === "macos"
    ? `Adds this CA to your user account's trust settings for TLS connections to ${esc(t.serverName)}. macOS may ask you to approve the change.`
    : t.platform === "windows" ? "Opens Windows' certificate import wizard for your current user's Trusted Root certificate store. Complete the wizard and approve its certificate warning."
    : linux ? "Choose Show certificate to find Hardcharger-local-CA.crt. Ask your administrator to verify its SHA-256 fingerprint and review the public CA before installing it. System-wide trust applies to all users and hostnames."
    : "Import the public CA certificate with your operating system's certificate manager, then try opening the workspace again.";
  return `<dialog id="workspace-trust" class="trust-dialog" aria-labelledby="workspace-trust-title" aria-describedby="workspace-trust-description">
    <h2 id="workspace-trust-title">${linux ? "Verify the server certificate" : "Trust Hardcharger certificate"}</h2>
    <p id="workspace-trust-description">${description}</p>
    <p><strong>Server:</strong> <code>${esc(t.serverName)}</code><br><strong>Certificate expires:</strong> ${esc(t.certificate.expires)}</p>
    <p><strong>CA SHA-256 fingerprint</strong><code class="certificate-fingerprint">${esc(t.certificate.fingerprint)}</code></p>
    <p>${scope}</p>
    <p class="muted">${linux ? "" : "This changes trust on this computer for your account. "}Other computers need their own approval. TLS hostname and expiry checks remain enabled.</p>
    ${error ? `<p class="network-warning" role="alert">${esc(error)}</p>` : ""}
    ${busy ? `<p role="status">${linux ? "Checking certificate trust…" : "Waiting for system approval…"}</p>` : ""}
    <div class="trust-actions">
      <button id="cancel-workspace-trust" class="button" autofocus ${busy ? "disabled" : ""}>Cancel</button>
      <button id="show-workspace-certificate" class="button" ${busy ? "disabled" : ""}>Show certificate</button>
      <button id="retry-workspace-trust" class="button${linux ? " primary" : ""}" ${busy ? "disabled" : ""}>${linux ? "Retry workspace" : "I already trusted it — retry"}</button>
      ${supported ? `<button id="approve-workspace-trust" class="button primary" ${busy ? "disabled" : ""}>Trust CA and open workspace</button>` : ""}
    </div>
  </dialog>`;
}

async function promptWorkspaceTrust() {
  try { workspaceTrust = await invoke<WorkspaceTrust>("workspace_trust"); error = ""; render(); }
  catch (e) { error = String(e); render(); }
}

async function retryWorkspaceTrust() {
  if (busy) return;
  busy = true; error = ""; render();
  try { await invoke("open_workspace"); workspaceTrust = null; }
  catch (e) {
    const message = workspaceTrust?.platform === "linux"
      ? "The CA is not trusted yet. Check with your administrator before retrying."
      : "The CA is not trusted yet. Approve certificate trust, then try again.";
    error = String(e).includes("WORKSPACE_CA_TRUST_REQUIRED") ? message : String(e);
  }
  finally { busy = false; render(); }
}

async function approveWorkspaceTrust() {
  if (busy || !workspaceTrust) return;
  const approved = workspaceTrust;
  busy = true; error = ""; render();
  try {
    await invoke("trust_workspace_ca", { fingerprint: approved.certificate.fingerprint, serverName: approved.serverName });
    await invoke("open_workspace");
    workspaceTrust = null;
  } catch (e) { error = String(e).includes("WORKSPACE_CA_TRUST_REQUIRED") ? "The operating system has not accepted the CA yet. Finish its approval, then use retry." : String(e); }
  finally { busy = false; render(); }
}

function showFormError(e: unknown) {
  error = String(e);
  const alert = document.querySelector<HTMLElement>("#error");
  if (alert) { alert.textContent = error; alert.hidden = false; alert.scrollIntoView({ block: "nearest" }); }
}

async function refresh() {
  if (!native || busy) return;
  try {
    const s = await invoke<Status>("server_status");
    // The workspace removed or renamed a remote server: Settings shows it, unless it holds edits.
    const remotesChanged = !draftDirty && !remoteRows && JSON.stringify(current?.settings.remote_servers ?? []) !== JSON.stringify(s.settings.remote_servers ?? []);
    const changed = !current || current.running !== s.running || current.error !== s.error || current.leftover?.pid !== s.leftover?.pid || remotesChanged
      || JSON.stringify(current.localAdmin ?? null) !== JSON.stringify(s.localAdmin ?? null);
    current = s;
    // Keep form focus, scroll position, and text selections while polling.
    if (changed && !confirmingNewPassword()) render();
    else if (tab === "server") {
      const values = app.querySelectorAll<HTMLElement>(".stat strong");
      if (values[1]) values[1].textContent = s.running ? uptime(s.uptimeSeconds) : "—";
      if (values[2]) values[2].textContent = bytes(s.databaseBytes);
    }
  } catch (e) { showError(e); }
}

async function refreshLogs(manual = true) {
  if (!native || logsLoading || (!manual && !liveTail)) return;
  logsLoading = true;
  try {
    const logs = await invoke<string>("read_logs");
    if (!manual && !liveTail) return;
    const output = document.querySelector<HTMLElement>("#log-output");
    const follow = logsText === null || !output || output.scrollHeight - output.scrollTop - output.clientHeight < 40;
    const top = output?.scrollTop ?? 0;
    logsText = logs; logsUpdated = new Date().toLocaleTimeString();
    if (output) { output.textContent = logs; output.scrollTop = follow ? output.scrollHeight : top; }
    const status = document.querySelector("#log-tail-status");
    if (status) status.textContent = `${liveTail ? "Live · updates every 2 seconds" : "Paused · use Refresh for a snapshot"} · Updated ${logsUpdated}`;
  } catch (e) { showError(e); }
  finally { logsLoading = false; }
}

function controlDialog() {
  if (!pendingControl) return "";
  const restart = pendingControl === "restart";
  const label = restart ? "Restart" : "Stop";
  return `<dialog id="server-control-confirmation" class="trust-dialog" aria-labelledby="server-control-title" aria-describedby="server-control-description"><h2 id="server-control-title">${label} Hardcharger server?</h2><p id="server-control-description">This will close the SQL workspace and all query-detail windows. Active queries and uploads may be interrupted, client sessions will disconnect, and uncommitted transactions will be rolled back.</p><p>${restart ? "The server will then start again using your saved settings. Clients will need to reconnect." : "The server will stay stopped until you start it again."}</p><div class="trust-actions"><button id="cancel-server-control" class="button" autofocus>Cancel</button><button id="confirm-server-control" class="button control-${pendingControl}">${label} server</button></div></dialog>`;
}

async function action(name: string, confirmed = false) {
  if (!native || busy) return;
  if ((name === "stop" || name === "restart") && !confirmed) {
    if (pendingControl || workspaceTrust) return;
    pendingControl = name;
    error = "";
    render();
    return;
  }
  if (["start", "restart"].includes(name) && (draftDirty || current?.settingsPending)) {
    try {
      if (!draftDirty) throw new Error("A previous setup was not saved. Review Settings and save, or explicitly discard the changes before starting.");
      if (!await saveSettings(readSettings())) return;
    } catch (e) { tab = "settings"; render(); showFormError(e); return; }
  }
  busy = true; error = ""; render();
  try {
    if (["start", "stop", "restart"].includes(name)) current = await invoke<Status>("server_control", { action: name, confirmed });
    else if (name === "workspace") await invoke("open_workspace");
    else if (name === "folder") await invoke("reveal_data");
    else if (name === "logs") await refreshLogs();
  } catch (e) { showError(e); if (["start", "restart"].includes(name)) void loadNetwork(); }
  finally { busy = false; render(); if (tab === "logs" && name !== "logs") void refreshLogs(); }
}

async function saveSettings(settings: Settings) {
  busy = true; error = ""; render();
  try {
    await pendingUpdate;
    current = await invoke<Status>("save_settings", { settings });
    markedNetwork = null; remoteRows = null;
    draft = null; draftDirty = false; fieldErrors = {}; pendingUpdate = Promise.resolve();
    pendingImport = null; settingsNotice = "Settings saved. They take effect the next time the server starts.";
  }
  catch (e) { busy = false; render(); showFormError(e); return false; }
  finally { busy = false; }
  render();
  return true;
}

if (designPreview) {
  current = { running: true, pid: 24781, port: 31337, endpoint: "http://127.0.0.1:31337", database: "~/Library/Application Support/Hardcharger/Hardcharger.duckdb", logFile: "server.log", uptimeSeconds: 165, databaseBytes: 122683392, version: `Hardcharger ${appVersion}`, error: null, settings: { port: 31337, start_on_open: true, server_options: {} }, localAdmin: { username: "hardcharger", error: null } };
} else if (!native) {
  error = "Open the Hardcharger desktop app to control your server. Use ?preview=1 to view the design in a browser.";
}
render();
if (native) {
  void loadNetwork();
  void invoke<ServerOption[]>("server_options").then(options => { schema = options; if (tab === "settings") render(); }).catch(showError);
  void listen("server-changed", () => void refresh());
  void listen<string>("server-control-requested", e => {
    if (e.payload === "stop" || e.payload === "restart") void action(e.payload);
  });
  void listen<string>("desktop-error", e => showError(e.payload));
  startUpdates(render);
  void invoke<boolean>("launch_at_login", { enabled: null }).then(v => { login = v; if (tab === "settings") render(); }).catch(showError);
  void invoke<{ level: number; levels: number[] }>("zoom_state").then(state => { zoom = state; if (tab === "settings") render(); }).catch(showError);
  // A shortcut or the View menu changed it: keep the control in step without re-rendering the form.
  void listen<{ level: number; levels: number[] }>("zoom-changed", e => {
    zoom = e.payload;
    const select = document.querySelector<HTMLSelectElement>("#text-size");
    if (select) select.value = String(zoom.level);
  });
  void refresh();
  let ticks = 0;
  setInterval(() => {
    void refresh();
    if (tab === "logs" && liveTail && !busy) void refreshLogs(false);
    if (++ticks % 15 === 0) void loadNetwork(); // DHCP can change the address while the app is open
  }, 2000);
}
