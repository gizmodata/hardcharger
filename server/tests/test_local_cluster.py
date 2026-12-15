"""A cluster on one machine: hardcharger-server --local-cluster N (src/local_cluster.hpp).

The server becomes node-1 and runs N-1 workers of its own executable on 127.0.0.1, with a
throwaway cluster CA; hardcharger_local_cluster_sample() writes a TPC-H DuckLake every node
attaches read-only. Workers stop with the server, also when it is killed."""
from __future__ import annotations

import os
import signal
import stat
import sys
import time

import httpx
import pytest

from conftest import TIMEOUT_SCALE, free_port
from test_cluster import alive_names, eventually, pki, two_nodes  # noqa: F401 (pki: a fixture)


def start_local(launcher, tmp_path, nodes: int = 3, args: tuple = (), env: dict | None = None):
    directory = tmp_path / "local-cluster"
    running = launcher.start(args=["--local-cluster", str(nodes), "--local-cluster-directory", str(directory),
                                   "--init-sql-commands", "SET threads = 2", *args],
                             env=env, startup_seconds=60)
    return running, directory


def alive(session) -> set[str]:
    return {r["node_name"] for r in session.rows(sql="SELECT node_name FROM hardcharger_cluster_members() WHERE alive")}


def local_nodes(session) -> dict[str, dict]:
    return {r["node_name"]: r for r in session.rows(sql="SELECT * FROM hardcharger_local_cluster()")}


def process_alive(pid: int) -> bool:
    if sys.platform == "win32":
        import subprocess
        out = subprocess.run(args=["tasklist", "/FI", f"PID eq {pid}", "/NH"], capture_output=True, text=True).stdout
        return str(pid) in out
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    # A zombie (exited, not yet reaped by its parent) is gone for our purposes.
    try:
        with open(f"/proc/{pid}/stat") as f:
            return f.read().split(")")[-1].split()[0] != "Z"
    except OSError:
        import subprocess
        state = subprocess.run(args=["ps", "-o", "stat=", "-p", str(pid)], capture_output=True, text=True).stdout.strip()
        return bool(state) and not state.startswith("Z")


@pytest.mark.parametrize(argnames="mode", argvalues=["direct", "auto", "object_store"])
def test_local_cluster_plans_every_listener_before_starting_nodes(launcher, tmp_path, mode):
    # An exchange binding port zero could take a sibling's client port.
    # Check the plan even when the kernel would have picked distinct ports.
    fixed = free_port() if mode == "auto" else 0
    args = ()
    if mode != "direct":
        args = ("--cluster-exchange-mode", mode, "--cluster-exchange-location", str(object=tmp_path / "exchange"))
    if fixed:
        args += ("--cluster-exchange-port", str(object=fixed))
    running, _ = start_local(launcher=launcher, tmp_path=tmp_path, nodes=3, args=args)
    admin = running.admin()
    assert eventually(check=lambda: len(alive(session=admin)) == 3, timeout=30)
    nodes = local_nodes(session=admin)
    exchanges = admin.rows(sql="""
        SELECT node_name, planned, endpoint FROM hardcharger_cluster_query($q$
            SELECT CAST(s.value AS BIGINT) AS planned, e.endpoint
            FROM hardcharger_settings() s CROSS JOIN hardcharger_cluster_exchange_endpoint() e
            WHERE s.name = 'hardcharger.cluster_exchange_port'
        $q$)
    """)
    assert {row["node_name"] for row in exchanges} == set(nodes) == {"node-1", "node-2", "node-3"}
    ports = [running.port]
    for row in exchanges:
        name = row["node_name"]
        port = row["planned"]
        ports.append(nodes[name]["cluster_port"])
        if name != "node-1":
            ports.append(nodes[name]["client_port"])
        if mode == "object_store":
            assert port == 0 and row["endpoint"] == "", row
            continue
        assert port > 0 and row["endpoint"] == f"127.0.0.1:{port}", row
        ports.append(port)
        if name == "node-1" and fixed:
            assert port == fixed
    assert len(set(ports)) == len(ports) == (6 if mode == "object_store" else 9), ports


