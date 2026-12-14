#!/usr/bin/env python3
"""Single-node compatibility gate: a candidate build against a baseline build (the latest release
or main), each started as a user would start a server of its own, with nothing but the admin
password set. Exits non-zero when the candidate differs in a way the gate does not allow.

  python single_node_gate.py --baseline <main build dir> --candidate <build dir> [--steps ...]

Steps (all by default):
  start     listening TCP/UDP sockets, thread count (at 5 s and 25 s), startup log messages, server
            and DuckDB settings, hardcharger_* functions. Must be equal, except: settings listed in
            documented_new_settings.txt may be new; version and instance id may differ.
  upgrade   the baseline writes a database file and a DuckDB access-control store (table, user,
            role, grant); the candidate opens them: rows, grants and the user's sign-in must hold
            and its log must have no warning or error.
  suites    the baseline tree's single-node pytest files (SUITES below, or --suites) against each
            build, each build with its own unit-test and client binaries; every test that passes
            on the baseline must pass on the candidate. Failures on both are reported as
            pre-existing.
  timing    (opt-in, --steps timing --tpch <harness data dir>) TPC-H, 22 queries x 3 runs, both
            servers up and each query run alternately; fails when the total of medians is more
            than --timing-limit (default 1.10) times the baseline's.
  dbo       (opt-in, --steps dbo --dbo <dir from prepare_dbo.sh>) the DB Olympics workload at SF1, as
            Hardcharger's entry runs it (dbo_gate.py): five-period load, 409 queries; fails on any
            query that errors or answers differently on the candidate only, a query over 1.10x
            and +20 ms (confirmed by 9 more rounds), a total over 1.03x or loads over 1.15x.

A build dir holds hardcharger-server, hardcharger and hardcharger-unit-tests, each build
configured with -DHARDCHARGER_WEB_UI=<the ui tarball of its own tree> (npm run build && npm run
package in ui/), or every web_ui test fails on it. The default server
port (31337) must be free: `lsof -nP -iTCP:31337 -sTCP:LISTEN`. Reports go to --out (JSON per
step). Only this machine's processes it started are stopped (by PID)."""
from __future__ import annotations

import argparse
import difflib
import json
import os
import pathlib
import random
import re
import secrets
import socket
import statistics
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ElementTree

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import httpx  # noqa: E402
from chargewire_client import Client  # noqa: E402

DEFAULT_PORT = 31337
ALLOWED_TO_DIFFER = {"hardcharger.version", "hardcharger.instance_id"}
DUCKDB_PATH_SETTINGS = {"secret_directory", "extension_directory", "home_directory", "temp_directory"}
SUITES = """test_server.py test_authentication.py test_login_guard.py test_query_progress.py
test_query_profile_capture.py test_sql_monitor.py test_instrumentation.py test_settings_defaults.py
test_startup_log.py test_statement_queue.py test_result_streaming.py test_prepared_statement_params.py
test_readonly_session.py test_kill_session.py test_web_ui.py test_web_ui_unit.py test_web_ui_remotes.py
test_ducklake.py test_metrics.py test_health_check.py test_system_catalog.py test_introspection.py
test_rbac_policies.py test_rbac_policy_exemptions.py test_rbac_enforcement.py test_rbac_views.py
test_rbac_battery.py test_catalog_access.py test_tenant_isolation.py test_graceful_shutdown.py
test_admission_controller.py test_redaction.py test_bulk_ingest.py""".split()
PASSWORD = secrets.token_hex(12)


def binary(build: pathlib.Path, name: str) -> pathlib.Path:
    path = build / name
    if not path.exists():
        sys.exit(f"{path} is missing: build `{name}` in {build}")
    return path


def port_free(port: int) -> bool:
    with socket.socket() as s:
        try:
            s.bind(("127.0.0.1", port))
        except OSError:
            return False
    return True


def some_free_port() -> int:
    while True:  # below 32768: macOS and Linux hand out the ranges above to outgoing connections
        port = random.randint(21000, 32000)
        if port_free(port):
            return port


