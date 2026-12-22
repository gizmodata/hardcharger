"""The push-based exchange over the real node-to-node transport (exchange_net.hpp): three server processes
with node certificates (mutual TLS), hardcharger_cluster_exchange_run as the driver, node loss, freezing,
long computations, cancellation, and the access gate of the exchange's entry points."""

import os
import signal
import ssl
import sys
import time
import uuid

import httpx
import pytest

from conftest import STOP_SIGNAL, TIMEOUT_SCALE, free_port
from chargewire_client import mint_server_token

from test_cluster import alive_names, eventually, pki, start_node  # noqa: F401

NODE_TIMEOUT = 2  # cluster_node_timeout_seconds for these clusters
# A producer that sends a row now and then and runs for minutes on any machine: a statement that ends
# within seconds ended because the run stopped its parts, never because they happened to finish (the
# 3e9-row producer took a few seconds on a laptop and over 30 on a 3-CPU macOS runner, so a run that
# waited for its healthy producers passed here and hung there).
LONG_PRODUCER = "SELECT i AS k FROM range(3000000000000) t(i) WHERE hash(i) % 1000000007 = 0"
REFUSAL = "is internal to the cluster's exchange: only a stage session the server opened"


def three_nodes(launcher, pki, args=(), node_timeout: int = NODE_TIMEOUT):
    cluster_id = str(uuid.uuid4())
    ports = [free_port() for _ in range(3)]
    names = ["node-a", "node-b", "node-c"]
    nodes = [start_node(launcher=launcher, pki=pki, cluster_id=cluster_id, node_name=name, cluster_port=port,
                        peers=[f"https://127.0.0.1:{p}" for p in ports if p != port],
                        args=["--cluster-node-timeout-seconds", str(node_timeout),
                              "--init-sql-commands", "SET threads=2", *args])
             for name, port in zip(names, ports)]
    assert eventually(check=lambda: all(alive_names(node=n) == set(names) for n in nodes), timeout=30)
    return nodes


def run(session, producer: str, keys: str, consumer: str) -> list[dict]:
    q = lambda s: "'" + s.replace("'", "''") + "'"  # noqa: E731
    return session.rows(sql=f"SELECT * FROM hardcharger_cluster_exchange_run({q(producer)}, {q(keys)}, {q(consumer)})")


def submit(session, producer: str, keys: str, consumer: str) -> str:
    q = lambda s: "'" + s.replace("'", "''") + "'"  # noqa: E731
    response = session.submit(sql=f"SELECT * FROM hardcharger_cluster_exchange_run({q(producer)}, {q(keys)}, {q(consumer)})",
                              headers={"Prefer": "respond-async"})
    assert response.status_code in (200, 201, 202), response.text
    return response.json()["statement_id"]


def lost_records(node, name: str) -> list[dict]:
    return [r for r in node.running.log_records()
            if r.get("message") == "exchange: a node was lost" and r.get("node") == name]


@pytest.fixture
def cluster(launcher, pki):
    nodes = three_nodes(launcher=launcher, pki=pki)
    session = nodes[0].running.admin()
    yield nodes, session
    if nodes[0].running.process.poll() is None:  # a test may have stopped node-a
        session.close()
    session.client.close()