def test_the_nodes_join_on_loopback_with_a_share_of_the_machine_each(launcher, tmp_path):
    running, directory = start_local(launcher, tmp_path, nodes=3)
    admin = running.admin()
    assert eventually(check=lambda: alive(admin) == {"node-1", "node-2", "node-3"}, timeout=30), \
        admin.rows(sql="SELECT * FROM hardcharger_cluster_members()")
    members = {r["node_name"]: r for r in admin.rows(sql="SELECT * FROM hardcharger_cluster_members()")}
    assert members["node-1"]["role"] == "both" and members["node-2"]["role"] == "worker"
    assert all(m["url"].startswith("https://127.0.0.1:") for m in members.values()), members
    nodes = local_nodes(admin)
    assert set(nodes) == {"node-1", "node-2", "node-3"}
    assert nodes["node-1"]["role"] == "coordinator" and nodes["node-1"]["pid"] == running.process.pid
    for name in ("node-2", "node-3"):
        assert nodes[name]["role"] == "worker" and nodes[name]["state"] == "running" and nodes[name]["pid"] > 0
        assert nodes[name]["restarts"] == 0 and nodes[name]["client_port"] > 0
    # Every node has the same share of threads and memory (the coordinator's init SQL ran after its share).
    shares = admin.rows(sql="SELECT node_name, threads, memory FROM hardcharger_cluster_query("
                            "'SELECT current_setting(''threads'') AS threads, current_setting(''memory_limit'') AS memory')")
    worker_threads = {r["threads"] for r in shares if r["node_name"] != "node-1"}
    assert len(worker_threads) == 1 and next(iter(worker_threads)) >= 1, shares
    assert all(r["memory"] for r in shares), shares
    settings = {r["name"]: r for r in admin.rows(sql="SELECT name, value FROM hardcharger_settings() "
                                                     "WHERE name LIKE 'hardcharger.local_cluster%'")}
    assert settings["hardcharger.local_cluster"]["value"] == "3"
    assert settings["hardcharger.local_cluster_directory"]["value"] == str(directory)
    # Every listener of every node is on loopback: the workers' client ports answer there only.
    for name in ("node-2", "node-3"):
        assert httpx.get(url=f"http://127.0.0.1:{nodes[name]['client_port']}/chargewire", timeout=5).status_code == 200
    # The certificates: keys private, the CA's key gone, and no statement on any node reads them.
    pki = directory / "pki"
    keys = sorted(p.name for p in pki.glob("*.key"))
    assert keys == ["node-1.key", "node-2.key", "node-3.key"], keys
    if hasattr(os, "getuid"):
        assert all(stat.S_IMODE(p.stat().st_mode) == 0o600 for p in pki.glob("*.key"))
        assert stat.S_IMODE(directory.stat().st_mode) == 0o700
    answers = admin.rows(sql="SELECT node_name, node_error FROM hardcharger_cluster_query("
                             f"'SELECT length(content) AS n FROM read_text(''{(pki / 'node-2.key').as_posix()}'')')")
    assert len(answers) == 3 and all("blocked access" in (r["node_error"] or "") for r in answers), answers
    # No secret in any file the local cluster wrote (worker logs included).
    for path in directory.rglob("*"):
        # (Not the lock file, which the server holds locked: Windows refuses to read it.)
        if path.is_file() and path.suffix != ".key" and path.name != "local-cluster.lock":
            text = path.read_bytes()
            assert running.secret_key.encode() not in text, path
            assert running.password.encode() not in text, path
    assert running.secret_key not in running.log() and running.password not in running.log()


def engine_bytes(text: str) -> float:
    """DuckDB's current_setting('memory_limit') ('5.6 GiB') in bytes."""
    number, unit = text.split()
    return float(number) * {"KiB": 1 << 10, "MiB": 1 << 20, "GiB": 1 << 30, "TiB": 1 << 40, "bytes": 1}[unit]


def members_by_name(session) -> dict[str, dict]:
    return {r["node_name"]: r for r in session.rows(sql="SELECT * FROM hardcharger_cluster_members()")}


def engines(session) -> dict[str, tuple[int, float]]:
    rows = session.rows(sql="SELECT node_name, threads, memory FROM hardcharger_cluster_query("
                            "'SELECT current_setting(''threads'') AS threads, current_setting(''memory_limit'') AS memory')")
    return {r["node_name"]: (int(r["threads"]), engine_bytes(r["memory"])) for r in rows}