class Server:
    def __init__(self, build: pathlib.Path, cwd: pathlib.Path, label: str, args=(), port: int = DEFAULT_PORT):
        self.cwd, self.port = cwd, port
        self.log_path = cwd / f"{label}.log"
        self.log = open(self.log_path, "w")
        env = {"HOME": str(cwd), "PATH": "/usr/bin:/bin", "HARDCHARGER_ADMIN_PASSWORD": PASSWORD}
        self.proc = subprocess.Popen([str(binary(build, "hardcharger-server")), *args], cwd=cwd, env=env,
                                     stdout=self.log, stderr=subprocess.STDOUT)
        self.url = f"http://127.0.0.1:{port}"
        deadline = time.monotonic() + 60
        while True:
            if self.proc.poll() is not None:
                raise RuntimeError(f"{label} exited at startup: {self.log_path.read_text()[-2000:]}")
            token = self.token("hardcharger", PASSWORD)
            if token:
                break
            if time.monotonic() > deadline:
                raise RuntimeError(f"{label} did not answer in 60 s")
            time.sleep(0.2)
        self.session = Client(base_url=self.url, token=token).new_session()

    def token(self, user: str, password: str) -> str | None:
        try:
            r = httpx.post(f"{self.url}/chargewire/v1/auth/token",
                           json={"grant_type": "password", "username": user, "password": password}, timeout=10)
        except httpx.HTTPError:
            return None
        return r.json()["access_token"] if r.status_code == 200 else None

    def stop(self):
        self.proc.terminate()
        self.proc.wait(timeout=60)
        self.log.close()


def listening(pid: int):
    def names(*args):
        out = subprocess.run(["lsof", "-nP", "-a", "-p", str(pid), *args, "-Fn"], capture_output=True, text=True).stdout
        return sorted({line[1:] for line in out.splitlines() if line.startswith("n")})
    return names("-iTCP", "-sTCP:LISTEN"), names("-iUDP")


def threads(pid: int) -> int:
    if sys.platform == "darwin":
        return len(subprocess.run(["ps", "-M", "-p", str(pid)], capture_output=True, text=True).stdout.splitlines()) - 1
    return len(list(pathlib.Path(f"/proc/{pid}/task").iterdir()))


def log_messages(path: pathlib.Path) -> list[str]:
    """Each line without its time, ids and version numbers: what a reader of the log sees."""
    out = []
    for line in path.read_text().splitlines():
        line = re.sub(r"^\S+Z\s+", "", line)
        line = re.sub(r"\b(s|q)_[a-z0-9]{32}\b", "<id>", line)
        line = re.sub(r"\b[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}\b", "<uuid>", line)
        line = re.sub(r"\b\d+\.\d+\.\d+\b", "<version>", line)
        out.append(line)
    return out


def probe(build: pathlib.Path, out: pathlib.Path, label: str) -> dict:
    cwd = pathlib.Path(tempfile.mkdtemp(dir=out, prefix=f"start-{label}-"))
    server = Server(build, cwd, label)
    try:
        time.sleep(5)
        pid = server.proc.pid
        tcp, udp = listening(pid)
        first = threads(pid)
        s = server.session
        settings = {r["name"]: [r["global_value"], r["default_value"]]
                    for r in s.rows(sql="SELECT name, global_value, default_value FROM hardcharger_server_settings()")}
        duck = {r["name"]: r["value"] for r in s.rows(sql="SELECT name, value FROM duckdb_settings()")}
        functions = sorted({r["f"] for r in s.rows(
            sql="SELECT DISTINCT function_name AS f FROM duckdb_functions() WHERE function_name ILIKE 'hardcharger%'")})
        time.sleep(20)  # whatever a timer starts later: sweepers, heartbeats
        tcp_later, udp_later = listening(pid)
        later = threads(pid)
    finally:
        server.stop()
    return {"tcp": tcp, "udp": udp, "tcp_25s": tcp_later, "udp_25s": udp_later, "threads_5s": first, "threads_25s": later,
            "settings": settings, "duckdb_settings": duck, "functions": functions, "log": log_messages(server.log_path)}