def test_rows_exchanged_over_the_network_equal_one_node(cluster):
    nodes, session = cluster
    n = 2_000_000
    producer = f"SELECT i AS k, i % 1009 AS g, 'v' || i AS s FROM range({n}) t(i)"
    rows = run(session=session, producer=producer, keys="g",
               consumer="SELECT g, count(*) AS n, sum(k) AS total, sum(length(s)) AS chars FROM {exchange} GROUP BY g")
    # Every node produced the whole range: each group arrives 3 times, all of it on the one node that owns it.
    expected = {r["g"]: r for r in session.rows(
        sql=f"SELECT i % 1009 AS g, count(*) AS n, sum(i) AS total, sum(length('v' || i)) AS chars "
            f"FROM range({n}) t(i) GROUP BY g")}
    owner = {}
    for r in rows:
        assert r["g"] not in owner, f"group {r['g']} arrived on {owner.get(r['g'])} and {r['node']}"
        owner[r["g"]] = r["node"]
        e = expected[r["g"]]
        assert (r["n"], int(r["total"]), int(r["chars"])) == (3 * e["n"], 3 * int(e["total"]), 3 * int(e["chars"])), r
    assert set(owner) == set(expected)
    assert set(owner.values()) == {"node-a", "node-b", "node-c"}
    # Over mutual TLS, one connection per ordered pair, and nothing was refused or lost.
    for node in nodes:
        ups = [r for r in node.running.log_records() if r.get("message") == "exchange connection up"]
        assert {(r["node"], r["direction"]) for r in ups} >= {(p, d) for p in {"node-a", "node-b", "node-c"} - {node.node_name}
                                                               for d in ("in", "out")}, ups
        assert not [r for r in node.running.log_records() if r.get("message") in ("exchange: a node was lost",
                                                                                 "exchange: a frame was refused")]
    # The same twice in a row: statements share the connections, stages are released.
    again = run(session=session, producer=producer, keys="k", consumer="SELECT count(*) AS n FROM {exchange}")
    assert sum(r["n"] for r in again) == 3 * n


def test_nested_and_unusual_types_cross_the_exchange_unchanged(cluster):
    """LIST, STRUCT, MAP, HUGEINT, DECIMAL(38,10), INTERVAL, UUID, BLOB, ENUM and TIMESTAMPTZ columns (with
    NULLs) travel between the nodes in DuckDB's own serialization: what arrives has the producer's types
    and, group by group, the values one node computes. The exchange is keyed on a BIGINT and a UUID."""
    nodes, session = cluster
    n = 30_000
    producer = (
        "SELECT i AS k, i % 97 AS g, "
        "IF(i % 11 = 0, NULL, i::HUGEINT * 17014118346046923173168730371588 - 5) AS h, "
        "i::DECIMAL(38, 10) + 12345678901234567890.0123456789::DECIMAL(38, 10) AS d, "
        "to_days((i % 400)::INTEGER) + to_microseconds(i) AS iv, "
        "md5(i::VARCHAR)::UUID AS u, "
        "IF(i % 13 = 0, NULL, encode('b' || i)) AS b, "
        "(CASE i % 3 WHEN 0 THEN 'red' WHEN 1 THEN 'green' ELSE 'blue' END)::ENUM('red', 'green', 'blue') AS e, "
        "to_timestamp(1767225600 + i) AS ts, "
        "[i, i + 1, NULL] AS l, "
        "IF(i % 17 = 0, NULL, {'a': i, 'b': 'x' || i, 'c': [i % 5, NULL]}) AS s, "
        "map(['p', 'q'], [i, i * 2]) AS m "
        f"FROM range({n}) t(i)")
    columns = ["h", "d", "iv", "u", "b", "e", "ts", "l", "s", "m"]
    types = ", ".join(f"typeof({c}) AS {c}" for c in columns)
    as_text = ("concat_ws('|', k::VARCHAR, coalesce(h::VARCHAR, 'null'), d::VARCHAR, iv::VARCHAR, u::VARCHAR, "
               "coalesce(hex(b), 'null'), e::VARCHAR, epoch_us(ts)::VARCHAR, l::VARCHAR, coalesce(s::VARCHAR, 'null'), m::VARCHAR)")
    summary = (f"g, count(*) AS n, sum(hash(k, h, d, iv, u, b, e, ts, l, s, m)::HUGEINT)::VARCHAR AS by_value, "
               f"sum(hash({as_text})::HUGEINT)::VARCHAR AS by_text, count(h) AS h, count(b) AS b, count(s) AS s")

    # The types the consumer sees are the producer's own.
    expected_types = session.rows(sql=f"SELECT DISTINCT {types} FROM ({producer})")
    assert len(expected_types) == 1
    assert expected_types[0]["d"] == "DECIMAL(38,10)" and expected_types[0]["h"] == "HUGEINT", expected_types
    assert expected_types[0]["e"].startswith("ENUM(") and expected_types[0]["ts"] == "TIMESTAMP WITH TIME ZONE", expected_types
    assert expected_types[0]["s"].startswith("STRUCT(") and expected_types[0]["m"].startswith("MAP("), expected_types
    arrived_types = run(session=session, producer=producer, keys="g, u", consumer=f"SELECT DISTINCT {types} FROM {{exchange}}")
    assert {r["node"] for r in arrived_types} == {"node-a", "node-b", "node-c"}
    for r in arrived_types:
        assert {c: r[c] for c in columns} == expected_types[0], r

    # The values: every node produced the whole range, so each group arrives three times over the three nodes.
    expected = {r["g"]: r for r in session.rows(sql=f"SELECT {summary} FROM ({producer}) GROUP BY g")}
    assert len(expected) == 97
    arrived = {}
    for r in run(session=session, producer=producer, keys="g, u", consumer=f"SELECT {summary} FROM {{exchange}} GROUP BY g"):
        into = arrived.setdefault(r["g"], {"n": 0, "by_value": 0, "by_text": 0, "h": 0, "b": 0, "s": 0})
        for name in into:
            into[name] += int(r[name])
    assert set(arrived) == set(expected)
    for g, e in expected.items():
        assert arrived[g] == {name: 3 * int(e[name]) for name in ("n", "by_value", "by_text", "h", "b", "s")}, g