def test_membership_shows_each_nodes_share_not_the_machines(launcher, tmp_path):
    running, _ = start_local(launcher, tmp_path, nodes=3)
    admin = running.admin()
    assert eventually(check=lambda: len(alive(admin)) == 3, timeout=30)
    actual = engines(admin)
    # The coordinator's own init SQL (SET threads = 2) ran after its share; the workers run the share.
    assert actual["node-1"][0] == 2 and actual["node-2"][0] == actual["node-3"][0] < os.cpu_count(), actual
    members = members_by_name(admin)
    for name, (threads, memory) in actual.items():
        assert members[name]["threads"] == threads, (name, members[name], actual)
        # DuckDB prints the limit cut (not rounded) to a tenth of its unit: 3.89 GiB prints as 3.8 GiB.
        assert -1 <= members[name]["memory_limit_bytes"] - memory < 0.1 * (1 << 30), (name, members[name], actual)
    # A later SET GLOBAL shows at the next heartbeat.
    admin.execute(sql="SET GLOBAL threads = 1")
    assert eventually(check=lambda: members_by_name(admin)["node-1"]["threads"] == 1, timeout=15)


def test_a_node_given_fewer_threads_and_less_memory_reports_them(launcher, pki):
    _, a, b = two_nodes(launcher=launcher, pki=pki, args_a=["--init-sql-commands", "SET GLOBAL threads = 4",
                                                          "--memory-limit", "2GB"])
    assert eventually(check=lambda: alive_names(b) == {"node-a", "node-b"})
    for view in (a, b):
        me = view.member("node-a")
        assert me["threads"] == 4, me
        # 2 GB less the node's part for rows between nodes (cluster_memory.hpp).
        assert 0.5e9 < me["memory_limit_bytes"] <= 2e9, me


def test_a_query_over_the_sample_lake_runs_across_the_nodes_with_one_nodes_answer(launcher, tmp_path):
    running, directory = start_local(launcher, tmp_path, nodes=3)
    admin = running.admin()
    assert eventually(check=lambda: len(alive(admin)) == 3, timeout=30)
    tables = {r["table_name"]: r for r in admin.rows(sql="SELECT * FROM hardcharger_local_cluster_sample('0.01')")}
    assert tables["lineitem"]["rows"] == 60175 and tables["lineitem"]["files"] == 2, tables
    assert tables["lineitem"]["catalog"] == "tpch_sf0_01"
    assert (directory / "samples" / "tpch_sf0_01" / "DONE").exists()
    # Attached, read-only, on every node.
    attached = admin.rows(sql="SELECT node_name, readonly FROM hardcharger_cluster_query("
                              "'SELECT readonly FROM duckdb_databases() WHERE database_name = ''tpch_sf0_01''')")
    assert sorted((r["node_name"], r["readonly"]) for r in attached) == [
        ("node-1", True), ("node-2", True), ("node-3", True)], attached
    # Again: nothing to write, the same answer.
    assert len(admin.rows(sql="SELECT * FROM hardcharger_local_cluster_sample('0.01')")) == 8
    queries = [
        "SELECT l_returnflag, l_linestatus, sum(l_quantity) AS q, sum(l_extendedprice * (1 - l_discount)) AS revenue, "
        "count(*) AS n FROM tpch_sf0_01.lineitem GROUP BY l_returnflag, l_linestatus ORDER BY l_returnflag, l_linestatus",
        "SELECT o_orderpriority, count(*) AS n FROM tpch_sf0_01.orders JOIN tpch_sf0_01.lineitem ON l_orderkey = o_orderkey "
        "WHERE l_commitdate < l_receiptdate GROUP BY o_orderpriority ORDER BY o_orderpriority",
    ]
    for sql in queries:
        admin.execute(sql="SET hardcharger.distribution = 'off'")
        one_node = admin.rows(sql=sql)
        admin.execute(sql="SET hardcharger.distribution = 'force'")
        across = admin.rows(sql=sql)
        assert one_node and across == one_node, sql
    plan = {r["property"] if "property" in r else list(r.values())[0]: list(r.values())[1]
            for r in admin.rows(sql="EXPLAIN DISTRIBUTED SELECT sum(l_quantity) FROM tpch_sf0_01.lineitem")}
    # (A lake answers count(*) alone from its metadata: a sum reads the rows, on every node.)
    assert "node-2" in str(plan), plan
    # A restarted server attaches it again at its start (init SQL), and so does each worker.
    running.stop()
    again, _ = start_local(launcher, tmp_path, nodes=3)
    admin = again.admin()
    assert eventually(check=lambda: len(alive(admin)) == 3, timeout=30)
    attached = admin.rows(sql="SELECT node_name, n FROM hardcharger_cluster_query("
                              "'SELECT count(*) AS n FROM tpch_sf0_01.region')")
    assert sorted((r["node_name"], r["n"]) for r in attached) == [("node-1", 5), ("node-2", 5), ("node-3", 5)], attached