def step_start(baseline, candidate, out, documented: set[str]) -> list[str]:
    b, c = probe(baseline, out, "baseline"), probe(candidate, out, "candidate")
    (out / "start.json").write_text(json.dumps({"baseline": b, "candidate": c}, indent=1, default=str))
    problems = []
    for key in ("tcp", "udp", "tcp_25s", "udp_25s"):
        if b[key] != c[key]:
            problems.append(f"{key} sockets: baseline {b[key]}, candidate {c[key]}")
    for key in ("threads_5s", "threads_25s"):
        if b[key] != c[key]:
            problems.append(f"{key}: baseline {b[key]}, candidate {c[key]}")
    bs, cs = b["settings"], c["settings"]
    for name in sorted(set(bs) - set(cs)):
        problems.append(f"setting removed: {name}")
    for name in sorted(set(bs) & set(cs) - ALLOWED_TO_DIFFER):
        if bs[name] != cs[name]:
            problems.append(f"setting {name}: baseline {bs[name]}, candidate {cs[name]}")
    new = sorted(set(cs) - set(bs))
    for name in new:
        if name not in documented:
            problems.append(f"new setting not in documented_new_settings.txt: {name} = {cs[name]}")
    for name in sorted(documented - set(new)):
        print(f"note: documented_new_settings.txt lists {name}, which is not new (or not there)")
    bd, cd = b["duckdb_settings"], c["duckdb_settings"]
    for name in sorted((set(bd) | set(cd)) - DUCKDB_PATH_SETTINGS):
        if bd.get(name) != cd.get(name):
            problems.append(f"DuckDB setting {name}: baseline {bd.get(name)!r}, candidate {cd.get(name)!r}")
    removed = sorted(set(b["functions"]) - set(c["functions"]))
    if removed:
        problems.append(f"functions removed: {removed}")
    added = sorted(set(c["functions"]) - set(b["functions"]))
    print(f"start: {len(new)} new settings, {len(added)} new functions: {added}")
    diff = [line for line in difflib.unified_diff(b["log"], c["log"], lineterm="", n=0)
            if line[:1] in "+-" and not line.startswith(("+++", "---"))]
    if diff:
        problems.append("startup/shutdown log differs:\n  " + "\n  ".join(diff[:40]))
    return problems


def step_upgrade(baseline, candidate, out) -> list[str]:
    cwd = pathlib.Path(tempfile.mkdtemp(dir=out, prefix="upgrade-"))
    args = ["--database", str(cwd / "data.duckdb"), "--rbac-store-uri", f"duckdb:{cwd / 'rbac.duckdb'}", "--enable-instrumentation"]
    user_password = "Gate-" + secrets.token_hex(8) + "!"
    server = Server(baseline, cwd, "baseline", args)
    try:
        s = server.session
        s.execute(sql="CREATE TABLE t AS SELECT range AS i FROM range(1000)")
        s.execute(sql=f"CREATE USER gate_user WITH PASSWORD '{user_password}'")
        s.execute(sql="CREATE ROLE gate_readers")
        s.execute(sql="GRANT SELECT ON TABLE t TO gate_readers")
        s.execute(sql="GRANT gate_readers TO gate_user")
        grants = s.rows(sql="SHOW GRANTS TO ROLE gate_readers")
    finally:
        server.stop()
    problems = []
    server = Server(candidate, cwd, "candidate", args)
    try:
        s = server.session
        rows = s.rows(sql="SELECT count(*) AS n, sum(i) AS total FROM t")
        if rows != [{"n": 1000, "total": "499500"}] and rows != [{"n": 1000, "total": 499500}]:
            problems.append(f"upgrade: rows {rows}")
        if s.rows(sql="SHOW GRANTS TO ROLE gate_readers") != grants:
            problems.append("upgrade: grants differ")
        token = server.token("gate_user", user_password)
        if not token:
            problems.append("upgrade: the baseline's user cannot sign in")
        elif Client(base_url=server.url, token=token).new_session().rows(sql="SELECT count(*) AS n FROM t") != [{"n": 1000}]:
            problems.append("upgrade: the baseline's user cannot read its granted table")
    finally:
        server.stop()
    for line in server.log_path.read_text().splitlines():
        if re.search(r"\b(warning|error)\b", line) and "no secret_key" not in line:
            problems.append(f"upgrade: candidate log: {line[:300]}")
    return problems


