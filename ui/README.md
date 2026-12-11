<p align="center">
  <a href="https://gizmodata.com">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="../docs/assets/hardcharger-banner-dark.png">
      <img src="../docs/assets/hardcharger-banner-light.png" alt="Hardcharger™" width="600">
    </picture>
  </a>
</p>

# Hardcharger's web UI

The browser UI that [Hardcharger](../README.md#built-in-web-ui) serves at `/ui` when started
with `--web-ui`: a static single-page app (React 19, Vite, TypeScript) compiled into
`hardcharger-server`, on the server's own port, origin and TLS certificate. There is no Node
backend and no cross-origin access: the browser speaks [Chargewire](https://github.com/gizmodata/chargewire)
(plain HTTP and Apache Arrow) to the server with [`@gizmodata/chargewire`](https://github.com/gizmodata/chargewire-js).

For the v2.1.0+ administrator tabs, see [SQL Monitor and Server Configuration](../docs/sql-monitor.md).
They are available in browser sessions and the [desktop app's SQL workspace](../docs/desktop-app.md).

<p align="center">
  <img src="../docs/assets/web-ui-query-light.png" alt="The web UI: the schema browser with the server and its catalogs, two editor tabs, and a query's results" width="80%">
</p>

- 🔭 **SQL Monitor** and **Server Configuration** for unrestricted administrators, and for a
  user granted `SYSTEM ADMIN` while one of their tabs acts as System Admin: query
  lifecycle, recent history, timeouts, queue slots, independent query-detail windows,
  session controls, and live session/global settings. Monitoring
  requires `--enable-instrumentation`; see [the operational guide](../docs/sql-monitor.md).
- ✍️ **SQL editor** (Monaco), in tabs: up to 20, each with its own Chargewire session, so one
  tab's long query or open transaction never touches another. New with **+** or Alt+N, close
  with **×** or Alt+W (asking first when a transaction is open or text is unsaved),
  double-click to rename, drag to reorder; a spinner, a red dot or an amber dot says a tab is
  running, failed, or in a transaction. Tabs, their text, catalog, schema and row limit come
  back after a reload (kept in this browser). Enter keeps the line's indentation; text typed
  or pasted with indentation of its own keeps exactly that, not that plus the line's.
- ▶️ **Run** (Ctrl/⌘+Enter, Ctrl+Enter on a Mac too) runs the statement at the cursor, marked
  by a bar in the margin, or exactly the selected text. **Run all** (⇧+Ctrl/⌘+Enter) runs every
  statement in order, stopping at the first error, with a result tab for each result set and
  **Messages** listing each statement's rows and time; a script keeps at most 50 result sets
  and 64 MiB of results in the browser (the rest still run). The **Catalog** and **Schema**
  pickers set the session's (a `USE` moves them) and the **Row limit** is 100 to 1,000,000
  (1,000 by default), with "truncated at … rows" when a result is cut.
- 🔁 **Sessions and transactions**: `BEGIN` shows **In transaction** with Commit and
  Rollback, and a failed statement **Transaction failed — Rollback to continue**, as the server
  reports them (the session document's `transaction`, Chargewire §5.2); the pickers lock while
  one is open. The session chip shows the server's id for the session (its logs and
  `KILL SESSION` use it) and copies it; **New session** starts afresh. When the server has lost
  a tab's session (idle timeout, restart), the next run starts a new one and says so, unless a
  transaction was open: then nothing runs, and the message says it was rolled back.
  Closing, reloading or leaving the page ends its sessions on the server at once (keepalive
  `DELETE`s on `pagehide`), rather than at their idle timeout; with a transaction open the
  browser asks first. A page brought back with Back loads again, with new sessions.
- 🔒 **Read-only sessions**: select **Start sessions read-only** on the sign-in page (for this
  server: password, certificate and browser sign-in), the checkbox when adding a connection, or
  **Read-only** beside an editor tab's session id. **Start sessions read-only** is a default for
  your sessions in that tab, not a restricted account: new tabs, New session, a reload and the
  replacement for a lost session open read-only, and the server is asked for a read-only session
  at sign-in, so one that has none (before 2.13.0) refuses there, in its own words, before anything
  runs. It is kept with the tab's sign-in (in `sessionStorage`; for browser sign-in, with the flow,
  so it survives the identity provider's round trip) and is shown ticked whenever it applies. A
  link with `?read_only=1` ticks it (and, on a page already signed in, makes that page's new
  sessions read-only); the parameter is read once and leaves the address bar at once, and
  `?sign_in=browser&read_only=1` opens a read-only workspace in one click. Restricting a person
  for real stays a `readonly` token role or grants. The box shows the session the tab has: it is checked and
  locked only once the server says that session is read-only, and shows a pending state while it
  is asked. It cannot be unchecked on that session; choose **New session**, then uncheck it
  before running to request a writable session. With no session open, the box is the tab's choice
  for the next one, which the server confirms before anything runs. A connection's setting
  applies to sessions opened after it (new tabs, New session, a reload, the replacement for a
  lost session); an open read-write session stays so until its box is ticked. Automatic
  replacement retains read-only. When the server refuses (temporary sequences, a transaction
  with work in it, an older server without read-only sessions), the session stays as it was,
  read-write, and the server's message says what to do before ticking again; only when the
  outcome is unknown (no answer, the session gone) does the tab end the session and say why.
  Upload is not offered where its session would be read-only: in a read-only tab (its Upload,
  the schema browser's Upload button, a dropped file) or on a connection saved with read-only
  sessions (also the schema browser's "Upload data…" items); the tooltip says why.
- 📊 **Results grid** for up to a million rows (only the rows in view are drawn), with DuckDB's
  own formatting of decimals, dates, timestamps, intervals, lists, structs, maps and blobs.
  - **Sort**: click a column header (again for descending, a third time to clear); NULLs sort
    last either way. **Filter rows…** keeps the rows where any column contains the text.
  - **Resize columns**: drag a header's right edge, double-click it to fit, or focus it and use
    the arrow keys.
  - **Select** like a spreadsheet: click a cell; arrows, Home/End, Page Up/Down and Ctrl/⌘ with
    them move it; Shift (keys or click) or a drag selects a range, scrolling past the edge; row
    numbers select rows (drag for several); Ctrl/⌘+A selects every row shown; Esc keeps only
    the active cell. The toolbar says how much is selected; a sort or filter starts over.
  - **Copy**: Ctrl/⌘+C copies the selection as text and as an HTML table, so Excel and Google
    Sheets paste it as cells, full values (not the grid's shortened text), NULL as an empty
    cell, a line break kept inside its cell, and text like `00123` kept as text; a single cell
    copies as its bare value. **Copy** in the toolbar copies the rows shown, with headers.
  - **Inspect**: double-click a cell, or press Enter, for the whole value; nested values and
    JSON text are pretty-printed (every digit of a big number kept). **Copy value** copies it;
    Esc closes, and the selection is still there.
  - **Expand** fills the tab with the results; **Restore** brings the editor back.
  - **GEOMETRY** columns (Arrow `geoarrow.wkb`) show as WKT, exactly as DuckDB's `ST_AsText`
    writes it, with the type (and CRS) in the header, `GEOMETRY('EPSG:4326')`; the filter, Copy
    and the text downloads use the same WKT, Parquet and Arrow keep the geometry. **Grid / Map**
    in the toolbar draws the rows shown (filtered and sorted) from one geometry column (pick it
    when there are several); hover a shape for its row, click it for the row's values. The
    inspector maps the one value and gives it as GeoJSON. Longitude/latitude (a geographic CRS,
    or no CRS with coordinates that fit) goes on a world basemap, Web Mercator (EPSG:3857) is
    unprojected onto it, any other CRS is drawn as plain x, y. Nothing leaves the server's
    origin: the basemap is Natural Earth's land and borders (1:110m, then 1:50m zoomed in),
    files of the UI's own, loaded with the map's code only when a map opens (Leaflet). e2e:
    `geometry.spec.ts`; unit: `geometry.test.ts`, against DuckDB's own text for every geometry
    type and dimension (`test/unit/fixtures/make-geometry.mjs`).
- 🛑 **Cancel** stops the statement on the server, not just the wait for it, and says how far
  a script got and whether the transaction now needs a rollback.
- 🗂️ **Schema browser** (the side panel; hide it with the panel button in the header, drag its
  edge to resize): the catalogs, their schemas, **Tables** and **Views** in separate groups,
  and columns with their types, each level listed when opened through the Chargewire metadata
  calls, so it shows exactly what the server's access control lets the user see. The active
  tab's catalog starts open; `temp` (one session's own) is left out.
  - **Double-click** a name, or **drag** it into the editor: tables and views go in fully
    qualified (`lake.main.orders`), schemas as `catalog.schema`, columns as their name, quoted
    where needed (`lake.main."Order Lines"`).
  - The **…** button or a right-click: Insert name, Copy name, Preview data (a new tab with
    `SELECT * … LIMIT 100`, run at once, on that catalog and schema), Insert column names,
    Insert SELECT statement, Show definition (views; open it in a new tab to change it), Use
    this catalog / Use this catalog and schema (not while the active tab has a transaction).
  - **Search tables and views** (two or more characters) finds them by name in every catalog
    the user may see, up to 100; click one to show it in the tree. Esc clears.
  - A run that creates, drops, alters, attaches or detaches something lists what's open again;
    **Refresh** does it by hand. A listing that fails says why, with **Retry**.
- 💡 **Autocomplete** (as you type, or Ctrl+Space): after `FROM`, `JOIN`, `INTO`, `UPDATE`,
  `TABLE` or `DESCRIBE`, the current schema's tables, then the catalog's schemas and the
  catalogs; after a dot, a catalog's schemas, a schema's tables, or a table's columns with
  their types (also through an alias, `o.` for `FROM orders o`); elsewhere, the statement's
  columns, the server's functions (inserted with parentheses) and keywords. Names that need
  quotes are inserted quoted; nothing is offered inside a string or a comment. The lists come
  from the server, as the user may see them, kept a few minutes and refreshed after a run
  that changes the catalog.
- 💾 **Saved queries** (the side panel's first tab): your SQL in folders and sub-folders,
  **kept in this browser** (IndexedDB, for each user of each server): they don't follow you
  to another browser or computer, and clearing the site's data removes them. **Export all to
  a file** and **Import from a file** (the … at the top of the panel) move them between
  browsers.
  - **Save** (Ctrl/⌘+S in the editor) asks for a name and a folder the first time and updates
    the same query after that; the tab shows a dot while it has unsaved changes. **Save as…**
    saves a copy under a new name.
  - Click a query to open it (or go to the tab that already has it), on the catalog and schema
    it was saved with. Click a folder to select and open it: new folders and imports go there.
  - Drag a query or folder onto a folder, or onto **Top level**. Each row's **…** (or a
    right-click) renames it, downloads it (a query as `.sql`, a folder as a `.zip` of its
    `.sql` files) or deletes it (a folder with everything in it, after asking).
  - **Import .sql files** adds `.sql` files as queries in the selected folder.
  - Names are unique within a folder; up to 1,000 folders 20 deep and 5,000 queries of up to
    1 MB each. In a private window, or with site data blocked, the panel says it can't keep
    them, and everything else works.
- 🎭 **Run as** (with access control on, for a user holding roles): a tab acts with one of
  the user's roles (`SET ROLE`) or **All my roles**, and the schema browser and autocomplete
  list what that role sees. Locked while a transaction is open. An administrator, who holds
  every right already, has no picker.
- 📤 **Upload data** (the toolbar's **Upload data**, the schema browser's upload button and
  **Upload data…** on a catalog's or schema's menu, or a file dropped anywhere on the page): a
  CSV, TSV, Excel (.xlsx, .xls, .xlsb), Parquet, JSON lines or JSON array, or Arrow IPC file
  (stream or file) into a table. The dialog has GizmoData Cloud's fields, labels and messages:
  File; Catalog (or the session's); Schema (or **New schema…**); Table, from the file's name
  (`Sales Q3 2026.xlsx` → `sales_q3_2026`); **If the table…** create (fails if it exists),
  append (the file's columns matched to the table's by name, any case; a table column the file
  lacks gets NULL; a file column the table lacks stops the upload before it starts) or replace
  (the table's columns and rows become the file's); Header row (Detect, or say); and the CSV
  delimiter (Detect, or up to 4 characters; `\t` or `tab` for a tab) or the Excel worksheet
  (the workbook's sheets, the first by default).
  - **Preview & column types** (folded away until opened): the first 100 rows as they will
    load, each column's type to change (VARCHAR, BIGINT, DOUBLE, DECIMAL(p,s), BOOLEAN, DATE,
    TIMESTAMP, TIMESTAMPTZ, TIME), its name to change, or **Skip column**; a value that doesn't
    fit its type is shown in red. Parquet and Arrow columns keep the file's own types. Notes say
    what was detected or left out (an encoding that isn't UTF-8, empty rows, error cells, merged
    ranges, the 1904 date system). An append's types are the table's unless picked, and a
    warning lists where the file's and the table's differ.
  - **Reading**: in a Web Worker (`upload.worker`, a file of its own), so a large or malformed
    file can't freeze the page; it ends when the dialog closes or the upload is cancelled. CSV,
    JSON lines, Parquet (with parquet-wasm, row group by row group) and Arrow streams are read
    as they upload, in pieces of about 8 MB, at any size; Excel workbooks and JSON arrays are
    read whole, up to 100 MB (Arrow IPC files up to 1 GB). Types are inferred from the first
    20,480 rows, as DuckDB's CSV sniffer does, except that a whole number with a leading zero
    (`00123`) stays text; CSV text is UTF-8 or UTF-16 with a byte order mark, else
    Windows-1252, with a note. Excel (SheetJS Community Edition, below): numbers, text (a
    "number stored as text" stays text unless a number type is picked), booleans, and dates
    and times by the cells' number formats in the workbook's date system; a formula's saved
    value (formulas aren't calculated, macros never run); error cells NULL; empty rows left
    out; a merged range's value in its first cell; at most 32,767 characters a cell and
    1,048,576 rows, as Excel itself.
  - **Sending**: its own Chargewire session (as the tab's **Run as** role), one transaction, and
    one bulk-ingest request (§8.1) per piece, in the file's order: the first creates or
    replaces the table, the rest append. Nothing is visible until the commit; an error or
    **Cancel upload** rolls back, and the table is as it was. A partitioned ingest (§8.3) isn't
    used: its rows have no order, and a browser can't stream a request body (so each part
    would be held in memory all the same). The progress bar counts the file read, the rows
    and the bytes sent.
  - **Errors** say what and where: a value that doesn't convert names its line (CSV, JSON) or
    cell (Excel) and column; the server's own refusals (CREATE or INSERT not granted, a row
    policy, a type it can't convert) come as it words them, after "Permission denied:" for a
    permission. **Done** closes; **Upload another** starts over; **Query this table** opens a
    tab with `SELECT * … LIMIT 100`; the schema browser and autocomplete list the new table.
  - e2e: `upload.spec.ts` (an .xlsx with two sheets, a CSV, Parquet and JSON lines read back by
    value; append, replace and create on an existing table; a 200 MB CSV in pieces with
    progress; cancel; a user without CREATE; a dropped file; the schema browser's entry);
    unit: `upload.test.ts` (inference, the CSV reader, Excel's date systems and cell types,
    JSON, conversions), with workbooks written by hand (`test/unit/workbook.ts`).
- 💾 **Downloads**: CSV, TSV, JSON and Excel (.xlsx) hold the rows as shown (the grid's filter
  and sort); Parquet and Arrow IPC (.arrows) the whole result with the server's exact column
  types. Excel keeps numbers as numbers where it holds them exactly, text (`00123`) as text.
- 📐 **Sizes**: drag the bar under the editor, or the side panel's edge, to resize them;
  double-click a bar for the default size, or focus it and use the arrow keys (Shift for
  bigger steps), Home and End. The sizes are kept in this browser and shared by every tab.
- ❓ **How the editor works** (the **?** at the end of the tab bar): a short summary of
  sessions (with this server's idle timeout, from the session document's `idle_timeout_s`),
  transactions, statements, results, and what stays in this browser.
- 📱 **On a phone-sized screen** (760 px wide or less) the side panel sits above the editor at
  full width, without the bar, and the page scrolls; a note says a larger screen is easier,
  and its **×** hides it in this browser.
- 👥 **Sessions**: an administrator sees every session on the server and can end one
  (`KILL SESSION`); everyone else sees their own.
- 🛡️ **System Admin** (a user granted `SYSTEM ADMIN`): `SET ROLE SYSTEM ADMIN` in a tab makes
  its session act as the administrator; the tab and the header show a **System Admin** badge
  while it does, and the administrator's pages are offered, each through a session of its own
  that says `SET ROLE SYSTEM ADMIN` too. The UI never remembers it: the tab asks its session
  (`HARDCHARGER_IS_SYSTEM_ADMIN()`) after `SET ROLE`, `RESET ROLE`, a refused statement and a
  refusal on one of those pages, so `RESET ROLE`, a revoke or **New session** closes them.
  e2e: `system-admin.spec.ts`; unit: `test/unit/systemAdmin.test.tsx`.
- 🧭 **API** (`/ui/api`): the server's Chargewire API in [Swagger UI](https://github.com/swagger-api/swagger-ui)
  (`swagger-ui-dist`, pinned, in the build: nothing comes from a CDN), from the OpenAPI
  document the server lists in discovery (capability `openapi`, `links.openapi`, normally
  `GET /chargewire/v1/openapi.json`); a server without one gets a short note instead. The page's
  code (about 1.7 MB, 435 KiB gzipped) loads only when the page is first opened. Every
  request goes to this origin: the document's `servers` are replaced by it and the server
  switcher and **Authorize** are gone. **Try it out** is signed in as you: a request
  interceptor adds `Authorization: Bearer …` to each request to this origin as it is sent
  (and removes any Authorization header from a request anywhere else), so Swagger UI never
  holds the token, and nothing new is stored; the Curl and Request URL it shows are the
  request without it. A binary answer (an Arrow IPC stream above all) is offered as
  **Download file** (`result.arrows`) instead of being printed as text. Swagger UI's own dark
  theme follows the app's. e2e: `api.spec.ts` (operations listed, Try it out on POST and GET
  with the page's token, an Arrow download, nothing sent to another origin, the dark theme,
  and a server without the document); unit: `apiDocs.test.ts` (which requests get the token).
- 🔐 **Hardcharger's own sign-in and access control.** The password goes once to
  `POST /chargewire/v1/auth/token`; the browser keeps only the short-lived access token, in memory
  and this tab's `sessionStorage`, never in `localStorage` or a cookie. Under mutual TLS, the
  browser presents its client certificate to load `/ui` at all, and with
  `--mtls-certificate-sign-in` the page offers **Sign in with my certificate** (the UI uses
  fetch's default credentials mode, never `omit`, which would leave the certificate off).
  With browser sign-in on the server (`oauth_client_id`, Chargewire's `oauth_browser`), the page
  offers **Sign in with <provider>** (or "single sign-on"): it starts a flow with `return_to`
  set to itself, keeps the flow's poll secret in this tab's `sessionStorage`, goes to the
  identity provider, and on its return (the flow id in the URL fragment, which it removes at
  once) collects the access token with the secret, or shows why the sign-in failed. A
  fragment naming a flow this tab didn't start is ignored. A link with `?sign_in=browser` (as
  GizmoData Cloud's Connect opens) starts that sign-in on its own, once: only when the server
  offers it, nobody is signed in and the page isn't the way back from a flow; the parameter
  leaves the address bar before the flow starts (so a reload, Back or a failure can't loop),
  and a failure shows the reason as a failed click does; with `&read_only=1` the sign-in it
  starts is read-only (above). e2e: `oauth.spec.ts`, against a mock identity provider
  (`test/e2e/idp.ts`); unit: `test/unit/sign-in-link.test.tsx`, `read-only-sign-in.test.tsx`.
- 🎨 The Hardcharger™ bull logo (its light or dark variant to match the theme), GizmoData's
  orange and Chargewire blue, light and dark themes (the system's choice until you pick one), Inter
  embedded in the build (SIL Open Font License 1.1,
  served as `/ui/fonts/Inter-LICENSE.txt`).

## 🛡️ Serving it

`npm run build` writes a self-contained directory, `dist/`: `index.html`, the icons (`favicon.ico`,
`favicon.svg`, `apple-touch-icon.png`, `app-192.png`, `app-512.png`) and `manifest.json`,
`fonts/Inter-LICENSE.txt`, and `assets/` with content-hashed file names. The server embeds it and serves it with these rules
(written down once in [`scripts/ui-contract.mjs`](scripts/ui-contract.mjs), which
`scripts/serve.mjs` and the e2e tests use):

| Request                                                             | Answer                                                          |
| ------------------------------------------------------------------- | --------------------------------------------------------------- |
| `/ui`                                                               | `308` to `/ui/`                                                 |
| `/ui/` and any path under `/ui/` whose last segment has no dot      | `index.html` (the app's own routes, such as `/ui/sessions`)     |
| an existing file                                                    | the file, with its content type (`.wasm` is `application/wasm`) |
| a missing file (anything under `/ui/assets/`, or a name with a dot) | `404`, `Cache-Control: no-store`                                |
| anything else outside `/ui` and `/chargewire`                       | not the UI's: the server's own `404`                            |

`/ui/assets/*` is `Cache-Control: public, max-age=31536000, immutable`; everything else
(`index.html` above all) is `no-cache`, so a new build is picked up at once. The server sends
a file gzip makes smaller as `Content-Encoding: gzip` (with `Vary: Accept-Encoding`) to a client
that accepts it and plain otherwise, each with its own `ETag`, and answers `If-None-Match` with
`304`. Every `/ui`
response carries `X-Content-Type-Options: nosniff`, `Referrer-Policy: no-referrer`,
`X-Frame-Options: DENY`, `Cross-Origin-Opener-Policy: same-origin`,
`Cross-Origin-Resource-Policy: same-origin` and this Content-Security-Policy:

```text
default-src 'self'; script-src 'self' 'wasm-unsafe-eval'; worker-src 'self';
style-src 'self' 'unsafe-inline'; img-src 'self' data:; font-src 'self'; connect-src 'self';
object-src 'none'; base-uri 'none'; form-action 'self'; frame-ancestors 'none'
```

The e2e tests run under this policy and fail on any violation; taking `'wasm-unsafe-eval'` or
`'unsafe-inline'` out makes them fail. The exceptions:

- `'wasm-unsafe-eval'`: the Parquet export, and the Parquet reader in the upload worker,
  compile WebAssembly. It allows WebAssembly only, not `eval` of JavaScript.
- `style-src 'unsafe-inline'`: the editor writes `<style>` elements and style attributes at run
  time, and Swagger UI (the API page) sets style attributes.
- `img-src data:`: two small images in the editor's stylesheet (the color picker's
  background), and Swagger UI's icons, which its stylesheet carries as `data:` SVGs.

The editor's and the upload's workers are files of their own (`worker-src 'self'`, no `blob:`).

When an upgrade replaces the hashed files, a tab opened before it may ask for one that is gone.
The page then reloads after 0, 3 and 10 seconds (long enough for a rolling restart), and after
that says that a new version is available. The header and the schema browser stay usable
throughout: the pages sit inside an error boundary of their own, inside the layout.

## 📦 How the server embeds it

`npm run build` writes `dist/`; `npm run package` packs it as
`release/hardcharger-ui-<version>.tar.gz` (the version is the server's, from
`server/CMakeLists.txt`): one directory, `hardcharger-ui/`, with the built files and `MANIFEST`
(a `<sha256>  <path>` line per file). The SHA-256 of `MANIFEST`, the _content SHA-256_, names
the build whatever the compression, and the build is reproducible: the same commit gives the
same content SHA-256 on any machine. `npm run package` also writes `SHA256SUMS` and
`hardcharger-ui-<version>.CONTENT_SHA256`.

CI builds the UI once per run, from this directory, and every server build in that run embeds
that tarball (`-DHARDCHARGER_WEB_UI=…`; [`server/cmake/web_ui.cmake`](../server/cmake/web_ui.cmake)
checks every file against `MANIFEST`, gzips each one and logs the content SHA-256). The server
answers a client that accepts gzip with the embedded bytes as they are, and inflates them for one
that doesn't. A release attaches the same tarball and its content SHA-256 next to the server's,
for serving the UI some other way (`scripts/serve.mjs` below).

## 🛠️ Developing

Node 24 or later.

```bash
npm ci
HARDCHARGER_UI_DEV_SERVER=http://127.0.0.1:31337 npm run dev   # http://localhost:5173/ui/, /chargewire proxied to the server
npm run lint        # eslint (typed rules, React hooks) and prettier
npm run typecheck   # the app, the unit tests, the e2e tests and the configs (a planted error fails it)
npm test            # unit tests (vitest)
npm run build       # dist/, then checks it: no inline code, hashed assets, nothing missing
npm run package     # release/hardcharger-ui-<version>.tar.gz, SHA256SUMS, its CONTENT_SHA256
```

The JavaScript client, `@gizmodata/chargewire`, is vendored, not installed from a registry.
`vendor/` holds the package `npm pack` makes from
[gizmodata/chargewire-js](https://github.com/gizmodata/chargewire-js) at the
commit pinned in [`vendor/chargewire-js.json`](vendor/chargewire-js.json) (and
`package-lock.json` pins its hash again). `node scripts/vendor-chargewire.mjs --verify --rebuild`
rebuilds that commit and checks every file; `--update <commit>` moves the pin.
After an update, run `npm install ./vendor/gizmodata-chargewire-2.5.0.tgz` to refresh
the installed package and lockfile even when the package version is unchanged.
The client exposes `ResultStream.statement()`; the editor reads its standard
statement document before closing the stream to obtain distribution metadata.

SheetJS Community Edition (`xlsx`, Apache-2.0), which reads Excel workbooks for Upload data, is
published on SheetJS's own CDN: npm's `xlsx` stopped at 0.18.5, which has known vulnerabilities
(CVE-2023-30533 and CVE-2024-22363, fixed in 0.19.3 and 0.20.2). `vendor/` holds the 0.20.3
release's tarball, [`vendor/sheetjs.json`](vendor/sheetjs.json) its source and SHA-256;
`node scripts/vendor-sheetjs.mjs --verify` checks it (`--fetch` also compares the CDN's copy),
and `npm run vendor:verify` runs both checks. Advisory databases list every version of npm's
`xlsx` as affected, since no fixed version is on npm; `npm audit` skips a `file:` dependency.

### End-to-end tests

The e2e tests run the build in Chromium and WebKit against a real `hardcharger-server` with
access control on, which needs PostgreSQL. They start the server themselves, seed it (data, a
tenant and a non-admin user) and fail, never skip, without one:

```bash
docker run -d --name hardcharger-ui-test-pg -e POSTGRES_USER=hardcharger \
  -e POSTGRES_PASSWORD=hardcharger -e POSTGRES_DB=hardcharger \
  -p 127.0.0.1:55460:5432 postgres:17-alpine
export HARDCHARGER_UI_TEST_SERVER_BINARY=/path/to/hardcharger-server
# HARDCHARGER_UI_TEST_RBAC_STORE_URI=postgresql://… (default: that container)
npx playwright install chromium webkit
npm run build && npm run test:e2e
```

With `HARDCHARGER_UI_TEST_EMBEDDED=1` the tests run against the UI a server build embeds
(`hardcharger-server --web-ui`, built as in the [main README](../README.md#️-build-from-source))
instead of `dist/` served by `scripts/serve.mjs`, and include `*.embedded.spec.ts`: mutual TLS,
with its own server and certificates, which can't run through a proxy (the server binds tokens
to the certificate presented to it). CI runs them this way. The tests read only
`HARDCHARGER_UI_TEST_*` variables, and the server they start gets none of the shell's
`HARDCHARGER_*` settings.

Every page in every test fails the test on a console error, an uncaught exception, a CSP
violation or an HTTP answer of 400 or more, unless the test declares that error (and then the
error must happen). They cover sign-in (and the server's refusal of a wrong password), a
returning visitor's reload, running, errors, cancel, tabs, the row limit, the schema browser,
copying in both browsers (read back by pasting, the way a person would), every export (Parquet
read back), a stale build's recovery (a page module answered with 404), and a non-admin user who
sees only their tenant's catalog and is signed out when an administrator ends their sessions.

CI ([`server.yml`](../.github/workflows/server.yml)) runs the lint, typecheck and unit tests, the
client's provenance check, and the e2e tests in both browsers against the Linux x86-64 server
built in the same run, whenever `ui/`, the server's web UI code or the chargewire submodule
changes, and always on `main` and on tags; a release waits for them. The provenance check
clones the repository named by the pin anonymously (or
`HARDCHARGER_UI_CHARGEWIRE_JS_GIT` pointing at a local checkout).

## 📄 License

[Apache License 2.0](../LICENSE). Inter: [SIL Open Font License 1.1](public/fonts/Inter-LICENSE.txt).

The build writes `dist/third-party-notices.txt` (served at `/ui/third-party-notices.txt`, linked
from **About** as **Open-source licences**): every npm package in the bundle, lazy chunks and the
editor's worker included, with its version, licence and the licence and notice files its package
ships ([`scripts/third-party-notices.mjs`](scripts/third-party-notices.mjs), a Vite plugin). The
build fails when a bundled package declares no licence, ships no licence file, or has a licence
outside the plugin's allow-list (MIT, ISC, BSD-2-Clause, BSD-3-Clause, Apache-2.0, 0BSD,
BlueOak-1.0.0, CC0-1.0, Unlicense, Python-2.0, MPL-2.0; a named exception for Inter's OFL-1.1),
and it lists any copyleft one in its warnings. The release archives ship the file as
`THIRD_PARTY_NOTICES-web-ui.txt`, beside the server's `THIRD_PARTY_NOTICES.md`.

### Editing and example queries

Format the document or selection using Alt+Shift+F or the editor context menu, with Undo.
When the selected catalog/schema contains TPC-H or TPC-DS tables, the benchmark picker offers
all 22 or 99 queries. Selection opens a new tab preserving server, role, catalog/schema and row
limit; it neither runs SQL nor replaces the current tab. Query progress, execution-detail links
and Monitor tag filters are described in [SQL Monitor](../docs/sql-monitor.md).

Distributed internal SQL uses named filename and nested-SQL binds. Expand an entry's
**Parameters** to inspect their redacted values; nested SQL has its own formatting toggle.
The formatter recognizes named `$binds` without changing `$tag$…$tag$` strings.
SQL copied from these entries needs its parameters to execute. Parameter copies include
truncation/omission flags; see [capture limits](../docs/sql-monitor.md#a-clusters-nodes-and-distributed-statements).

### Per-tab distribution

On a cluster, the editor toolbar offers **Distribution: Off / Auto / Force**. Off runs
on this node, Auto distributes when the planner considers it worthwhile, and Force
requires a distributed plan (unsupported statements can fail). The choice changes
only this tab's session and leaves the editor and results intact. It is disabled while
running or in a transaction. Before the session opens it displays **Server default**;
choosing a mode opens the session. Manual `SET`/`RESET hardcharger.distribution` is
reflected after the run, and **New session** returns to the server default.

The cluster server exposes read-only `options.hardcharger_distribution` (`off`, `auto`,
`force`) in its Chargewire session document; clients change it with
`SET SESSION hardcharger.distribution`. The field is absent on standalone servers.
The control uses the selected tab's server, including saved remote servers. Older
servers without the field do not show it.

### Switching a tab's connection

Use **Connection** to move a tab to another connected server while preserving its SQL,
name and row limit. The old session and results are cleared. Catalog and schema selectors
load the new connection's defaults immediately; the distribution selector also starts
fresh and uses that server's default when its editor session opens. Switching is disabled
while a query, distribution-setting change or transaction is in progress.