def node_timings(session, node: str, statement_ids: list[str]) -> dict[str, tuple]:
    """What the web UI's query timeline reads for one node (ui/src/components/QueryTimeline.tsx):
    where that node keeps its instrumentation, then its own record of each statement it ran."""
    def on_node(sql: str) -> list[dict]:
        return session.rows(sql="SELECT * FROM hardcharger_cluster_fragments(?, ?)", parameters=[sql, node])
    where = on_node(sql="SELECT HARDCHARGER_INSTRUMENTATION_ENABLED() AS enabled, "
                        "HARDCHARGER_INSTRUMENTATION_CATALOG() AS catalog, HARDCHARGER_INSTRUMENTATION_SCHEMA() AS schema")
    assert where[0]["enabled"] and where[0]["catalog"] and where[0]["schema"], (node, where)
    ids = ", ".join(f"'{i}'" for i in statement_ids)
    rows = on_node(sql=f'SELECT statement_id, execution_start_time AS started, '
                       f'COALESCE(cursor_close_time, fetch_end_time, execution_end_time) AS ended '
                       f'FROM "{where[0]["catalog"]}"."{where[0]["schema"]}".execution_details '
                       f"WHERE statement_id IN ({ids}) AND hardcharger_cluster_node() = '{node}' "
                       f"AND json_extract_string(query_tag, '$.internal') = 'true'")
    return {r["statement_id"]: (r["started"], r["ended"]) for r in rows}


def test_with_instrumentation_every_node_records_its_part_for_the_timeline(launcher, tmp_path):
    """--enable-instrumentation reaches the workers: the query timeline has every node's
    timings, as on a cluster whose nodes are configured alike (docs/distributed.md, Monitoring)."""
    running, directory = start_local(launcher, tmp_path, nodes=3, args=("--enable-instrumentation",))
    admin = running.admin()
    assert eventually(check=lambda: len(alive(admin)) == 3, timeout=30)
    admin.rows(sql="SELECT * FROM hardcharger_local_cluster_sample('0.01')")
    admin.execute(sql="SET hardcharger.distribution = 'force'")
    document = admin.execute(sql="SELECT l_returnflag, sum(l_quantity) AS q FROM tpch_sf0_01.lineitem "
                                 "GROUP BY l_returnflag ORDER BY l_returnflag")
    by_node: dict[str, list[str]] = {}
    for fragment in document["distribution"]["fragments"]:
        ids = [fragment.get(k) for k in ("statement_id", "producer_statement_id") if fragment.get(k)]
        by_node.setdefault(fragment.get("retried_on") or fragment["node"], []).extend(ids)
    assert set(by_node) == {"node-1", "node-2", "node-3"} and all(by_node.values()), document["distribution"]
    for node, ids in by_node.items():
        # (The instrumentation writer records a statement shortly after it ends.)
        assert eventually(check=lambda: set(node_timings(session=admin, node=node, statement_ids=ids)) == set(ids),
                          timeout=30), (node, ids, node_timings(session=admin, node=node, statement_ids=ids))
        timings = node_timings(session=admin, node=node, statement_ids=ids)
        assert all(started is not None and ended is not None and ended >= started
                   for started, ended in timings.values()), (node, timings)
    # Each worker keeps its own file, in its own directory.
    for name in ("node-2", "node-3"):
        assert (directory / name / "hardcharger_instrumentation.db").is_file(), name
    admin.execute(sql="SET hardcharger.distribution = 'auto'")
    settings = admin.rows(sql="SELECT node_name, value FROM hardcharger_cluster_query("
                              "'SELECT value FROM hardcharger_settings() "
                              "WHERE name = ''hardcharger.enable_instrumentation''')")
    assert sorted((r["node_name"], r["value"]) for r in settings) == [
        ("node-1", "true"), ("node-2", "true"), ("node-3", "true")], settings
    # The workers' instrumentation files hold no secret. Read once every node has stopped:
    # a running server keeps its database open, and Windows refuses other readers of it.
    workers = [r["pid"] for r in local_nodes(admin).values() if r["role"] == "worker"]
    running.stop()
    deadline = time.monotonic() + 15 * TIMEOUT_SCALE
    while time.monotonic() < deadline and any(process_alive(pid) for pid in workers):
        time.sleep(0.1)
    assert not any(process_alive(pid) for pid in workers), "a worker outlived the server that started it"
    for path in directory.rglob("hardcharger_instrumentation.db*"):
        # Windows may hold a file a moment past its process's exit (an antivirus scan of a file
        # just closed): read it once it lets go.
        assert eventually(check=lambda: readable(path=path), timeout=10), path
        text = path.read_bytes()
        assert running.secret_key.encode() not in text and running.password.encode() not in text, path