def run_suites(tests: pathlib.Path, build: pathlib.Path, out: pathlib.Path, label: str, files, workers: int) -> dict:
    xml = out / f"suites-{label}.xml"
    env = {**{k: v for k, v in os.environ.items() if not k.startswith(("HARDCHARGER_", "GIZMOSQL_"))},
           "HARDCHARGER_TEST_BINARY": str(binary(build, "hardcharger-server")),
           "HARDCHARGER_TEST_CLIENT_BINARY": str(binary(build, "hardcharger")),
           "HARDCHARGER_TEST_UNIT_BINARY": str(binary(build, "hardcharger-unit-tests")),
           "HARDCHARGER_TEST_RBAC_STORE": "duckdb"}
    with open(out / f"suites-{label}.log", "w") as log:
        subprocess.run([sys.executable, "-m", "pytest", "-n", str(workers), "-q", "-p", "no:cacheprovider",
                        "-m", "not services and not performance and not serial", f"--junitxml={xml}", *files],
                       cwd=tests, env=env, stdout=log, stderr=subprocess.STDOUT)
    outcomes = {}
    for case in ElementTree.parse(xml).getroot().iter("testcase"):
        name = f'{case.get("classname")}::{case.get("name")}'
        kinds = {child.tag for child in case}
        outcomes[name] = "failed" if kinds & {"failure", "error"} else "skipped" if "skipped" in kinds else "passed"
    return outcomes


def step_suites(baseline, candidate, out, tests: pathlib.Path, files, workers) -> list[str]:
    b = run_suites(tests, baseline, out, "baseline", files, workers)
    c = run_suites(tests, candidate, out, "candidate", files, workers)
    problems = []
    for label in ("baseline", "candidate"):
        # The web_ui tests fail, never skip, on a build without the UI: they would compare nothing.
        if "this build has no web UI" in (out / f"suites-{label}.log").read_text():
            problems.append(f"the {label} build embeds no web UI: build it with -DHARDCHARGER_WEB_UI=<its own ui tarball>")
    both = sorted(n for n in b if b[n] == "failed" and c.get(n) == "failed")
    regressions = sorted(n for n in b if b[n] == "passed" and c.get(n) != "passed")
    fixed = sorted(n for n in b if b[n] == "failed" and c.get(n) == "passed")
    for n in regressions:
        problems.append(f"suite regression: {n} (baseline passed, candidate {c.get(n, 'missing')})")
    report = {"baseline": {k: sum(v == k for v in b.values()) for k in ("passed", "failed", "skipped")},
              "candidate": {k: sum(v == k for v in c.values()) for k in ("passed", "failed", "skipped")},
              "pre_existing_failures": both, "regressions": regressions, "only_candidate_passes": fixed}
    (out / "suites.json").write_text(json.dumps(report, indent=1))
    print(f"suites: baseline {report['baseline']}, candidate {report['candidate']}")
    for n in both:
        print(f"  pre-existing (fails on both): {n}")
    for n in fixed:
        print(f"  fails on the baseline only: {n}")
    return problems