def test_a_fixed_exchange_port_is_the_one_a_node_listens_on(launcher, pki):
    """cluster_exchange_port, given as the option on one node and as its environment variable on
    the other: each node's exchange endpoint is that port, and rows cross between them on it."""
    cluster_id = str(uuid.uuid4())
    cluster_ports = [free_port(), free_port()]
    exchange_ports = [free_port(), free_port()]
    a = start_node(launcher=launcher, pki=pki, cluster_id=cluster_id, node_name="node-a", cluster_port=cluster_ports[0],
                   peers=[f"https://127.0.0.1:{cluster_ports[1]}"],
                   args=["--cluster-exchange-port", str(exchange_ports[0]), "--init-sql-commands", "SET threads=2"])
    b = start_node(launcher=launcher, pki=pki, cluster_id=cluster_id, node_name="node-b", cluster_port=cluster_ports[1],
                   peers=[f"https://127.0.0.1:{cluster_ports[0]}"],
                   env={"HARDCHARGER_CLUSTER_EXCHANGE_PORT": str(exchange_ports[1])},
                   args=["--init-sql-commands", "SET threads=2"])
    assert eventually(check=lambda: all(alive_names(node=n) == {"node-a", "node-b"} for n in (a, b)), timeout=30)
    for node, port in zip((a, b), exchange_ports):
        admin = node.running.admin()
        try:
            assert admin.scalar(sql="SELECT endpoint FROM hardcharger_cluster_exchange_endpoint()") == f"127.0.0.1:{port}"
        finally:
            admin.close()
            admin.client.close()
    session = a.running.admin()
    try:
        rows = run(session=session, producer="SELECT i AS k FROM range(3000) t(i)", keys="k",
                   consumer="SELECT count(*) AS n FROM {exchange}")
        assert sum(r["n"] for r in rows) == 6000
        assert sent_bytes(nodes=[a, b]) > 0
    finally:
        session.close()
        session.client.close()