def readable(*, path) -> bool:
    try:
        path.read_bytes()
        return True
    except PermissionError:
        return False


def test_without_instrumentation_the_workers_record_none_either(launcher, tmp_path):
    running, directory = start_local(launcher, tmp_path, nodes=2)
    admin = running.admin()
    assert eventually(check=lambda: len(alive(admin)) == 2, timeout=30)
    enabled = admin.rows(sql="SELECT node_name, enabled FROM hardcharger_cluster_query("
                             "'SELECT HARDCHARGER_INSTRUMENTATION_ENABLED() AS enabled')")
    assert sorted((r["node_name"], r["enabled"]) for r in enabled) == [("node-1", False), ("node-2", False)], enabled
    assert not list(directory.rglob("hardcharger_instrumentation.db*"))


@pytest.mark.parametrize("how", ["stop", "kill"])
def test_a_worker_drops_out_and_comes_back(launcher, tmp_path, how):
    running, _ = start_local(launcher, tmp_path, nodes=3)
    admin = running.admin()
    assert eventually(check=lambda: len(alive(admin)) == 3, timeout=30)
    admin.rows(sql="SELECT * FROM hardcharger_local_cluster_sample('0.01')")
    before = local_nodes(admin)["node-3"]
    stopped = admin.rows(sql=f"SELECT * FROM hardcharger_local_cluster_stop('node-3', '{how}')")
    assert stopped[0]["state"] == "stopped" and stopped[0]["pid"] is None, stopped
    assert not process_alive(before["pid"])
    if how == "kill":
        assert sys.platform == "win32" or stopped[0]["exit_code"] == 128 + signal.SIGKILL, stopped  # no SIGKILL on Windows
    # The others see it go, and statements run on the nodes that are left.
    assert eventually(check=lambda: alive(admin) == {"node-1", "node-2"}, timeout=60), \
        admin.rows(sql="SELECT * FROM hardcharger_cluster_members()")
    sql = "SELECT l_returnflag, count(*) AS n FROM tpch_sf0_01.lineitem GROUP BY 1 ORDER BY 1"
    admin.execute(sql="SET hardcharger.distribution = 'off'")
    one_node = admin.rows(sql=sql)
    admin.execute(sql="SET hardcharger.distribution = 'auto'")
    assert admin.rows(sql=sql) == one_node
    # Only workers can be stopped, and an unknown name is refused.
    with pytest.raises(Exception, match="it is this server"):
        admin.rows(sql="SELECT * FROM hardcharger_local_cluster_stop('node-1')")
    with pytest.raises(Exception, match="no worker 'node-9'"):
        admin.rows(sql="SELECT * FROM hardcharger_local_cluster_start('node-9')")
    started = admin.rows(sql="SELECT * FROM hardcharger_local_cluster_start('node-3')")
    assert started[0]["state"] == "running" and started[0]["restarts"] == 1 and started[0]["pid"] != before["pid"]
    assert eventually(check=lambda: len(alive(admin)) == 3, timeout=30)
    rows = admin.rows(sql="SELECT node_name, n FROM hardcharger_cluster_query('SELECT count(*) AS n FROM tpch_sf0_01.nation')")
    assert sorted((r["node_name"], r["n"]) for r in rows) == [("node-1", 25), ("node-2", 25), ("node-3", 25)], rows