def step_timing(baseline, candidate, out, data: pathlib.Path, limit: float) -> list[str]:
    queries = {int(k): v for k, v in json.loads((data / "queries.json").read_text()).items()}
    servers = {}
    for label, build in (("baseline", baseline), ("candidate", candidate)):
        cwd = pathlib.Path(tempfile.mkdtemp(dir=out, prefix=f"timing-{label}-"))
        port = some_free_port()
        server = Server(build, cwd, label, ["--port", str(port), "--init-sql-commands", "SET threads = 4"], port=port)
        servers[label] = server
    medians = {"baseline": {}, "candidate": {}}
    try:
        for server in servers.values():
            s = server.session
            s.execute(sql="INSTALL ducklake; LOAD ducklake")
            s.execute(sql=f"ATTACH 'ducklake:{data / 'lake.ducklake'}' AS lake (READ_ONLY, DATA_PATH '{data / 'lake_files'}/')")
            s.execute(sql="USE lake.main")
        for q in sorted(queries):
            times = {"baseline": [], "candidate": []}
            for label in servers:
                servers[label].session.rows(sql=queries[q])  # warm-up
            for run in range(3):
                for label in (list(servers) if run % 2 == 0 else list(reversed(servers))):
                    began = time.perf_counter()
                    servers[label].session.rows(sql=queries[q])
                    times[label].append(time.perf_counter() - began)
            for label in times:
                medians[label][q] = statistics.median(times[label])
    finally:
        for server in servers.values():
            server.stop()
    total = {label: sum(m.values()) for label, m in medians.items()}
    ratio = total["candidate"] / total["baseline"]
    (out / "timing.json").write_text(json.dumps({"medians": medians, "total": total, "ratio": ratio}, indent=1))
    print(f"timing: baseline {total['baseline']:.3f} s, candidate {total['candidate']:.3f} s, ratio {ratio:.3f}")
    return [f"timing: candidate takes {ratio:.2f}x the baseline (limit {limit})"] if ratio > limit else []


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--baseline", type=pathlib.Path, required=True, help="the baseline's build dir")
    parser.add_argument("--candidate", type=pathlib.Path, required=True, help="the candidate's build dir")
    parser.add_argument("--tests", type=pathlib.Path, help="the pytest dir whose files run on both (default: the baseline tree's)")
    parser.add_argument("--suites", nargs="*", default=SUITES)
    parser.add_argument("--steps", nargs="*", default=["start", "upgrade", "suites"])
    parser.add_argument("--documented", type=pathlib.Path, default=HERE / "documented_new_settings.txt")
    parser.add_argument("--tpch", type=pathlib.Path, help="a harness TPC-H dir (queries.json, lake.ducklake, lake_files)")
    parser.add_argument("--timing-limit", type=float, default=1.10)
    parser.add_argument("--dbo", type=pathlib.Path, help="a prepare_dbo.sh dir (rendered/, data/sf1)")
    parser.add_argument("--dbo-threads", type=int, default=min(8, os.cpu_count() or 8))
    parser.add_argument("--dbo-rounds", type=int, default=3)
    parser.add_argument("--dbo-query-limit", type=float, default=1.10)
    parser.add_argument("--dbo-floor-ms", type=float, default=20.0)
    parser.add_argument("--dbo-total-limit", type=float, default=1.03)
    parser.add_argument("--dbo-load-limit", type=float, default=1.15)
    parser.add_argument("--workers", type=int, default=3)
    parser.add_argument("--out", type=pathlib.Path, default=pathlib.Path(tempfile.mkdtemp(prefix="hc-compat-")))
    a = parser.parse_args()
    a.baseline, a.candidate = a.baseline.resolve(), a.candidate.resolve()
    a.out.mkdir(parents=True, exist_ok=True)
    tests = (a.tests or a.baseline.parent / "tests").resolve()
    documented = {line.split("#")[0].strip() for line in a.documented.read_text().splitlines()} - {""}
    if ({"start", "upgrade"} & set(a.steps)) and not port_free(DEFAULT_PORT):
        sys.exit(f"port {DEFAULT_PORT} is taken (lsof -nP -iTCP:{DEFAULT_PORT} -sTCP:LISTEN): the gate starts servers with no port argument")
    problems = []
    if "start" in a.steps:
        problems += step_start(a.baseline, a.candidate, a.out, documented)
    if "upgrade" in a.steps:
        problems += step_upgrade(a.baseline, a.candidate, a.out)
    if "suites" in a.steps:
        problems += step_suites(a.baseline, a.candidate, a.out, tests, a.suites, a.workers)
    if "timing" in a.steps:
        if not a.tpch:
            sys.exit("--steps timing needs --tpch")
        # The lake is attached under the path it was written with (DuckLake compares DATA_PATH with
        # the catalog's as text): absolute, never resolved (/var is a link on macOS).
        problems += step_timing(a.baseline, a.candidate, a.out, a.tpch.absolute(), a.timing_limit)
    if "dbo" in a.steps:
        if not a.dbo:
            sys.exit("--steps dbo needs --dbo (server/tests/compat/prepare_dbo.sh <dir>)")
        sys.path.insert(0, str(HERE))
        from dbo_gate import step_dbo  # noqa: E402
        problems += step_dbo(Server, some_free_port, a.baseline, a.candidate, a.out, a.dbo.resolve(), threads=a.dbo_threads,
                             rounds=a.dbo_rounds, query_limit=a.dbo_query_limit, floor_ms=a.dbo_floor_ms,
                             total_limit=a.dbo_total_limit, load_limit=a.dbo_load_limit)
    print(f"reports: {a.out}")
    for p in problems:
        print("DIFFERENCE: " + p)
    print("gate: " + ("FAILED" if problems else "passed"))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