def test_ordinary_users_and_administrators_cannot_use_the_exchange_entry_points(cluster, pki):
    nodes, admin = cluster
    user = nodes[0].running.as_role(role="user", subject="pat")
    try:
        for session in (admin, user):
            for sql in ("SET hardcharger_exchange_sink = 'xn-0123/0'", "SET GLOBAL hardcharger_exchange_sink = 'xn-0123/0'",
                        "SELECT * FROM hardcharger_exchange_scan('xn-0123', 0)"):
                error = session.error(sql=sql)
                detail = error.get("detail", "")
                if session is user and sql.startswith("SET GLOBAL"):
                    # Refused before the gate: SET GLOBAL is the administrator's.
                    assert "Hardcharger blocked SET GLOBAL hardcharger_exchange_sink, which requires the 'admin' role" in detail
                else:
                    # The scan is one a user's statement may name (a stage session of the user's own
                    # statement reads its exchange through it): the function itself refuses any other session.
                    assert REFUSAL in detail, (sql, error)
                    assert error["code"] in ("permission_denied", "sql_error"), error
        # After the refusals the admin's statements are not wrapped into any sink.
        assert admin.scalar(sql="SELECT 41 + 1") == 42
        # A token that carries a stage claim it did not get from a coordinator (no valid credential).
        forged = mint_server_token(secret_key=nodes[0].running.secret_key, subject="pat", role="user", cluster_id=nodes[0].cluster_id,
                                   hardcharger_exchange_stage={"p": '{"s":"xn-0123","role":"consume"}', "mac": "00" * 32})
        # On a client port it is refused for carrying the claim at all; on the cluster port, where the nodes
        # open stage sessions, for its credential.
        response = nodes[0].running.client(token=forged).http.post(url="/chargewire/v1/sessions", json={},
                                                                     headers={"Authorization": f"Bearer {forged}"})
        assert response.status_code == 401 and "this token is taken on the cluster port only" in response.text, response.text
        node_tls = ssl.create_default_context(cafile=str(pki.ca_path))
        node_tls.load_cert_chain(certfile=str(nodes[1].identity[0]), keyfile=str(nodes[1].identity[1]))
        response = httpx.post(url=f"{nodes[0].cluster_url}/chargewire/v1/sessions", json={},
                              headers={"Authorization": f"Bearer {forged}"}, verify=node_tls, timeout=30)
        assert response.status_code >= 400, response.text
        assert "this exchange stage session is refused: its credential does not verify" in response.text, response.text
    finally:
        user.close()
        user.client.close()


# A timing gate (how soon a lost node is given up): alone, after the parallel pass (on CI's 2-CPU
# runners, 6 parallel workers stretched it past the bound: 17.6 s and 19.7 s).
@pytest.mark.serial
def test_a_node_killed_in_the_middle_of_an_exchange_fails_the_statement_naming_it(cluster):
    nodes, session = cluster
    producer = "SELECT i AS k FROM range(3000000000) t(i) WHERE hash(i) % 1000000007 = 0"
    statement_id = submit(session=session, producer=producer, keys="k", consumer="SELECT count(*) AS n FROM {exchange}")
    time.sleep(3 * TIMEOUT_SCALE)
    began = time.monotonic()
    nodes[2].running.process.kill()
    document = session.wait_done(statement_id=statement_id, timeout=60 * TIMEOUT_SCALE)
    took = time.monotonic() - began
    assert document["state"] == "failed", document
    assert "node-c" in str(document), document
    assert took < (NODE_TIMEOUT + 6) * TIMEOUT_SCALE, took
    # The others saw the connections to node-c go at once.
    assert lost_records(nodes[0], "node-c") and lost_records(nodes[1], "node-c")


@pytest.mark.skipif(sys.platform == "win32", reason="freezes a process with SIGSTOP")
def test_a_frozen_node_is_reported_lost_within_the_node_timeout(cluster):
    nodes, session = cluster
    producer = "SELECT i AS k FROM range(3000000000) t(i) WHERE hash(i) % 1000000007 = 0"
    statement_id = submit(session=session, producer=producer, keys="k", consumer="SELECT count(*) AS n FROM {exchange}")
    time.sleep(2 * TIMEOUT_SCALE)
    pid = nodes[2].running.process.pid
    os.kill(pid, signal.SIGSTOP)
    stopped = time.time()
    try:
        assert eventually(check=lambda: lost_records(nodes[0], "node-c") and lost_records(nodes[1], "node-c"),
                          timeout=NODE_TIMEOUT + 8)
        detected = time.time() - stopped
        for node in nodes[:2]:
            record = lost_records(node, "node-c")[0]
            assert "node-c has not answered on its exchange connection for" in record["why"], record
        assert detected < (NODE_TIMEOUT + 4) * TIMEOUT_SCALE, detected
        print(f"frozen node-c reported lost by both others {detected:.1f} s after SIGSTOP (timeout {NODE_TIMEOUT} s)")
        # The statement ends too, while the node is still frozen: the asking node's own wait
        # for node-c's answer on the cluster port is given up after the node timeout.
        document = session.wait_done(statement_id=statement_id, timeout=(NODE_TIMEOUT + 30) * TIMEOUT_SCALE)
        assert document["state"] == "failed", document
        assert "node-c" in str(document), document
    finally:
        os.kill(pid, signal.SIGCONT)