def test_killing_the_server_stops_every_worker(launcher, tmp_path):
    running, _ = start_local(launcher, tmp_path, nodes=3)
    admin = running.admin()
    assert eventually(check=lambda: len(alive(admin)) == 3, timeout=30)
    workers = [r for r in local_nodes(admin).values() if r["role"] == "worker"]
    assert len(workers) == 2 and all(process_alive(w["pid"]) for w in workers)
    running.process.kill()  # SIGKILL: no chance to stop them itself
    running.process.wait(timeout=10)
    deadline = time.monotonic() + 15 * TIMEOUT_SCALE
    while time.monotonic() < deadline and any(process_alive(w["pid"]) for w in workers):
        time.sleep(0.1)
    assert not any(process_alive(w["pid"]) for w in workers), "a worker outlived the server that started it"
    for w in workers:
        with pytest.raises(httpx.HTTPError):
            httpx.get(url=f"http://127.0.0.1:{w['client_port']}/chargewire", timeout=1)


def test_a_server_that_stops_stops_its_workers(launcher, tmp_path):
    running, _ = start_local(launcher, tmp_path, nodes=2)
    admin = running.admin()
    assert eventually(check=lambda: len(alive(admin)) == 2, timeout=30)
    worker = local_nodes(admin)["node-2"]
    running.stop()
    assert running.process.returncode == 0, running.log()
    assert not process_alive(worker["pid"])


@pytest.mark.parametrize("args, env, message", [
    (["--local-cluster", "1"], {}, "local_cluster must be 0 (off) or a number of nodes from 2 to 8"),
    (["--local-cluster", "9"], {}, "local_cluster must be 0 (off) or a number of nodes from 2 to 8"),
    (["--local-cluster", "2", "--cluster-id", "5f4a3a1e-7f0e-4c9f-9a7e-2f0c7a5a1d11", "--cluster-port", "31338",
      "--cluster-insecure-peers"], {}, "it can't also join a cluster"),
    (["--local-cluster", "2"], {"HARDCHARGER_RBAC_STORE_URI": "duckdb:{tmp}/rbac.duckdb"},
     "can't share a DuckDB-file access-control store"),
])
def test_the_options_are_checked(launcher, tmp_path, args, env, message):
    env = {k: v.replace("{tmp}", str(tmp_path)) for k, v in env.items()}
    running = launcher.start(args=[*args, "--local-cluster-directory", str(tmp_path / "lc")], env=env, expect_up=False)
    assert running.process.wait(timeout=30 * TIMEOUT_SCALE) == 2
    assert message in running.log(), running.log()


def test_one_directory_serves_one_server(launcher, tmp_path):
    first, directory = start_local(launcher, tmp_path, nodes=2)
    second = launcher.start(args=["--local-cluster", "2", "--local-cluster-directory", str(directory)], expect_up=False)
    assert second.process.wait(timeout=30 * TIMEOUT_SCALE) == 2
    assert "another server uses" in second.log(), second.log()
    assert first.process.poll() is None


def test_without_the_option_nothing_changes(launcher):
    running = launcher.start()
    admin = running.admin()
    assert admin.rows(sql="SELECT value FROM hardcharger_settings() WHERE name = 'hardcharger.local_cluster'") == [{"value": "0"}]
    with pytest.raises(Exception, match="runs no local cluster"):
        admin.rows(sql="SELECT * FROM hardcharger_local_cluster()")
    assert "local cluster: started a worker" not in running.log() and "nodes on this machine" not in running.log()


def test_only_an_unrestricted_administrator_sees_or_acts(launcher, tmp_path):
    running, _ = start_local(launcher, tmp_path, nodes=2)
    user = running.as_role(role="analyst")
    for sql in ("SELECT * FROM hardcharger_local_cluster()", "SELECT * FROM hardcharger_local_cluster_stop('node-2')",
                "SELECT * FROM hardcharger_local_cluster_sample('0.01')"):
        with pytest.raises(Exception):
            user.rows(sql=sql)
    admin = running.admin()
    assert local_nodes(admin)["node-2"]["state"] == "running"
