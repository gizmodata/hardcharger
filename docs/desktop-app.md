# Desktop app

Hardcharger combines a native server dashboard with the server's SQL workspace.
The desktop app is available for macOS and Windows from v2.1.0 and for Linux
as a preview from v2.15.1. The server and CLI remain available separately.

![Desktop dashboard in its light theme, shown in the design preview with sample data](assets/desktop-preview-light.png)

## Runtime requirements

- **macOS:** version 15 or later on Apple silicon; WebKit and Keychain are supplied by the OS.
- **Windows:** x64 or Arm64 with Microsoft Edge WebView2. The MSI installs WebView2 if missing;
  that download needs an internet connection. Passwords use Windows Credential Manager.
- **Linux Preview** supports x86-64-v3 and Arm64 desktops with glibc 2.35 or newer,
  GTK 3 and WebKitGTK 4.1. Use an unlocked Secret Service provider such as GNOME
  Keyring to save credentials. A tray is optional.

The server, CLI, DuckDB and web UI are bundled. No separate Node.js, Python, Docker or
database installation is required. Optional DuckDB extensions download when first needed
and are cached for later use.

## Choose a download

Download the package for your computer from the matching [GitHub release](https://github.com/gizmodata/hardcharger/releases).

| Package | Use it for |
| --- | --- |
| `Hardcharger-desktop-macos-arm64.dmg` | macOS desktop app on Apple silicon; drag Hardcharger to Applications. Release builds are signed and notarized. |
| `Hardcharger-desktop-windows-amd64.msi` or `-arm64.msi` | Windows desktop app; choose x64 or Arm64. Release installers are signed. |
| `Hardcharger-desktop-linux-amd64.deb` or `-arm64.deb` | Linux Preview for Ubuntu 22.04+ or Debian 12+. |
| `Hardcharger-desktop-linux-amd64.AppImage` or `-arm64.AppImage` | Linux Preview for Fedora or other compatible desktops. |
| `hardcharger-<platform>-<arch>.tar.gz` / `.zip` | Server and CLI for terminals, automation and service deployment. |
| `Hardcharger-windows-amd64.msi` or `-arm64.msi` | Windows installer for the command-line tools, added to PATH. |

Feature-branch preview packages can be unsigned or ad hoc signed. They are review builds;
release signing and notarization are checked by the release workflow. App stores are
follow-up work.

### Install on Linux

Check your architecture with `uname -m`. Use `amd64` for `x86_64` or `arm64` for
`aarch64`. Verify the download against the release's `SHA256SUMS`. Choose one format.

Both `amd64` desktop packages bundle the optimized server, which requires
**x86-64-v3**, including AVX2. If you have an older CPU or a virtual machine
that hides AVX2, use the [baseline server and CLI](../README.md#binaries).
The one-line installer selects that build automatically. For a manual install,
download `hardcharger-linux-amd64-baseline.tar.gz`. There is no baseline desktop app.

On Ubuntu or Debian, install the package from the download directory and open
**Hardcharger** in the applications menu.

```sh
sudo apt install ./Hardcharger-desktop-linux-amd64.deb
```

On Fedora, save the AppImage in a writable directory and launch it as your normal user.

```sh
chmod +x Hardcharger-desktop-linux-amd64.AppImage
./Hardcharger-desktop-linux-amd64.AppImage
```

Without FUSE 2, prefix the launch command with `APPIMAGE_EXTRACT_AND_RUN=1`.
If WebKit shows a blank window with the NVIDIA driver, try launching with
`WEBKIT_DISABLE_DMABUF_RENDERER=1`. For the DEB the executable is `hardcharger-desktop`.
If the desktop has no tray, use the window switcher to restore the minimized dashboard.
**Ctrl+Q** quits Hardcharger and stops the server.

## Start and open the workspace

1. Open **Hardcharger**. By default it starts its own server on `127.0.0.1:31337`.
2. Choose **Open SQL workspace** to open the server's embedded web UI, signed in by the app.
3. Use **Start**, **Stop** and **Restart** on the dashboard or in the menu bar/system tray.
   Stop and Restart ask for confirmation before closing SQL windows, interrupting active
   work and disconnecting clients. Cancel or Escape leaves the server running.
4. Close the dashboard to keep the server running. Choose **Quit Hardcharger** to shut down
   the server and app. Quitting any other way (the Dock, a logout, a shutdown) stops the
   server too, and if the app ever goes away without stopping it (a crash, a forced quit),
   the server notices and stops on its own. **Launch at login** is optional, under Settings.

If a server from a previous run of the app is still running when the app opens (one left by
an older version, for example), the Local server page says so, with its process id and port,
and offers **Stop it**. Until it is stopped, Start refuses with that message rather than
"port already in use".

The controller starts the same `hardcharger-server` executable as the command-line package,
as a child process. The SQL workspace connects to it over Chargewire. The app bundles the
`hardcharger` command-line client too. It owns a separate database and preferences directory;
it does not automatically adopt an existing command-line database or server. A port conflict
is reported instead of attaching to another server.

The desktop app runs as the signed-in user. Menu-bar/tray residency does not keep a sleeping
computer awake or make the app a system service. Use the server packages with your service
manager when the server must operate independently of a desktop login.

Closing the **SQL workspace** ends that window's sessions before closing. An open
transaction requires confirmation; Cancel or Escape keeps the workspace and its sessions.
Reopening starts fresh sessions and restores saved editor text. Closing the workspace
also closes its query-detail windows and ends their observer sessions. Cancelling the
transaction-close prompt keeps those windows open too. Closing the desktop
dashboard leaves the server running and minimizes the window on Linux.
On macOS, the **Window** menu lists open workspaces and query inspectors, including
windows behind the dashboard. Clicking the Dock icon returns to the window you were
using. With no visible window, it opens the dashboard.

## Connect other programs on this computer

In the default mode, **Only this computer**, the server listens on `127.0.0.1` only, over plain
HTTP: connections never leave the computer, so there is no certificate to trust. Its
administrator is `hardcharger`, with a password the app generates the first time it starts the
server (or the first start after you update from a version without one) and keeps in macOS
Keychain, Windows Credential Manager or Linux Secret Service. It stays the same across restarts and relaunches until
you change it.

The dashboard's **Administrator credentials** card shows the user name and the password, masked:
**Reveal** shows it, **Copy password** copies it to the clipboard without showing it, and
**Generate new password** replaces it. While the server is running, Generate new password
restarts it, after the same confirmation as Restart, and the old password stops working at once;
update any program that saved it.

**Connect from this computer** has the same **Web UI**, **Python / ADBC**, **JDBC**, **CLI** and
**JavaScript** tabs as the network examples below, pointing at `127.0.0.1:<port>` with TLS off.
The examples read the user name and password from `HARDCHARGER_USER` and `HARDCHARGER_PASSWORD`
and never include the password itself; set those in the program's environment, or let the CLI
prompt for it. For a browser, open the Web UI address and sign in as `hardcharger`.

The password is kept out of **Export YAML**, the server log, the server's command line and the
connection examples; the server receives it in its environment. Any program running as your user
on this computer can reach `127.0.0.1` and sign in with these credentials, as it could read other
files of yours: share the computer's account only with people you'd give the database to. If the
credential store can't be used (a denied Keychain prompt, no Secret Service on Linux), the server
still starts, with a password for that run only, and the card says so.

## Settings and logs

**Settings** exposes options from the bundled server, grouped by category. Search setting
names, enable **Override** to change a default, and use dropdowns for booleans and fixed
choices. Save settings before starting; server options take effect at its next start.
Unsaved or invalid network settings block startup and show what needs attention.

**Import YAML** previews changes before applying them. **Export YAML** omits passwords
and other secrets. Desktop-managed networking and credentials are set through the app,
and desktop preferences such as launch at login are not server YAML options. Sensitive
values are stored in macOS Keychain, Windows Credential Manager or Linux Secret Service. macOS may ask permission
to read the app's saved credential, especially after an ad hoc preview rebuild.

**Text size.** Make every window bigger or smaller (the dashboard, the SQL workspace and query
details) with **View → Bigger / Smaller / Actual Size**, the same shortcuts as Safari (⌘+ or ⌘=,
⌘−, ⌘0, and the numeric keypad's + and −; Ctrl on Windows and Linux), or **Settings → Application → Text
size**. The shortcuts work with the cursor in the SQL editor too, and type nothing there. The
size is remembered and applied to each window as it opens, after a relaunch too. macOS's own
**Accessibility → Display → Text size** is not followed: macOS gives apps no way to read it, and
web content (which the app's windows are) doesn't receive it.

**Logs → Live tail** follows new output every two seconds. Turn it off to pause, or use
**Refresh** for a single update. Scrolling up keeps your place while you read earlier lines.

The SQL workspace's [Server Configuration tab](sql-monitor.md#server-configuration) edits
supported runtime settings. Those changes are separate from saved desktop settings and
do not survive a server restart.

## Allow connections from other computers

1. Stop the server and open **Settings → Network access**.
2. Choose **Allow network connections**. Select the listen IP and enter the server DNS
   name/IP clients will use. Detected local addresses and the computer's hostname help
   fill these fields; they do not create DNS records or change firewall rules.
3. Keep **TLS — encrypted** selected. Supply certificate-chain and private-key PEM paths,
   or choose **Generate certificate and key**. Set the administrator user name and password.
4. Choose **Save settings**, then start the server. The dashboard shows the SQL workspace
   and connection examples for other computers. Allow inbound TCP traffic on the selected port
   in your firewall if needed, and keep this computer awake.

**Connect from another computer** has tabs for **Web UI**, **Python / ADBC**, **JDBC**,
**CLI** and **JavaScript**. Each shows a text example with a clipboard button, populated
with the saved DNS name/IP and port. Client examples use `hardcharger://` (JDBC uses
`jdbc:hardcharger://`); the Web UI tab uses the matching HTTP(S) URL. TLS is detected from
the server endpoint, so an HTTP server's examples explicitly disable encryption.
Examples read the client's credentials from `HARDCHARGER_USER` and
`HARDCHARGER_PASSWORD`; saved server passwords are never copied. For a private CA,
set `HARDCHARGER_TLS_ROOTS` to its public PEM certificate on the client, or use the
CLI's `--tls-roots` option. Browser clients need their own CA trust setup.

A generated certificate covers the chosen name and current detected addresses and lasts
one year. The app shows the public CA certificate and its SHA-256 fingerprint. Share only
`Hardcharger-local-CA.crt`; keep `server.key` private. Clients can trust that CA or pass it
to the CLI with `--tls-roots /path/to/Hardcharger-local-CA.crt`.

**Open SQL workspace** asks for explicit approval if its generated CA is not trusted yet.
On macOS it requests trust for the current user and server address; Windows opens the
current-user certificate import wizard. On Linux, **Trust CA and open workspace** uses
`pkexec` to request administrator approval to trust this CA **for all users and hostnames**.
Review the SHA-256 fingerprint before approving. If you prefer manual import, use
**Show certificate**. An administrator can copy the public CA file with a `.crt` suffix
to `/usr/local/share/ca-certificates/` and run `update-ca-certificates` on Ubuntu or
Debian, or to `/etc/pki/ca-trust/source/anchors/` and run `update-ca-trust` on Fedora.
Then choose **I already trusted it — retry**. Certificate
verification stays enabled. Other client computers need their own trust setup. A changed
address may require a new certificate and renewed trust.

**Only this computer** is the default. Invalid network settings never silently switch the
server back to local-only mode. HTTP is an explicit unencrypted alternative for a private
network; it sends credentials and SQL without encryption.

## Monitor and configure the server

Since Hardcharger 2.15 the desktop app can join its server to a cluster, run a small local
cluster for trying distributed queries, and monitor any cluster. The
[distributed query guide](distributed.md) explains clusters themselves.

### Connect to an existing cluster

In the SQL workspace, choose **Cluster → Connect to a cluster**. Enter a node's
client address and sign in as an unrestricted administrator. The **Server** selector
switches between this server and saved remote connections. This works with the desktop's
local server stopped too. You can also save the connection under **Settings → Remote servers**.

The Cluster page shows the connected node, cluster UUID, membership and node health,
plus active statements across the nodes. It refreshes every five seconds and names nodes
that fail to answer. Expand **Distributed fragments** on a statement to see its distribution
details. **SQL Monitor** on an individual node retains its query history and detailed profiles.
Membership is visible without instrumentation; active work requires instrumentation on
the participating nodes. Monitoring opens its own session and does not use an editor's transaction.

### Try a local cluster on this computer

To check distributed queries without other machines, stop the local server, choose
**Settings → Join a cluster → Local cluster on this computer (testing)**, pick 2, 3 or 4
nodes, save and start. The desktop's server then starts that many nodes in all: itself
(`node-1`) and worker copies of the bundled server. The workers listen on 127.0.0.1 only,
whatever the network settings, and use a throwaway cluster certificate authority made at
each start. Threads and memory are split evenly between the nodes. The workers stop with
the server, including when the app quits or the server crashes. Their folders, logs,
certificates and sample data are in `Hardcharger-local-cluster` beside the database.

Open **Cluster** in the SQL workspace. Under the membership table (**Cluster · 3 of 3
nodes alive**), the **Local cluster** panel lists the processes: **Stop worker** stops one
and **Kill** ends it as a crash would; **Start worker** brings it back. **Create TPC-H
sample** writes TPC-H at the chosen scale factor (0.1, 1 or 10) to a DuckLake that every
node attaches read-only as `tpch_sf0_1`, `tpch_sf1` or `tpch_sf10`, so a query such as
`SELECT l_returnflag, count(*) FROM tpch_sf1.lineitem GROUP BY l_returnflag` can run
across the nodes. A local cluster checks that distributed queries work; all nodes share
this machine, so it is not a speed test. Choose **Standalone server**, save and start to
turn it off. A local cluster can't be combined with joining another cluster, and with
access control on it needs a PostgreSQL access-control store.

![Desktop settings with a three-node local cluster selected](assets/desktop-local-cluster-setup.png)

### Join the desktop's local server to a cluster

1. Stop the local server and enable **Settings → Network access**. Choose an address
   reachable by the other nodes and complete the client-facing TLS and administrator settings.
2. Under **Join a cluster**, select **Join an existing cluster**.
3. Supply the existing cluster's UUID and shared key, a unique node name, a separate
   cluster port and its advertised address. Supply the cluster CA certificate and this
   node's certificate and private-key paths. These are separate from the client-facing
   certificate; the node certificate must match its selected identity convention.
4. Enter peer cluster URLs, one per line. Configure peers to discover this node too, or
   configure the shared PostgreSQL access-control store under Server options. Nodes also
   need access to the shared data they query.
5. Choose the node role and distribution policy, save, and start. Open **Cluster** in
   the workspace to verify that the node joined and its peers are alive.

![Desktop cluster setup with example node addresses and certificate paths; shared key concealed](assets/desktop-cluster-setup-light.png)

The shared key uses the OS credential store and is omitted from exported YAML and
the generated server YAML. Mutual TLS is the default for node traffic. Plaintext peers
are an explicit development option. The server validates certificate files and the full
configuration when it starts; startup errors appear on the dashboard and in Logs.

To leave, stop the server, choose **Standalone server**, save and start again. This sets
`cluster_enabled: false` and preserves the cluster UUID, node name, ports, peers, certificate
paths, role, distribution policy, advanced options and saved shared key. Select **Join an
existing cluster**, save and start to reuse them. YAML import/export preserves the same
boolean and public settings; secrets stay in the OS credential store. Existing YAML without
the boolean keeps its previous behavior. Update other nodes' peer lists separately.
Quitting the desktop app stops its node, and sleep can
make it unreachable; use a managed server deployment for nodes that must stay available.

The workspace includes the same administrator tabs as the server's browser-based `--web-ui`:

- **SQL Monitor** shows active work, recent outcomes, timeouts, queue status and captured
  profiles. Enable `enable_instrumentation` in desktop Server options, save, and restart.
  The editor's **Profile** control (Off, Standard, Detailed) turns profile capture on for that
  tab's session, without a `SET`.
- **Server Configuration** shows session and global values and allows supported runtime
  edits and resets, even without instrumentation.

Both require an unrestricted administrator. See the [SQL Monitor guide](sql-monitor.md)
for status meanings, profiles, session controls and runtime-setting scopes. For building
and signing the app, see [desktop/README.md](../desktop/README.md).

**About Hardcharger** links to the documentation, product website and GizmoData.

## Updates

Hardcharger Desktop checks for a newer release shortly after it opens and every six hours,
and shows **Update available** in the header when there is one. Click it to read the release
notes, then **Download and restart** (or **Download and install** while the server is
stopped). The download runs while the server keeps working. If the server is running, the
app asks before stopping it, as **Stop** does: the SQL workspace closes, active queries are
interrupted and clients disconnect. It then installs the update, restarts, and starts the
server again if **Start server when Hardcharger opens** is on. **Skip this version** hides
that release's badge; **Later** keeps it.

**About Hardcharger** shows the app's own version, **Check for updates**, and two settings:
**Check for updates automatically** (on by default) and **Include release candidates** (off).
Updates are signed with GizmoData's update key, and the app installs only a package whose
signature matches it and names the version being installed. On Windows, installing asks for
administrator approval, as the original installation did. An offline computer or a failed
check never affects the server. Linux updates retain the original package format and
architecture. Updating a DEB requires administrator approval. Keep the AppImage in a
writable location to allow replacement in place.

2.1.x releases can't update themselves: install the newest release once from the
[downloads](#choose-a-download), and later releases update in-app.