def test_a_producer_that_computes_longer_than_the_node_timeout_is_waited_for(cluster):
    nodes, session = cluster
    # Each node aggregates for several node timeouts before it sends its only row: the connections carry nothing
    # but heartbeats meanwhile, and nobody is lost.
    producer = "SELECT count(*) AS k FROM range(6000000000) t(i) WHERE hash(i) % 7 = 0"
    began = time.monotonic()
    rows = run(session=session, producer=producer, keys="k", consumer="SELECT count(*) AS n FROM {exchange}")
    took = time.monotonic() - began
    assert sum(r["n"] for r in rows) == 3
    assert took > 2 * NODE_TIMEOUT, f"the producers were too quick to prove anything ({took:.1f} s)"
    for node in nodes:
        assert not [r for r in node.running.log_records() if r.get("message") == "exchange: a node was lost"]
    print(f"silent producers ran {took:.1f} s with a {NODE_TIMEOUT} s node timeout")


def test_cancelling_an_exchange_returns_promptly(cluster):
    nodes, session = cluster
    producer = "SELECT i AS k FROM range(3000000000) t(i) WHERE hash(i) % 1000000007 = 0"
    statement_id = submit(session=session, producer=producer, keys="k", consumer="SELECT count(*) AS n FROM {exchange}")
    time.sleep(2 * TIMEOUT_SCALE)
    began = time.monotonic()
    response = session.http.post(url=f"{session.url}/statements/{statement_id}/cancel", headers=session.headers())
    assert response.status_code == 202, response.text
    document = session.wait_done(statement_id=statement_id, timeout=60 * TIMEOUT_SCALE)
    took = time.monotonic() - began
    assert document["state"] == "cancelled", document
    assert took < 5 * TIMEOUT_SCALE, took
    print(f"cancelled in {took:.2f} s")
    # The cluster is usable after, and every node let the statement go.
    rows = run(session=session, producer="SELECT i AS k FROM range(1000) t(i)", keys="k",
               consumer="SELECT count(*) AS n FROM {exchange}")
    assert sum(r["n"] for r in rows) == 3000


def stop_and_wait(node, timeout: float) -> int:
    """Stops a node at once (the stop signal twice, as the launcher does) and gives its exit status. The
    second signal goes once the first was seen: two sent back to back can arrive as one, which only drains."""
    process = node.running.process
    process.send_signal(STOP_SIGNAL)
    assert eventually(check=lambda: process.poll() is not None or "draining; signal again" in node.running.log(), timeout=10)
    if process.poll() is None:
        process.send_signal(STOP_SIGNAL)
    return process.wait(timeout=timeout)


def assert_exited_cleanly(node, status: int) -> None:
    log = node.running.log()
    assert "libc++abi" not in log and "terminating due to" not in log, log[-3000:]
    assert status == 0, (status, log[-3000:])


@pytest.mark.serial
def test_a_failed_part_of_an_exchange_run_stops_its_other_parts(cluster):
    """node-c is killed: the consumers fail at once, and the run stops the producers still running on
    node-a and node-b rather than waiting for them (they would run for minutes)."""
    nodes, session = cluster
    statement_id = submit(session=session, producer=LONG_PRODUCER, keys="k", consumer="SELECT count(*) AS n FROM {exchange}")
    time.sleep(3 * TIMEOUT_SCALE)
    began = time.monotonic()
    nodes[2].running.process.kill()
    document = session.wait_done(statement_id=statement_id, timeout=60 * TIMEOUT_SCALE)
    took = time.monotonic() - began
    assert document["state"] == "failed", document
    assert "node-c" in str(document), document
    # The first failure is the reason given, not the cancels the run sent after it.
    assert "was lost" in str(document), document
    assert took < (NODE_TIMEOUT + 6) * TIMEOUT_SCALE, took
    # The producers on the live nodes were cancelled (left alone they would run for minutes).
    for node in nodes[:2]:
        assert eventually(check=lambda node=node: cancelled_records(node), timeout=10), node.node_name


