# Releasing the server

A server release is a `v*` tag on a commit of `main`. The tag runs `.github/workflows/server.yml`
on that commit: the full matrix (Linux, macOS, Windows, the web UI, the AddressSanitizer (with
UndefinedBehaviorSanitizer) and ThreadSanitizer jobs, iOS, desktop and Android) gates everything, and only then are the images pushed and the GitHub
Release created. The version arithmetic lives in `.github/scripts/release.sh`, which the
workflows call and `.github/scripts/test-release.sh` tests on every run.

The tag's Linux arm64 server must also pass the performance budgets against earlier stable
releases and upstream DuckDB. The GitHub Release includes the checksummed performance baseline
archive. See [the benchmark workloads and thresholds](benchmarks.md#comparing).

### Engine SDK verification

For an SDK update, review the release assets in `gizmodata/hardcharger-engine`.
Update the tag, its resolved source commit and the SHA-256 of the release's
`SHA256SUMS` file together in `server/scripts/duckdb-source.sh`. Check the
manifest against the release asset digest. Keep that digest in source control
so replacing the remote archive and its manifest together fails verification.
On an SDK cache miss, `.github/actions/dep-cache` calls
`server/scripts/install-engine-sdk.py`. It checks the tag, manifest,
platform archive and embedded metadata before replacing the installation.
The cache key includes the pins and installer. Run
`server/tests/test_extension_build_cache.py` when changing this path.

The ThreadSanitizer shards use the pinned `linux-arm64-tsan` engine release SDK with its optional
extensions compiled with TSan and linked in. The dependency cache verifies the SDK provenance,
TPC-DS instrumentation, OpenSSL linkage and allocator configuration. The server links the same
instrumented OpenSSL archives shipped in the SDK. Public extension
modules are not instrumented, so their atomic synchronization is invisible to TSan. Native
release builds and ASan retain runtime loading, including signed-module repository replacement
tests; only those two runtime replacement tests are omitted from the TSan job. All
extension workloads still run there, and any unsuppressed sanitizer report fails the job.

### Comparing release gate times

For [#118](https://github.com/gizmodata/hardcharger/issues/118), compare full manual runs
with the same test sources and dispatch options. Record elapsed time through the last gate,
runner minutes by runner type, and the test counts in both passes on each platform.
The Windows serial and parallel jobs test the same unsigned binaries on independent
standard runners. Add their pytest counts **per architecture**. For ThreadSanitizer, add
both passes across both shards and count Chargewire conformance once, on shard 1.

The [v2.15.0 release run](https://github.com/gizmodata/hardcharger/actions/runs/48696153925)
spent 58 and 81 minutes on the two ThreadSanitizer jobs. Their serial tests took 8 and
45 minutes, and conformance added 18 minutes to the first job. The module assignments
in `server/tests/conftest.py` keep the long TPC suites on the second job and put
plan exchange on the first. When changing the split, compare the union of collected
test IDs against an unsharded collection under the same markers and check for overlap.

## Versions

Two forms, nothing else:

| Form | Example | Means |
|---|---|---|
| `X.Y.Z` | `2.0.0` | a release |
| `X.Y.Z-rc.N` | `2.0.0-rc.1` | release candidate N of `X.Y.Z` (N from 1, no leading zeros) |

The version lives in `server/CMakeLists.txt`, in two lines, because CMake's
`project(... VERSION)` takes numbers only:

```cmake
project(hardcharger VERSION 2.0.0 LANGUAGES C CXX)
set(HARDCHARGER_VERSION_SUFFIX "-rc.1")   # "" for a release
```

Everything reports the two together (`2.0.0-rc.1`): `hardcharger-server --version`,
`hardcharger --version`, `HARDCHARGER_VERSION()`, `hardcharger_settings()`, the
`hardcharger_build_info` metric, the `/chargewire` discovery document and server-info, the
instrumentation's `instances` row, the web UI's About dialog and its tarball
(`hardcharger-ui-2.0.0-rc.1.tar.gz`), and the Windows executable's version strings. CMake refuses
any other suffix.

Two places can't hold `-rc.N` and use numbers instead:

- **Windows version resources and the MSI.** The executable's numeric `FILEVERSION` and the MSI's
  `ProductVersion` are `2.0.0.1` for `2.0.0-rc.1` and `2.0.0` for `2.0.0` (`release.sh
  msi-version`). Windows Installer ignores the fourth field when it compares versions, so the
  candidates and the release of one `X.Y.Z` count as the same version. `AllowSameVersionUpgrades`
  in `installer/Hardcharger.wxs` makes each one replace whatever is installed: `rc.1`, then
  `rc.2`, then the release, all upgrade in place. The fourth field only tells the candidates apart
  in Programs and Features.
- **The Python package (`python/`).** Its own version is PEP 440, so its candidate of 2.0.0 is
  `2.0.0rc1` (tag `python-v2.0.0rc1`). Its `SERVER_VERSION` pin, and `HARDCHARGER_VERSION`, take the
  server's form (`2.0.0-rc.1`) or the PEP 440 one; both download the release tagged `v2.0.0-rc.1`.
  From 2.1.0 onward, the package release matches the server exactly: server `X.Y.Z` uses
  package `X.Y.Z` and tag `python-vX.Y.Z`. Python-only fixes use `X.Y.Z.postN` and
  `python-vX.Y.Z.postN`; `SERVER_VERSION` continues to point at server `X.Y.Z`.
  Keep package metadata, runtime `__version__`, and the download pin aligned, and run
  `.github/scripts/check_python_version.py`. Both server and Python CI enforce this;
  a server release tag requires the base package without a post suffix. The release
  publishes the matching package itself (see [After the release](#after-the-release)); push a
  `python-vX.Y.Z.postN` tag by hand only for a Python-only fix.

## What a tag publishes

| | `v2.0.0-rc.1` (release candidate) | `v2.0.0` (release) |
|---|---|---|
| GitHub Release | pre-release, never "latest" | release, made "latest" |
| Release notes | CHANGELOG `## [2.0.0-rc.1]` | CHANGELOG `## [2.0.0]` |
| Images, ghcr.io and docker.io | `:2.0.0-rc.1`, `:sha-<short>` | `:2.0.0`, `:latest` |
| Tarballs and zips | `hardcharger-<platform>.tar.gz` / `.zip`, plus `hardcharger-linux-amd64-baseline.tar.gz` (any x86-64 CPU) | the same names |
| MSIs | `Hardcharger-windows-<arch>.msi`, ProductVersion `2.0.0.1` | the same names, `2.0.0` |
| Web UI tarball | `hardcharger-ui-2.0.0-rc.1.tar.gz` | `hardcharger-ui-2.0.0.tar.gz` |
| `SHA256SUMS` | every tarball, zip and MSI | the same |
| Code signatures | macOS binaries Developer ID signed and notarized, Windows executables and MSIs Authenticode-signed (see [Code signing](#code-signing)) | the same |

A release candidate never moves `:latest`, and no tag ever pushes a floating `:2.0` or `:2`.
Because GitHub never makes a pre-release the latest release, `releases/latest` and the
one-line installer's default keep resolving to the last release; a candidate installs only by
name (`HARDCHARGER_VERSION=2.0.0-rc.1`, `--version 2.0.0-rc.1`). The platform assets keep
version-free names, which the installers and the Python package download by.

## Android and Google Play

Android is a mandatory tag release gate. Its reusable build shares the run's web UI,
checks ARM64/x86_64 native libraries, runs phone/tablet instrumentation, and signs the
AAB with the protected upload key. `Hardcharger-android.aab` is included in the GitHub
release and `SHA256SUMS`; `android-candidate.json` records its version code and source.
After publication, `android-play` automatically uploads that exact candidate as an
internal-testing **draft** through the tag-restricted `google-play-internal` environment.
There is no manual GitHub approval gate. Review/discard an older draft first. Testing
rollout and production remain manual Play Console decisions, matching the iOS flow.

Only `server.yml` creates signed candidates, using its run counter for increasing
Android version codes. For upload-only retry, dispatch `android.yml` on the same tag
with `candidate_run_id` set to the original server run. Main's run on the release
commit (re-run after the release, step 6 of "Cutting one") warms the Android cache, which
makes native dependency installs available to future tags. See [Android CI/CD](../android/play/CI.md) for credentials and provenance checks.

## Code signing

Every `v*` tag signs what users run on macOS and Windows; a release can't be published unsigned.

| Platform | What is signed | How |
|---|---|---|
| macOS | `hardcharger-server` and `hardcharger` in `hardcharger-macos-arm64.tar.gz` | Developer ID Application: Gizmo Data LLC, hardened runtime, secure timestamp, notarized by Apple (`toitlang/action-macos-sign-notarize`, as GizmoSQL) |
| Windows | `hardcharger-server.exe` and `hardcharger.exe` in each zip, and each MSI | Authenticode, SHA-256 digests, RFC 3161 timestamp (DigiCert), with GizmoData's code-signing certificate in Azure Key Vault (`AzureSignTool`, `.github/scripts/azure-sign.ps1`; the key never leaves the vault) |

The Linux tarballs and the container images aren't code-signed; `SHA256SUMS` covers every asset.

**Order.** The tests run on the unsigned binaries, then they are signed, and only then packed:
the macOS build job signs and notarizes both binaries before it packs the tarball (and smoke-tests
the signed ones); windows.yml's `sign` job signs the two executables from each tested zip, checks
them and zips them again, the `msi` job builds each MSI from that signed zip, signs the MSI and
runs the install test on it. `SHA256SUMS` is computed over the signed files. The server is signed
with `server/macos/entitlements.plist`, which turns off only library validation, so that DuckDB
can load extensions a user `INSTALL`s (they aren't signed by our team); the client has no
entitlements. Bare executables can't be stapled: Gatekeeper finds their notarization ticket online.
Apple may accept a submission before that ticket is available to the runner. The mandatory
verifier retries its online lookup for up to 110 seconds, then fails if no ticket appears.
It does not retry or waive broken signatures, wrong signing identities or Gatekeeper rejection.

Signing also retries the specific `codesign` error "The timestamp service is not available."
up to six attempts, waiting 10, 20, 40, 60 and 60 seconds. The server and desktop workflows
install `.github/scripts/codesign-retry.py` as a PATH shim; it always invokes the system
`/usr/bin/codesign` with the original arguments. Other signing errors and all verification
calls return immediately. Certificate import, notarization submission and the mandatory
signature/entitlement checks retain their existing behavior.

**Checks.** `.github/scripts/verify-macos-signature.sh` (codesign `--verify --strict`, the
Developer ID requirement for our Team ID, the hardened runtime, the timestamp, the notarization
ticket, Gatekeeper's `spctl` assessment, the exact entitlements) and
`.github/scripts/verify-windows-signature.ps1` (`Get-AuthenticodeSignature` Valid, a timestamp,
`signtool verify /pa`, one signer for every file) run in the signing jobs, the executables'
checks first shown to refuse an unsigned binary. Then `verify signatures (macos-arm64)` and `verify signatures (windows)`
check the very artifacts the release takes (each first shown to refuse a copy with one byte
changed) and run them, the Windows one on Windows on Arm, which runs both platforms' executables.
On a tag the image job and the release need both checks, and the release job fails, visibly,
unless every job it needs succeeded and the run signed.

**When.** Every `v*` tag, and a manual run with `sign`
(`gh workflow run server.yml --ref release/v2.0.0-rc.1 -f sign=true`), which signs and checks
everything a tag would and publishes nothing. Never on pull requests or pushes; every other run
leaves the artifacts unsigned, as before.

**Credentials.** All in the repository's `production` environment, none at repository level:
`APPLE_CERTIFICATE` (the Developer ID Application certificate and key, a base64 `.p12`; valid to
2030), `APPLE_CERTIFICATE_PASSWORD`, `APPLE_ID_USERNAME` and `APPLE_ID_PASSWORD` (the Apple ID and
app-specific password notarization uses), `APPLE_TEAM_ID`, and `AZURE_CLIENT_ID`,
`AZURE_TENANT_ID`, `AZURE_KEY_VAULT_URI` and `AZURE_CERT_NAME`. The environment admits only `v*`
tags and `release/*` branches, so only those runs can read them; only the jobs that sign or check
signatures enter it (the build job's macOS leg only on a signing run). Azure signs in by OIDC, no
stored secret: the existing code-signing app registration has a federated credential for the
subject `repo:gizmodata@181902052/hardcharger@1422890225:environment:production`. This
repository's OIDC tokens use GitHub's immutable subject format, owner and repository with their
numeric IDs, so the credential keeps working through a rename and can't be matched by another
repository that later takes the name.

To check a download yourself: `codesign --verify --strict --verbose=2 bin/hardcharger-server` and
`spctl --assess --type open --context context:primary-signature -v bin/hardcharger-server` on macOS
(`accepted`, `source=Notarized Developer ID`), `Get-AuthenticodeSignature .\bin\hardcharger-server.exe`
or the file's Properties > Digital Signatures on Windows.

## Cutting one

1. In `server/CMakeLists.txt`, set the numbers and the suffix (`-rc.N`, or `""` for the release).
2. In `CHANGELOG.md`, move `[Unreleased]` into `## [2.0.0-rc.1] - YYYY-MM-DD` (the release:
   `## [2.0.0] - YYYY-MM-DD`). The heading is matched as text, so it must be exactly that.
3. Check locally: `.github/scripts/release.sh version` prints the version,
   `.github/scripts/release.sh changelog 2.0.0-rc.1` prints the notes, and
   `bash .github/scripts/test-release.sh` passes.
4. Commit, push the commit to a release branch (`git push origin <sha>:refs/heads/release/v2.0.0-rc.1`)
   and open a pull request to main. Main takes pull requests only (the check `test`, linear
   history), so the release commit reaches main through its pull request, and the tag goes on the
   commit that lands there. The pull request's run tests the matrix, unsigned and without the
   sanitizers. The Python package workflow runs its required `test` job and checks whether
   the pinned server release is published. Its three `real server` jobs run when that release
   exists; otherwise they are skipped for that commit and do not run later (the package is
   first tested against the new server by the publishing run, where they are required). Every
   package publishing run requires the server release and all download/integration checks to
   pass.
   To run the whole gate first, signed, publishing nothing:
   `gh workflow run server.yml --ref release/v2.0.0-rc.1 -f sign=true -f full=true -f ios=true -f android=true`.
   To prove a fix on one leg or job before that (after one failed), run only it:
   `gh workflow run server.yml --ref <branch> -f only=<leg or job>` (`linux-amd64`, `linux-arm64`,
   `macos-arm64`, `windows-amd64`, `windows-arm64`, `web-ui`, `asan`, `tsan`, `ios`, `android`;
   `.github/scripts/select-jobs.sh` lists what each keeps). Such a run never counts as a tested
   commit for main, and packages and publishes nothing.
5. Merge the pull request (squash: the commit on main is a new one, with the same tree). Fetch,
   check that `origin/main` is that commit, tag **it** and push **only the tag**:
   `git fetch origin && git tag v2.0.0-rc.1 origin/main && git push origin v2.0.0-rc.1`. Its run
   is the full gate, and it publishes. Never tag the release branch's own commit: it is not on
   main and can't get there. A merge writes a new commit, and a direct push of it to main is
   refused by the branch rules (or passes as an administrator's bypass, which is not a way to
   release). Being on main is also what lets the Python package's
   `github-release` job create `python-vX.Y.Z` on the commit with the workflow's token: GitHub
   refuses that token a new ref that brings in workflow-file changes no branch has yet ("Resource
   not accessible by integration", 403). 2.5.0 changed `server.yml` and `desktop.yml` on a commit
   main didn't have; its PyPI upload went out, then the GitHub Release failed until main had the
   commit (2026-11-03).
6. The merge starts two runs on main that can't succeed yet. Main's own server run would test
   the whole matrix a second time beside the tag's: cancel it (`gh run cancel <id>`). The Python
   package's run fails in `real server`, on a server that isn't published yet (2.4.1's did,
   2026-10-29). Once the tag's run has published the release, re-run both (`gh run rerun <id>`): main's
   server run then finds the tag's successful run on that commit
   (`.github/scripts/already-tested.sh`), skips every test and builds the `:main` image from the
   tag run's binaries, and the Python run downloads the server it pins. Then delete the release
   branch: `git push origin --delete release/v2.0.0-rc.1` (main and the tag hold the commit now).
7. Check that `:main` is the release:
   `docker run --rm --pull always ghcr.io/gizmodata/hardcharger:main --version`
   prints `Hardcharger X.Y.Z`. Nothing else notices when it isn't: if main's run on the release
   commit stays cancelled (step 6), and the next push to main changes only documentation (which
   skips the server workflow), `:main` stays on the previous release, and the docs' CI, which
   builds its reference from `:main`, fails on the new version (2.4.1: `:main` said 2.4.0 for a
   day). Re-run main's run on the release commit (`gh run rerun <id>`): it finds the tag's tested
   run and only builds the image.
8. Release the docs at the same version: [The docs](#the-docs).

A tag that isn't `v` plus the version in `server/CMakeLists.txt`, or that has no (or an empty)
CHANGELOG section, fails in the workflow's first job (`changes`), before the matrix runs, and
nothing is published; the image job checks the tag again before it pushes, and the release job
checks both. The next candidate is a new tag (`-rc.2`); a
published tag is never moved.

## After the release

The tag's `downstream` job runs only once the `release` job has succeeded: every gate passed,
the signatures checked and the GitHub Release published. It dispatches, on the same tag:

- `workflow.yml` with `release: X.Y.Z`, which tests the package against the published server
  and publishes `hardcharger` `X.Y.Z` (`X.Y.ZrcN` for a candidate) to PyPI, then creates
  `python-vX.Y.Z` on the same commit. It refuses to publish unless it runs on the tag `vX.Y.Z`,
  that GitHub Release is published, and the package is exactly the matching version.
- `adbc-images.yml` with `publish=true`, the release's version and the newest stable
  `hardcharger-adbc` release, which builds, tests and publishes `:X.Y.Z-adbc`.
- `homebrew.yml` with `version: X.Y.Z`, for a release only (never a candidate). It calls
  [gizmodata/homebrew-tap](https://github.com/gizmodata/homebrew-tap)'s `bump-hardcharger.yml`,
  which points the `hardcharger` formula and the `hardcharger-desktop` cask at the release's
  assets (from its `SHA256SUMS`), installs and tests them with brew on macOS, Linux x86-64 and
  Linux arm64, and pushes to the tap only when all three passed. It pushes with the
  `HOMEBREW_TAP_DEPLOY_KEY` secret, a deploy key for that one repository. A release older than
  the tap's version (a patch to an earlier line) leaves the tap alone.

It waits for them all and fails, with links to the runs, when any does, then checks that PyPI,
both registries and the tap have them. A red `downstream` means the server release is out and
something after it isn't: fix the cause and re-run that workflow by hand, not the tag (for
Homebrew: `gh workflow run homebrew.yml --ref vX.Y.Z -f version=X.Y.Z`; add `-f dry_run=true`
to run everything but the push).

### The docs

Every release gets a docs release of the same version
([gizmodata/hardcharger-docs](https://github.com/gizmodata/hardcharger-docs); a docs-only fix
later is `X.Y.Z.postN`). Nothing starts it: it is part of releasing, done once `:main` is the
release (step 7 above), because the docs' CI builds its reference from `:main` and fails on any
difference. Skipped, the docs say the previous version and their CI stays red (2.4.0 and 2.4.1
went out without one; the site said 2.3.0 until 2026-10-30).

1. In a new worktree of hardcharger-docs at `origin/main`, regenerate the reference from the
   release's binaries and its sources:

   ```bash
   gh release download vX.Y.Z -R gizmodata/hardcharger -p hardcharger-macos-arm64.tar.gz -D "$tmp"
   tar xzf "$tmp/hardcharger-macos-arm64.tar.gz" -C "$tmp"
   HARDCHARGER_DOCS_BIN_DIR="$tmp/hardcharger-macos-arm64/bin" \
   HARDCHARGER_DOCS_HARDCHARGER_SRC=<hardcharger checkout at vX.Y.Z> \
   HARDCHARGER_DOCS_CHARGEWIRE_SRC=<chargewire checkout at main> \
     python3 scripts/gen_reference.py
   ```

   That covers the version on every page, the release notes, the configuration, SQL and CLI
   reference and the Chargewire page. It doesn't cover the guides.
2. Go through the release's CHANGELOG section. Every added option, statement or behavior a user
   would look for gets its guide section, with `test` examples, which the docs' CI runs against
   the server (2.4.0's access-control statements in init SQL had none until 2.4.1's docs).
3. `npm version X.Y.Z --no-git-tag-version`, and a `## [X.Y.Z] - YYYY-MM-DD` section in the docs'
   `CHANGELOG.md`.
4. Open a PR. When `build`, `links`, `browsers` and `examples` pass (and the new examples are
   listed as `ok` in the examples log), merge it, tag the merge commit `vX.Y.Z` and push the tag.
   Its run tests again, publishes the GitHub Release and deploys the site.
5. Check that https://docs.hardcharger.gizmodata.com/reference/versions/ says `X.Y.Z`.

## Bundled ADBC images

The `ADBC images` workflow (`adbc-images.yml`) publishes `:<server-version>-adbc`
to the same GHCR and Docker Hub repositories. It also updates `:latest-adbc` for
the current stable server release; older releases and candidates never move it.
Both native Linux architectures must build, load all 15 drivers and query the
running server through the `hardcharger` manifest before the multi-architecture
tags are published. The same test queries a Quack server that the running server
starts (`INSTALL quack`, so the test container needs the network) through the
`quack` manifest, checks that both drivers report the version their manifest
names, and loads GizmoSQL, Oracle and Db2 through the driver manager as far as
their connection error (no such server runs in the test). It fails when any driver
prints a deprecation warning on stderr. The server image is
resolved to a digest before building.

A server release runs this itself ([After the release](#after-the-release)). Run it by hand to
rebuild the driver layer (a new driver release, new native pins) without re-releasing the server,
or to retry a failed run:

```bash
# Build and test first without publishing.
gh workflow run adbc-images.yml --ref main \
  -f server_version=2.13.4 -f driver_tag=v2.7.2 -f publish=false
# After it succeeds, publish the same pinned versions.
gh workflow run adbc-images.yml --ref main \
  -f server_version=2.13.4 -f driver_tag=v2.7.2 -f publish=true
```

The native pins in `docker/prepare-adbc-drivers.py` are GizmoSQL 2.0.18, Oracle
1.1.0, Db2 0.3.0 and Quack 1.1.0; Hardcharger defaults to 2.7.2 for a run by hand
and is selected with `driver_tag` (a server release passes the newest stable one).
The others stay pinned so a rebuild of an old release gets the drivers it shipped with.
Oracle 1.1, Db2 0.3, Quack 1.1 and Hardcharger 2.7 name their options as the
[ADBC driver style guide](https://adbc-drivers.org/building-drivers/style-guide.html) asks
(`oracle.*`, `db2.*`, `quack.*`, `hardcharger.*`) and print a deprecation warning on stderr
for an old `adbc.<driver>.*` name; the smoke test sets each driver's options under the new
names and fails when any driver's stderr says "deprecated". Read a driver's release notes for
renamed options when moving its pin.
Every native release asset is checked against GitHub's SHA-256 digest before it enters the Docker context, and its library
must be an ELF shared object for the architecture being staged that exports the
entrypoint its manifest names. GizmoSQL's and Hardcharger's archives carry their
manifest template; Oracle's, Db2's and Quack's carry none, so the script writes
those manifests with the entrypoint and license it pins for each
(`AdbcDriverOracleInit`, `AdbcDriverDb2Init`, `AdbcDriverQuackInit`, MIT): read
a driver's changelog for a changed entrypoint or asset name when moving its pin.
Quack 1.x reaches DuckDB 2.0 Quack servers only; 0.1.0-alpha.11 was the last
release for DuckDB 1.5's. Credentials stay
outside the image. The other ten drivers are installed from the public dbc
registry using dbc 0.3.1; the installed version inventory is saved in the image.
Update these pins when refreshing the driver layer, then rerun this workflow.
The base server release does not need to be rebuilt or retagged.

For a local build, stage both architectures with
`python3 docker/prepare-adbc-drivers.py`, then build `docker/Dockerfile.adbc` with
`BASE_IMAGE` pointing at the desired released server image. Run
`bash docker/test-adbc.sh <image>` to check the drivers and manifest discovery.
The Python test tools are installed only in a disposable test image.
