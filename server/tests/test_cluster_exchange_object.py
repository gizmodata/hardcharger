"""The exchange through object storage (cluster_exchange_mode = object_store, exchange_object.hpp): three server
processes that never connect to each other for rows, a shared local directory (or MinIO, see
test_cluster_exchange_minio.py) as the store, hardcharger_cluster_exchange_run as the driver; node loss mid-stage,
cleanup, the location's guard, auto mode's fallback, and the settings."""

import threading
import time
import uuid
from pathlib import Path

import pytest

from conftest import TIMEOUT_SCALE, free_port

from test_cluster import alive_names, eventually, pki, start_node  # noqa: F401
from test_cluster_exchange_net import run

NODE_TIMEOUT = 2


def three_nodes(launcher, pki, location, modes=("object_store",) * 3, args=()):
    cluster_id = str(uuid.uuid4())
    ports = [free_port() for _ in range(3)]
    names = ["node-a", "node-b", "node-c"]
    nodes = [start_node(launcher=launcher, pki=pki, cluster_id=cluster_id, node_name=name, cluster_port=port,
                        peers=[f"https://127.0.0.1:{p}" for p in ports if p != port],
                        args=["--cluster-node-timeout-seconds", str(NODE_TIMEOUT),
                              "--cluster-exchange-mode", mode, "--cluster-exchange-location", str(location),
                              "--cluster-exchange-object-wait-seconds", "60",
                              "--init-sql-commands", "SET threads=2", *args])
             for name, port, mode in zip(names, ports, modes)]
    assert eventually(check=lambda: all(alive_names(node=n) == set(names) for n in nodes), timeout=30)
    return nodes


def leftovers(location: Path) -> list[str]:
    return sorted(str(p.relative_to(location)) for p in location.rglob("*") if p.is_file())


@pytest.fixture
def location(tmp_path):
    path = tmp_path / "exchange"
    path.mkdir()
    return path


@pytest.fixture
def cluster(launcher, pki, location):
    nodes = three_nodes(launcher=launcher, pki=pki, location=location)
    session = nodes[0].running.admin()
    yield nodes, session
    session.close()
    session.client.close()


def run_records(node) -> list[dict]:
    return [r for r in node.running.log_records() if r.get("message") == "exchange run"]


def test_rows_exchanged_through_object_storage_equal_one_node(cluster, location):
    nodes, session = cluster
    n = 2_000_000
    producer = f"SELECT i AS k, i % 1009 AS g, 'v' || i AS s FROM range({{task}}, {n}, {{tasks}}) t(i)"
    rows = run(session=session, producer=producer, keys="g",
               consumer="SELECT g, count(*) AS n, sum(k) AS total, sum(length(s)) AS chars FROM {exchange} GROUP BY g")
    expected = {r["g"]: r for r in session.rows(
        sql=f"SELECT i % 1009 AS g, count(*) AS n, sum(i) AS total, sum(length('v' || i)) AS chars "
            f"FROM range({n}) t(i) GROUP BY g")}
    owner = {}
    for r in rows:
        assert r["g"] not in owner, f"group {r['g']} arrived on {owner.get(r['g'])} and {r['node']}"
        owner[r["g"]] = r["node"]
        e = expected[r["g"]]
        assert (r["n"], int(r["total"]), int(r["chars"])) == (e["n"], int(e["total"]), int(e["chars"])), r
    assert set(owner) == set(expected)
    assert set(owner.values()) == {"node-a", "node-b", "node-c"}
    # No exchange connection at all, nothing left in the store, and the run says how it went.
    for node in nodes:
        assert not [r for r in node.running.log_records() if r.get("message") == "exchange connection up"]
    assert leftovers(location) == []
    record = run_records(nodes[0])[-1]
    assert record["mode"] == "object_store" and record["error"] == "" and record["retried"] == "", record
    assert int(record["objects_removed"]) >= 3 * 2 + 1, record  # an object and a marker per task, the manifest