# A timing gate too (how soon the node stops): alone, after the parallel pass.
@pytest.mark.serial
@pytest.mark.skipif(sys.platform == "win32", reason="freezes a process with SIGSTOP")
def test_a_node_stopped_while_its_exchange_run_waits_for_a_frozen_node_exits_cleanly(cluster):
    """node-a runs an exchange; node-c freezes; node-a is stopped while the run still waits. It stops
    promptly and exits 0: what its sessions still hold at exit (exchange stages, peer links) is let go
    while the exchange service and the cluster registry they point into are still there (on macOS CI
    node-a aborted after "stopped": "mutex lock failed: Invalid argument")."""
    nodes, session = cluster
    statement_id = submit(session=session, producer=LONG_PRODUCER, keys="k", consumer="SELECT count(*) AS n FROM {exchange}")
    time.sleep(2 * TIMEOUT_SCALE)
    pid = nodes[2].running.process.pid
    os.kill(pid, signal.SIGSTOP)
    try:
        time.sleep(0.5)
        assert statement_state(session=session, statement_id=statement_id) in ("running", "queued"), statement_id
        began = time.monotonic()
        status = stop_and_wait(node=nodes[0], timeout=60 * TIMEOUT_SCALE)
        took = time.monotonic() - began
        assert_exited_cleanly(node=nodes[0], status=status)
        assert took < 20 * TIMEOUT_SCALE, took
    finally:
        os.kill(pid, signal.SIGCONT)
    # node-b, whose producer node-a was asking for, stops cleanly too.
    assert_exited_cleanly(node=nodes[1], status=stop_and_wait(node=nodes[1], timeout=60 * TIMEOUT_SCALE))


def statement_state(session, statement_id: str) -> str:
    return session.status(statement_id=statement_id)["state"]


def cancelled_records(node) -> list[dict]:
    return [r for r in node.running.log_records() if r.get("message") == "statement cancelled"]


def sent_bytes(nodes) -> int:
    total = 0
    for node in nodes:
        admin = node.running.admin()
        try:
            total += admin.scalar(sql="SELECT bytes_sent FROM hardcharger_cluster_exchange_endpoint()")
        finally:
            admin.close()
            admin.client.close()
    return total


# Nodes with the default node timeout (30 s): the other tests' 2 s is for the lost-node ones, and
# 60M rows across three nodes on one machine stalled a node's connection that long, next to
# another worker's suites (ASan, 2026-12-09) and alone on a 4-core runner (Linux Arm, 2026-12-21).
@pytest.mark.serial
def test_throughput_over_mutual_tls(launcher, pki):
    nodes = three_nodes(launcher=launcher, pki=pki, node_timeout=30)
    session = nodes[0].running.admin()
    n = int(os.environ.get("HC_XNET_ROWS", "20000000"))
    producer = f"SELECT i AS k, repeat('x', 100) || i AS pad FROM range({n}) t(i)"
    before = sent_bytes(nodes)
    began = time.monotonic()
    rows = run(session=session, producer=producer, keys="k", consumer="SELECT count(*) AS n FROM {exchange}")
    took = time.monotonic() - began
    crossed = sent_bytes(nodes) - before
    assert sum(r["n"] for r in rows) == 3 * n
    assert crossed > 3 * n * 100 * 2 / 3 * 0.9, crossed
    print(f"exchange over mTLS: {3 * n} rows, {crossed / 2**20:.0f} MiB between nodes in {took:.1f} s: "
          f"{crossed / took / 2**20:.0f} MiB/s across the cluster, {crossed / 6 / took / 2**20:.0f} MiB/s per ordered "
          f"node pair (3 nodes on one laptop, end to end incl. producing and consuming)")
    session.close()
    session.client.close()