def test_unusual_types_cross_object_storage_unchanged(cluster, location):
    """The objects are Arrow IPC: DuckDB-only types (HUGEINT, ENUM, UUID, INTERVAL, nested) must come back as
    themselves, with the same values."""
    nodes, session = cluster
    producer = (
        "SELECT i AS k, i % 97 AS g, IF(i % 11 = 0, NULL, i::HUGEINT * 17014118346046923173168730371588 - 5) AS h, "
        "i::DECIMAL(38, 10) + 12345678901234567890.0123456789::DECIMAL(38, 10) AS d, "
        "to_days((i % 400)::INTEGER) + to_microseconds(i) AS iv, md5(i::VARCHAR)::UUID AS u, "
        "IF(i % 13 = 0, NULL, encode('b' || i)) AS b, "
        "(CASE i % 3 WHEN 0 THEN 'red' WHEN 1 THEN 'green' ELSE 'blue' END)::ENUM('red', 'green', 'blue') AS e, "
        "to_timestamp(1767225600 + i) AS ts, [i, i + 1, NULL] AS l, "
        "IF(i % 17 = 0, NULL, {'a': i, 'b': 'x' || i, 'c': [i % 5, NULL]}) AS s, map(['p', 'q'], [i, i * 2]) AS m "
        "FROM range({task}, 30000, {tasks}) t(i)")
    columns = ["h", "d", "iv", "u", "b", "e", "ts", "l", "s", "m"]
    types = ", ".join(f"typeof({c}) AS {c}" for c in columns)
    summary = "g, count(*) AS n, sum(hash(k, h, d, iv, u, b, e, ts, l, s, m)::HUGEINT)::VARCHAR AS by_value"
    one = producer.replace("{task}", "0").replace("{tasks}", "1")
    expected_types = session.rows(sql=f"SELECT DISTINCT {types} FROM ({one})")
    for r in run(session=session, producer=producer, keys="g, u", consumer=f"SELECT DISTINCT {types} FROM {{exchange}}"):
        assert {c: r[c] for c in columns} == expected_types[0], r
    expected = {r["g"]: r for r in session.rows(sql=f"SELECT {summary} FROM ({one}) GROUP BY g")}
    arrived = {}
    for r in run(session=session, producer=producer, keys="g, u", consumer=f"SELECT {summary} FROM {{exchange}} GROUP BY g"):
        into = arrived.setdefault(r["g"], [0, 0])  # a group is spread over the consumers (keyed on g and u)
        into[0] += r["n"]
        into[1] += int(r["by_value"])
    assert set(arrived) == set(expected)
    for g, e in expected.items():
        assert arrived[g] == [e["n"], int(e["by_value"])], g
    assert leftovers(location) == []


def test_a_node_killed_mid_stage_has_its_tasks_run_again_and_the_result_is_exact(cluster, location):
    nodes, session = cluster
    n = 20_000_000
    # Slow enough per task (several seconds on a laptop) that node-c dies while it produces.
    producer = (f"SELECT i AS k, i % 1013 AS g FROM range({{task}}, {n}, {{tasks}}) t(i) "
                f"WHERE md5(md5(i::VARCHAR)) <> ''")
    consumer = "SELECT g, count(*) AS n, sum(k) AS total FROM {exchange} GROUP BY g"
    result = {}

    def go():
        try:
            result["rows"] = run(session=session, producer=producer, keys="g", consumer=consumer)
        except Exception as e:  # noqa: BLE001
            result["error"] = e

    worker = threading.Thread(target=go)
    began = time.monotonic()
    worker.start()
    # While the tasks produce (nothing committed yet), kill node-c.
    time.sleep(0.5)
    # node-c's own task is task 2 (tasks go to the nodes in name order): it must not have committed yet.
    assert not [p for p in location.rglob("t2/a0.commit")], "node-c's task finished before the kill: make it slower"
    nodes[2].running.process.kill()  # SIGKILL (TerminateProcess on Windows)
    worker.join(timeout=180 * TIMEOUT_SCALE)
    assert not worker.is_alive()
    assert "error" not in result, result.get("error")
    expected = {r["g"]: r for r in session.rows(
        sql=f"SELECT i % 1013 AS g, count(*) AS n, sum(i) AS total FROM range({n}) t(i) GROUP BY g")}
    got = {}
    for r in result["rows"]:
        assert r["g"] not in got, f"group {r['g']} twice"
        got[r["g"]] = r
        assert r["node"] in ("node-a", "node-b"), r  # node-c's consumer ran again elsewhere
    assert set(got) == set(expected)
    for g, e in expected.items():
        assert (got[g]["n"], int(got[g]["total"])) == (e["n"], int(e["total"])), g
    record = run_records(nodes[0])[-1]
    assert "node-c" in record["retried"], record
    assert leftovers(location) == []


def test_a_failing_producer_fails_the_statement_at_once_and_leaves_nothing(cluster, location):
    nodes, session = cluster
    began = time.monotonic()
    error = session.error(sql="SELECT * FROM hardcharger_cluster_exchange_run("
                              "'SELECT i AS k FROM range(1000) t(i) WHERE error(''planted failure'') IS NULL', 'k', "
                              "'SELECT count(*) AS n FROM {exchange}')")
    assert "planted failure" in error["detail"], error
    assert "the producing stage failed" in error["detail"] or "task " in error["detail"], error
    assert time.monotonic() - began < 30 * TIMEOUT_SCALE  # not the 60 s barrier
    assert leftovers(location) == []


def test_no_statement_reaches_the_exchange_location(cluster, location):
    nodes, session = cluster
    (location / "hcx-1-planted").mkdir()
    (location / "hcx-1-planted" / "rows.arrows").write_text("rows")
    for sql in (f"SELECT * FROM read_text('{location}/hcx-1-planted/rows.arrows')",
                f"SELECT * FROM glob('{location}/**')",
                f"COPY (SELECT 1) TO '{location}/planted.csv'"):
        error = session.error(sql=sql)
        assert "internal to the cluster" in error["detail"], (sql, error)
    assert not (location / "planted.csv").exists()


def test_a_node_without_an_inbound_exchange_port_works_in_object_store_mode(launcher, pki, location):
    """node-c runs object_store: it opens no exchange port, so no node can push rows to it. node-a (auto) sees that
    and exchanges through object storage; direct mode on node-b can't use node-c at all."""
    nodes = three_nodes(launcher=launcher, pki=pki, location=location, modes=("auto", "direct", "object_store"))
    endpoints = {r["node"]: r["endpoint"] for r in nodes[2].running.admin().rows(
        sql="SELECT node, endpoint FROM hardcharger_cluster_exchange_endpoint()")}
    assert endpoints == {"node-c": ""}
    producer = "SELECT i AS k, i % 101 AS g FROM range({task}, 300000, {tasks}) t(i)"
    consumer = "SELECT g, count(*) AS n FROM {exchange} GROUP BY g"
    a = nodes[0].running.admin()
    rows = run(session=a, producer=producer, keys="g", consumer=consumer)
    assert sum(r["n"] for r in rows) == 300000 and len(rows) == 101
    assert {r["node"] for r in rows} == {"node-a", "node-b", "node-c"}
    assert run_records(nodes[0])[-1]["mode"] == "object_store"
    error = nodes[1].running.admin().error(
        sql="SELECT * FROM hardcharger_cluster_exchange_run('SELECT 1 AS k', 'k', 'SELECT count(*) FROM {exchange}')")
    assert "node node-c did not say where its exchange connections are" in error["detail"], error
    assert leftovers(location) == []


def test_auto_mode_exchanges_directly_when_every_node_is_reachable(launcher, pki, location):
    nodes = three_nodes(launcher=launcher, pki=pki, location=location, modes=("auto",) * 3)
    rows = run(session=nodes[0].running.admin(), producer="SELECT i AS k FROM range(30000) t(i)", keys="k",
               consumer="SELECT count(*) AS n FROM {exchange}")
    assert sum(r["n"] for r in rows) == 3 * 30000
    records = [r for r in run_records(nodes[0])]
    assert records and "mode" not in records[-1], records[-1]  # the direct path's record
    assert any(r.get("message") == "exchange connection up" for r in nodes[0].running.log_records())


def test_exchange_mode_settings_are_reported_and_checked(launcher, tmp_path):
    location = tmp_path / "x"
    server = launcher.start(args=["--cluster-exchange-mode", "object_store", "--cluster-exchange-location", str(location),
                                  "--cluster-exchange-object-wait-seconds", "17",
                                  "--cluster-exchange-object-retention-hours", "5"])
    admin = server.admin()
    rows = {r["name"]: r for r in admin.rows(
        sql="SELECT name, value, default_value, scope, settable, cli_flag, env_var FROM hardcharger_settings() "
            "WHERE name LIKE 'hardcharger.cluster_exchange_%'")}
    assert rows["hardcharger.cluster_exchange_mode"]["value"] == "object_store"
    assert rows["hardcharger.cluster_exchange_mode"]["default_value"] == "direct"
    assert rows["hardcharger.cluster_exchange_mode"]["env_var"] == "HARDCHARGER_CLUSTER_EXCHANGE_MODE"
    assert rows["hardcharger.cluster_exchange_location"]["value"] == str(location)
    assert rows["hardcharger.cluster_exchange_object_wait_seconds"]["value"] == "17"
    assert rows["hardcharger.cluster_exchange_object_wait_seconds"]["default_value"] == "300"
    assert rows["hardcharger.cluster_exchange_object_retention_hours"]["value"] == "5"
    assert rows["hardcharger.cluster_exchange_object_retention_hours"]["default_value"] == "24"
    for r in rows.values():
        assert r["scope"] == "STARTUP" and r["settable"] is False, r
    assert "fixed at server startup" in admin.error(sql="SET GLOBAL hardcharger.cluster_exchange_mode = 'direct'")["detail"]
    user = server.as_role(role="readonly")
    assert not [r for r in user.rows(sql="SELECT name FROM hardcharger_settings()")
                if r["name"].startswith("hardcharger.cluster_exchange_mode")]


@pytest.mark.parametrize("args, message", [
    (["--cluster-exchange-mode", "s3"], "cluster_exchange_mode must be direct, object_store or auto"),
    (["--cluster-exchange-mode", "object_store"], "cluster_exchange_mode object_store needs cluster_exchange_location"),
    (["--cluster-exchange-location", "s3://key:secret@bucket/x"], "must not carry credentials"),
    (["--cluster-exchange-object-wait-seconds", "0"], "cluster_exchange_object_wait_seconds must be from 1 to 86400"),
    (["--cluster-exchange-object-retention-hours", "9000"], "cluster_exchange_object_retention_hours must be from 1 to 8760"),
])
def test_invalid_exchange_mode_settings_stop_the_server(launcher, args, message):
    cluster = ["--cluster-id", str(uuid.uuid4()), "--cluster-port", str(free_port()), "--cluster-insecure-peers"]
    running = launcher.start(args=[*cluster, *args], expect_up=False)
    assert running.process.wait(timeout=20) != 0
    assert message in running.log(), running.log()
