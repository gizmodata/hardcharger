"""Small regressions for defects exposed by the TPC-DS comparison suite and by code review."""

from concurrent.futures import ThreadPoolExecutor
import contextlib
import os
import signal
import socket
import sys
import threading
import time
import uuid

import pytest

from conftest import TIMEOUT_SCALE, free_port

from test_cluster import alive_names, eventually, pki, rbac_env, start_node, two_nodes  # noqa: F401
from test_cluster_distributed import make_data
from test_cluster_tpcds import QueryFailure, assert_same_result, run_query


def test_bound_aggregate_signatures_survive_transport(launcher, pki, tmp_path):
    files = make_data(tmp_path=tmp_path, files=4, rows=1000)
    _, a, b = two_nodes(launcher=launcher, pki=pki)
    assert eventually(check=lambda: alive_names(a) == alive_names(b) == {"node-a", "node-b"})
    session = a.running.admin()
    try:
        sql = (f"SELECT g, stddev_samp(i::INTEGER) AS sd, stddev_pop(i) AS pop, "
               f"var_samp(i::DECIMAL(12,2)) AS variance, covar_samp(i, i % 7) AS cov, "
               f"corr(i, i % 7) AS correlation, quantile_cont(i, 0.25) AS quantile, "
               f"count(*) AS n, count(DISTINCT k) AS distinct_keys "
               f"FROM read_parquet('{files}') GROUP BY g ORDER BY g")
        session.execute(sql="SET hardcharger.distribution='off'")
        expected, _ = run_query(session=session, sql=sql)
        session.execute(sql="SET hardcharger.distribution='force'")
        plan = {r["item"]: r["value"] for r in session.rows(sql="EXPLAIN DISTRIBUTED " + sql)}
        assert plan["would_distribute"] == "true", plan
        actual, document = run_query(session=session, sql=sql)
        assert document.get("distribution"), document
        assert_same_result(expected=expected, actual=actual)
    finally:
        session.close()
        session.client.close()


# What a node runs besides this very query: on a node no client uses, the fragments of a
# statement another node coordinates.
RUNNING_FRAGMENTS = ("SELECT count(*) FROM hardcharger_active_connections() "
                     "WHERE state = 'running' AND statement NOT LIKE '%hardcharger_active_connections%'")


@pytest.mark.parametrize("budget", ["1", "1048576"])
def test_materialized_stages_consume_exchanges_in_dependency_order(launcher, pki, tmp_path, budget):
    files = make_data(tmp_path=tmp_path, files=4, rows=10000)
    cluster_id = str(uuid.uuid4())
    port_a, port_b = free_port(), free_port()
    args = ["--cluster-stage-memory-bytes", budget, "--init-sql-commands", "SET threads=2"]
    a = start_node(launcher=launcher, pki=pki, cluster_id=cluster_id, node_name="node-a",
                   cluster_port=port_a, peers=[f"https://127.0.0.1:{port_b}"], args=args)
    b = start_node(launcher=launcher, pki=pki, cluster_id=cluster_id, node_name="node-b",
                   cluster_port=port_b, peers=[f"https://127.0.0.1:{port_a}"], args=args)
    assert eventually(check=lambda: alive_names(a) == alive_names(b) == {"node-a", "node-b"})
    session, watcher = a.running.admin(), b.running.admin()
    try:
        sql = (f"WITH seed AS (SELECT max(i) AS last FROM read_parquet('{files}')), "
               f"joined AS (SELECT x.g, sum(x.i + y.i) AS total FROM read_parquet('{files}') x "
               f"JOIN read_parquet('{files}') y ON x.i = y.i "
               f"WHERE x.i <= (SELECT last FROM seed) GROUP BY x.g) "
               f"SELECT sum(total) AS total FROM joined")
        session.execute(sql="SET hardcharger.distribution='off'")
        expected, _ = run_query(session=session, sql=sql)
        session.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1")
        actual, document = run_query(session=session, sql=sql)
        assert_same_result(expected=expected, actual=actual)
        assert document.get("distribution"), document
        failing = sql.replace("sum(x.i + y.i)",
                              "sum(CASE WHEN x.i=17 THEN error('nested-stage-failure') ELSE x.i+y.i END)")
        with pytest.raises(expected_exception=QueryFailure, match="nested-stage-failure"):
            run_query(session=session, sql=failing)
        session.execute(sql="SET hardcharger.distribution='off'")
        for client in (session, watcher):
            assert eventually(check=lambda: client.scalar(sql="SELECT count(*) FROM hardcharger_cluster_stages()") == 0)
        if budget == "1048576":
            # Cancel while a many-to-many join is consuming already-started exchanges.
            slow = sql.replace("x.i = y.i", "x.g = y.g").replace("sum(x.i + y.i)", "sum(hash(x.i, y.i))")
            session.execute(sql="SET hardcharger.distribution='force'")
            response = session.submit(sql=slow, headers={"Prefer": "respond-async"})
            assert response.status_code in (200, 201, 202), response.text
            statement_id = response.json()["statement_id"]
            try:
                # Node b is running its part of the statement.
                assert eventually(check=lambda: watcher.scalar(sql=RUNNING_FRAGMENTS) > 0)
                response = session.http.post(url=f"{session.url}/statements/{statement_id}/cancel", headers=session.headers())
                assert response.status_code == 202, response.text
                document = session.wait_done(statement_id=statement_id, timeout=30 * TIMEOUT_SCALE)
                assert document["state"] == "cancelled", document
            finally:
                session.http.delete(url=f"{session.url}/statements/{statement_id}", headers=session.headers())
            session.execute(sql="SET hardcharger.distribution='off'")
            for client in (session, watcher):
                assert eventually(check=lambda: client.scalar(sql="SELECT count(*) FROM hardcharger_cluster_stages()") == 0)
            # And no part of it runs on node b any more.
            assert eventually(check=lambda: watcher.scalar(sql=RUNNING_FRAGMENTS) == 0)
    finally:
        for client in (session, watcher):
            client.close()
            client.client.close()


def aggregate_cluster(*, launcher, count, env=None):
    ports = [free_port() for _ in range(count)]
    cid = str(uuid.uuid4())
    nodes = [start_node(launcher=launcher, cluster_id=cid, node_name=f"n{i}", cluster_port=port,
                        peers=[f"http://127.0.0.1:{p}" for p in ports if p != port], env=env,
                        args=["--init-sql-commands", "SET threads=2"])
             for i, port in enumerate(ports)]
    assert eventually(check=lambda: all(len(alive_names(node=node)) == count for node in nodes))
    return nodes


def test_final_aggregation_on_five_nodes_matches_one_node(launcher, tmp_path):
    files = make_data(tmp_path=tmp_path, files=10, rows=100)
    nodes = aggregate_cluster(launcher=launcher, count=5)
    client = nodes[0].running.admin()
    client.execute(sql="SET hardcharger.race_delay_ms=-1")
    for sql in (f"SELECT g, avg(i) AS a, sum(i)::BIGINT AS s FROM read_parquet('{files}') "
                "GROUP BY g HAVING sum(i)>100 ORDER BY s DESC LIMIT 3",
                f"SELECT g, count(*) AS n FROM read_parquet('{files}') GROUP BY g ORDER BY g",
                f"SELECT nullif(g, 2) AS bucket, count(DISTINCT k) AS keys, sum(i) AS s "
                f"FROM read_parquet('{files}') GROUP BY nullif(g, 2) ORDER BY bucket NULLS FIRST",
                f"SELECT nullif(g, 2) AS bucket, list(i ORDER BY i)[1:3] AS firsts "
                f"FROM read_parquet('{files}') GROUP BY nullif(g, 2) ORDER BY bucket NULLS FIRST"):
        client.execute(sql="SET hardcharger.distribution='off'")
        expected = client.rows(sql=sql)
        client.execute(sql="SET hardcharger.distribution='force'")
        assert client.rows(sql=sql) == expected, sql
    assert client.rows(sql=f"SELECT g, count(*) AS n FROM read_parquet('{files}') GROUP BY g ORDER BY g") == [
        {"g": i, "n": 200} for i in range(5)]
    empty = f"SELECT count(*) AS n, sum(i) AS s FROM read_parquet('{files}') WHERE i < 0"
    assert client.rows(sql=empty) == [{"n": 0, "s": None}]


def test_a_high_cardinality_grouping_ranked_by_its_counts_matches_one_node(launcher, tmp_path):
    files = make_data(tmp_path=tmp_path, files=4, rows=180000)
    _, a, b = two_nodes(launcher=launcher, pki=None)
    assert eventually(check=lambda: alive_names(a) == alive_names(b) == {"node-a", "node-b"})
    client = a.running.admin()
    client.execute(sql="SET hardcharger.race_delay_ms=-1; SET hardcharger.distribution='force'")
    # Ordering by the final count requires every partial state.
    sql = (f"SELECT i, count(*) AS n FROM read_parquet('{files}') GROUP BY i "
           "ORDER BY n DESC, i DESC LIMIT 4")
    expected = [{"i": i, "n": 1} for i in range(719999, 719995, -1)]
    for _ in range(2):
        assert client.rows(sql=sql) == expected


def test_repeated_groups_on_eight_nodes_match_one_node(launcher, tmp_path):
    files = make_data(tmp_path=tmp_path, files=16, rows=2048)
    nodes = aggregate_cluster(launcher=launcher, count=8)
    client = nodes[0].running.admin()
    sql = (f"SELECT i % 800 AS k, sum(i) AS total, avg(i) AS average, count(*) AS n "
           f"FROM read_parquet('{files}') GROUP BY i % 800 ORDER BY k")
    client.execute(sql="SET hardcharger.distribution='off'")
    expected = client.rows(sql=sql)
    client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1")
    for _ in range(2):
        assert client.rows(sql=sql) == expected


def compare_with_one_node(*, session, sql, ordered):
    """The statement's rows on one node and forced across the cluster, which must plan it."""
    session.execute(sql="SET hardcharger.distribution='off'")
    expected = [tuple(row.values()) for row in session.rows(sql=sql)]
    assert expected, sql
    session.execute(sql="SET hardcharger.distribution='force'")
    plan = {r["item"]: r["value"] for r in session.rows(sql="EXPLAIN DISTRIBUTED " + sql)}
    assert plan["would_distribute"] == "true", (sql, plan)
    actual = [tuple(row.values()) for row in session.rows(sql=sql)]
    if not ordered:
        expected, actual = sorted(expected, key=repr), sorted(actual, key=repr)
    assert actual == expected, (sql, actual[:5], expected[:5])
    return plan


def test_distinct_on_keeps_each_keys_first_row_across_nodes(launcher, tmp_path):
    # Every key's last row is in the last file: a node that picked its rows in any order
    # but the statement's would hand the merge rows the answer does not have.
    files = make_data(tmp_path=tmp_path, files=6, rows=2000)
    nodes = aggregate_cluster(launcher=launcher, count=3)
    session = nodes[0].running.admin()
    source = f"read_parquet('{files}')"
    try:
        compare_with_one_node(session=session, ordered=True,
                              sql=f"SELECT DISTINCT ON (g) g, i FROM {source} ORDER BY g, i DESC")
        session.execute(sql="SET hardcharger.distribution='off'")
        assert session.rows(sql=f"SELECT DISTINCT ON (g) g, i FROM {source} ORDER BY g, i DESC") == [
            {"g": g, "i": 11995 + g} for g in range(5)]
        for sql in (
                f"SELECT DISTINCT ON (k) k, i, g FROM {source} ORDER BY i DESC",
                f"SELECT DISTINCT ON (g) g, k, i FROM {source} ORDER BY g, k DESC, i",
                f"SELECT DISTINCT ON (1) g, i FROM {source} ORDER BY 1, 2 DESC",
                f"SELECT DISTINCT ON (f.g) f.g, f.i FROM {source} AS f ORDER BY f.g, f.i DESC",
                f"SELECT DISTINCT ON (grp) g AS grp, i FROM {source} ORDER BY grp, i DESC",
                f"SELECT DISTINCT ON (g) g, i FROM {source} ORDER BY g, i DESC LIMIT 3",
                f"SELECT sum(i) AS s, count(*) AS n FROM (SELECT DISTINCT ON (k) k, i FROM {source} ORDER BY k, i DESC) AS x",
                f"SELECT count(*) AS n FROM (SELECT DISTINCT ON (k) k, i FROM {source}) AS x"):
            compare_with_one_node(session=session, sql=sql, ordered=True)
        # Without an ORDER BY any row of a key is an answer: one real row per key.
        rows = session.rows(sql=f"SELECT DISTINCT ON (g) g, i FROM {source}")
        assert sorted(row["g"] for row in rows) == list(range(5)) and all(row["i"] % 5 == row["g"] for row in rows), rows
        # The same with nothing forced: the planner's own choice (no race to hide behind).
        sql = f"SELECT DISTINCT ON (g) g, i FROM {source} ORDER BY g, i DESC"
        session.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=-1")
        assert session.rows(sql=sql) == [{"g": g, "i": 11995 + g} for g in range(5)]
        # DISTINCT ON an expression that is not a result column.
        sql = f"SELECT DISTINCT ON (i % 3) i % 3 AS m, i FROM {source} ORDER BY m, i DESC"
        assert session.rows(sql=sql) == [{"m": 2, "i": 11999}, {"m": 1, "i": 11998}, {"m": 0, "i": 11997}][::-1]
        compare_with_one_node(session=session, sql=sql, ordered=True)
    finally:
        session.close()
        session.client.close()


def test_a_grouping_column_may_be_spelled_another_way_than_in_group_by(launcher, tmp_path):
    files = make_data(tmp_path=tmp_path, files=6, rows=2000)
    nodes = aggregate_cluster(launcher=launcher, count=3)
    session, fresh = nodes[0].running.admin(), nodes[0].running.admin()
    source = f"read_parquet('{files}')"
    try:
        # A position, a qualifier on one side only, another letter case: in SELECT, HAVING,
        # ORDER BY and DISTINCT ON.
        for sql in (
                f"SELECT g, count(*) AS n, sum(i) AS s FROM {source} GROUP BY 1 ORDER BY 1",
                f"SELECT i % 3 AS m, count(*) AS n FROM {source} GROUP BY 1 ORDER BY m",
                f"SELECT g, k, sum(i) AS s FROM {source} GROUP BY 1, 2 ORDER BY 3 DESC, 1, 2 LIMIT 7",
                f"SELECT f.g, count(*) AS n FROM {source} AS f GROUP BY g ORDER BY 1",
                f"SELECT g, count(*) AS n FROM {source} AS f GROUP BY f.g ORDER BY f.g DESC",
                f"SELECT G, count(*) AS n FROM {source} GROUP BY g ORDER BY G",
                f"SELECT g, count(*) AS n FROM {source} GROUP BY G HAVING G > 1 ORDER BY g",
                f"SELECT g, count(*) AS n FROM {source} AS f GROUP BY g HAVING f.g < 3 ORDER BY f.g",
                f"SELECT G % 2 AS m, count(*) AS n FROM {source} GROUP BY g % 2 ORDER BY 1",
                f"SELECT F.G + 1 AS m, count(*) AS n FROM {source} AS f GROUP BY g ORDER BY F.g DESC",
                f"SELECT sum(i) AS g, count(*) AS n FROM {source} AS f GROUP BY g ORDER BY f.g",
                f"SELECT A.G, count(*) AS n FROM {source} AS a JOIN {source} AS b ON a.i = b.i GROUP BY a.g ORDER BY 1",
                f"SELECT B.g AS bg, A.g AS ag, count(*) AS n FROM {source} AS a JOIN {source} AS b ON a.i = b.i + 1 "
                f"GROUP BY a.g, b.g ORDER BY 1, 2",
                f"SELECT DISTINCT ON (f.g) g, k, sum(i) AS s FROM {source} AS f GROUP BY g, k ORDER BY g, s DESC, k",
                # ClickBench 35: a constant and a position that names it.
                f"SELECT 1, k, COUNT(*) AS c FROM {source} GROUP BY 1, k ORDER BY c DESC, k LIMIT 10",
                f"SELECT k, 1, count(*) AS c FROM {source} GROUP BY 1, 2 ORDER BY 1 LIMIT 10",
                f"SELECT 5 AS five, count(*) AS c FROM {source} GROUP BY 1"):
            compare_with_one_node(session=session, sql=sql, ordered=True)
        # Inside a WITH clause, a derived table and an IN subquery, on a session of its own
        # with no race, so nothing hides a failed stage.
        for sql in (
                f"SELECT x.g, x.n FROM (SELECT g, count(*) AS n FROM {source} GROUP BY 1) AS x WHERE x.n > 0 ORDER BY 1",
                f"WITH c AS (SELECT f.g, count(*) AS n FROM {source} AS f GROUP BY g) SELECT c.g, c.n FROM c WHERE c.n > 0 ORDER BY 1",
                f"WITH c AS (SELECT G, count(*) AS n FROM {source} GROUP BY g) SELECT c.g, c.n FROM c WHERE c.n > 5 ORDER BY 1",
                f"SELECT i FROM {source} WHERE i < 100 AND g IN (SELECT g FROM {source} GROUP BY 1 HAVING count(*) > 1) ORDER BY i"):
            session.execute(sql="SET hardcharger.distribution='off'")
            expected = session.rows(sql=sql)
            fresh.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1")
            assert expected and fresh.rows(sql=sql) == expected, sql
            plan = {r["item"]: r["value"] for r in fresh.rows(sql="EXPLAIN DISTRIBUTED " + sql)}
            assert plan["would_distribute"] == "true", (sql, plan)
        # A struct's field is not the column of that name: s.g groups on its own.
        sql = (f"SELECT s.g AS field, count(*) AS n FROM (SELECT {{'g': i % 3}} AS s, g FROM {source}) AS f "
               f"GROUP BY s.g ORDER BY 1")
        session.execute(sql="SET hardcharger.distribution='off'")
        expected = session.rows(sql=sql)
        session.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=-1")
        assert len(expected) == 3 and session.rows(sql=sql) == expected
    finally:
        for client in (session, fresh):
            client.close()
            client.client.close()


# ---- A node that others wait for and that is not there any more ----

# A producer that takes its time over every row: about 0.4 s a million rows on one thread.
SLOW_ROW = "length(md5(md5(md5(md5(range::VARCHAR))))) = 32"
posix_only = pytest.mark.skipif(sys.platform == "win32", reason="freezes a process with SIGSTOP")


def three_nodes_with_a_node_timeout(*, launcher, node_timeout, pki=None, asked=None, args=()):
    """Three nodes that give a silent node up after `node_timeout` seconds, one thread each
    for their statements (so that a producer's speed does not depend on the machine's cores).
    Returns when each node of `asked` (default: all three) says that all three are alive.
    `args`: more arguments for every node."""
    cluster_id = str(uuid.uuid4())
    names = ["node-a", "node-b", "node-c"]
    ports = {name: free_port() for name in names}
    scheme = "https" if pki else "http"
    nodes = {name: start_node(launcher=launcher, cluster_id=cluster_id, node_name=name, pki=pki, cluster_port=ports[name],
                              peers=[f"{scheme}://127.0.0.1:{ports[other]}" for other in names if other != name],
                              args=["--cluster-node-timeout-seconds", str(node_timeout), "--max-result-partitions", "1",
                                    "--init-sql-commands", "SET threads=1", *args])
             for name in names}
    assert eventually(check=lambda: all(alive_names(nodes[name]) == set(names) for name in asked or names), timeout=30)
    return nodes


@contextlib.contextmanager
def frozen(node):
    """The node's process stopped where it stands (SIGSTOP): its sockets stay open, the kernel
    takes connections and bytes for it, and it answers nothing. Goes on at the end, so that
    the test's teardown can stop it."""
    pid = node.running.process.pid
    os.kill(pid, signal.SIGSTOP)
    try:
        yield
    finally:
        with contextlib.suppress(ProcessLookupError):
            os.kill(pid, signal.SIGCONT)


def what_waits(*, rows):
    """The statement node-a runs, whose rows come (also) from node-c for a long while."""
    return (f"SELECT count(*) AS n FROM hardcharger_cluster_fragments($f$SELECT range AS x FROM range({rows}) "
            f"WHERE {SLOW_ROW}$f$, 'node-a,node-b,node-c')")


def start_waiting(*, nodes, rows=60_000_000):
    """node-a's statement, running and in the middle of node-c's rows."""
    reader = nodes["node-a"].running.admin()
    reader.execute(sql="SET hardcharger.distribution='off'")
    statement_id = reader.submit(sql=what_waits(rows=rows),
                                 headers={"Prefer": "respond-async"}).json()["statement_id"]
    time.sleep(3 * max(1.0, TIMEOUT_SCALE))  # rows have been coming for a while: about 7 million a node
    assert reader.status(statement_id=statement_id)["state"] == "running"
    return reader, statement_id


@posix_only
@pytest.mark.parametrize(argnames="kind", argvalues=["fragments", "fragments over TLS"])
def test_a_node_that_freezes_in_the_middle_of_its_rows_is_given_up(launcher, pki, kind):
    """A node that stops answering while another node reads its rows (its process frozen: the
    sockets stay open and nothing comes) fails the statement within the node timeout, and the
    error says which node and why. (The reading thread used to wait for good, and the
    statement with it; cancelling it did not end it either.)"""
    node_timeout = 4
    nodes = three_nodes_with_a_node_timeout(launcher=launcher, node_timeout=node_timeout,
                                            pki=pki if kind.endswith("TLS") else None)
    reader, statement_id = start_waiting(nodes=nodes)
    with frozen(node=nodes["node-c"]):
        began = time.monotonic()
        # The wait before node-a asks node-c whether it is there (2 s), askings that go
        # unanswered for the node timeout, each given 3 s, and the turns in between.
        done = reader.wait_done(statement_id=statement_id, timeout=(node_timeout + 16) * max(1.0, TIMEOUT_SCALE))
        seconds = time.monotonic() - began
    assert done["state"] == "failed", done
    detail = done["error"]["detail"]
    assert "node-c" in detail and "has not answered on its cluster port" in detail, detail
    assert "fragment: reading node node-c's rows failed" in detail, detail
    assert seconds >= node_timeout, (seconds, detail)  # it was waited for as long as it may be silent
    warned = [r for r in nodes["node-a"].running.log_records()
              if r.get("message") == "cluster: a node that is waited for does not answer on its cluster port"]
    assert warned, "node-a never asked node-c whether it is there"


class StallingProxy:
    """A TCP proxy in front of a node's cluster port that, once `stalled` is set, carries
    nothing more in either direction and closes nothing: the connections that are open stay
    open and silent, and new ones are taken and never answered. What a node's peers see of
    it when the network between them drops its packets (or its machine lost power)."""

    def __init__(self, target_port: int):
        self.target_port = target_port
        self.stalled = threading.Event()
        self.listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen(64)
        self.port = self.listener.getsockname()[1]
        self.sockets, self.lock = [], threading.Lock()
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while True:
            try:
                client, _ = self.listener.accept()
            except OSError:
                return
            with self.lock:
                self.sockets.append(client)
            if self.stalled.is_set():
                continue  # taken, and left without an answer
            try:
                upstream = socket.create_connection(("127.0.0.1", self.target_port))
            except OSError:  # the node is not up yet
                client.close()
                continue
            with self.lock:
                self.sockets.append(upstream)
            threading.Thread(target=self._pipe, args=(client, upstream), daemon=True).start()
            threading.Thread(target=self._pipe, args=(upstream, client), daemon=True).start()

    def _pipe(self, source, sink):
        try:
            while True:
                data = source.recv(65536)
                if not data or self.stalled.is_set():
                    break  # stalled: what was read is dropped, and both sockets stay open
                sink.sendall(data)
        except OSError:
            pass
        if not self.stalled.is_set():
            for one in (source, sink):
                with contextlib.suppress(OSError):
                    one.close()

    def drop(self):
        # shutdown() first: on Linux close() does not wake the thread blocked in accept().
        with contextlib.suppress(OSError):
            self.listener.shutdown(socket.SHUT_RDWR)
        self.listener.close()
        with self.lock:
            for one in self.sockets:
                with contextlib.suppress(OSError):
                    one.close()


def test_a_node_cut_off_in_the_middle_of_its_rows_is_given_up(launcher):
    """A node whose packets stop arriving while another node reads its rows (nothing closes
    its connections, and new ones to it get no answer) fails the statement within the node
    timeout, naming the node, like a frozen one. node-c is reached through a proxy that
    stops carrying anything."""
    node_timeout = 4
    cluster_id = str(uuid.uuid4())
    ports = {name: free_port() for name in ("node-a", "node-b", "node-c")}
    proxy = StallingProxy(target_port=ports["node-c"])
    reached_at = {**{name: f"http://127.0.0.1:{port}" for name, port in ports.items()},
                  "node-c": f"http://127.0.0.1:{proxy.port}"}
    try:
        nodes = {name: start_node(launcher=launcher, cluster_id=cluster_id, node_name=name, cluster_port=ports[name],
                                  peers=[reached_at[other] for other in ports if other != name],
                                  args=["--cluster-node-timeout-seconds", str(node_timeout), "--max-result-partitions", "1",
                                        "--init-sql-commands", "SET threads=1", "--cluster-advertise-url", reached_at[name]])
                 for name in ports}
        assert eventually(check=lambda: all(alive_names(node) == set(ports) for node in nodes.values()), timeout=30)
        reader, statement_id = start_waiting(nodes=nodes)
        proxy.stalled.set()
        began = time.monotonic()
        done = reader.wait_done(statement_id=statement_id, timeout=(node_timeout + 16) * max(1.0, TIMEOUT_SCALE))
        seconds = time.monotonic() - began
        assert done["state"] == "failed", done
        detail = done["error"]["detail"]
        assert "fragment: reading node node-c's rows failed" in detail, detail
        assert "node node-c has not answered on its cluster port" in detail, detail
        assert seconds >= node_timeout, (seconds, detail)
    finally:
        proxy.drop()


@posix_only
def test_a_frozen_peer_does_not_make_the_other_peers_look_dead(launcher):
    """Each node asks its peers for their row every heartbeat. A peer that froze takes
    nothing away from the others: they stay alive in every node's eyes, and statements go
    on between them. (The round of polls used to wait for the frozen peer's poll, which
    never ended, so every other peer aged out of "alive" and the cluster fell apart.)"""
    nodes = three_nodes_with_a_node_timeout(launcher=launcher, node_timeout=4)
    with frozen(node=nodes["node-c"]):
        # node-c ages out (five heartbeats of a second each); node-b must not, at any time.
        assert eventually(check=lambda: alive_names(nodes["node-a"]) == alive_names(nodes["node-b"]) == {"node-a", "node-b"},
                          timeout=12)
        deadline = time.monotonic() + 14  # past the 9 s a poll of the frozen peer is given, and a round after
        while time.monotonic() < deadline:
            assert alive_names(nodes["node-a"]) == {"node-a", "node-b"}
            assert alive_names(nodes["node-b"]) == {"node-a", "node-b"}
            time.sleep(0.5)
    assert eventually(check=lambda: alive_names(nodes["node-a"]) == {"node-a", "node-b", "node-c"}, timeout=20)


def peer_log(node, message: str) -> list[dict]:
    return [record for record in node.running.log_records() if record.get("message") == message]


def membership_poll_timed_out(observer, peer):
    path = "/hardcharger/cluster/v1/member" if peer.identity else "/hardcharger/cluster/v1/admission/member"
    error = f"HTTP request to {peer.cluster_url}{path} failed: no answer within 6000 ms"
    return any(record.get("peer") == peer.cluster_url and record.get("error") == error
               for record in peer_log(node=observer, message="cluster: a peer did not answer"))


def check_unreachable_peer(session, peer):
    rows = session.rows(sql="SELECT name, detail FROM hardcharger_cluster_check() WHERE status='unreachable'")
    assert len(rows) == 1 and rows[0]["name"] == peer.node_name, rows
    assert rows[0]["detail"].startswith("client_wait_abandoned: no answer for "), rows
    return True


@posix_only
def test_a_frozen_peer_holds_a_statement_for_one_wait_and_no_longer(launcher):
    """A node that froze a moment ago has not missed its heartbeats yet, and a statement may
    still ask it something: where its exchange port is (when no statement here has asked since
    the node joined), or what an administrator's cluster-wide function asks every node. The
    question is given up after three peer timeouts of silence (9 s; a session it had there
    is let go of without asking the node to end it, which took one more), however long the
    node stays frozen. Statements with the same address lookup share the wait. The heartbeat's
    membership request has a separate six-second HTTP deadline. (A new
    connection's first request was waited for without end, with the link to the node held: a
    statement that asked the node then ended only when the node went on, as its poll did. And
    a link that had been silent for the whole wait was made again and waited for once more.)"""
    # node-b plans no statement before the freeze: it has heard node-c (its log says so) and
    # has not asked it for its exchange port.
    nodes = three_nodes_with_a_node_timeout(launcher=launcher, node_timeout=4, asked=["node-a"])
    a, b = nodes["node-a"], nodes["node-b"]
    assert eventually(check=lambda: any(record.get("node") == "node-c" for record in peer_log(b, "cluster: peer answers")), timeout=30)
    # Keep an SQL link primed on node-a. Checking membership now uses HTTP.
    session = a.running.admin()
    session.execute(sql="SET hardcharger.distribution='off'")
    assert not session.rows(sql="SELECT name FROM hardcharger_cluster_check() WHERE status='unreachable'")
    # The 9 s, asked about once a second, and room. Short of the 12 s that a link with a session took.
    one_wait = 11.5 * max(1.0, TIMEOUT_SCALE)
    poll_wait = one_wait + 3 * max(1.0, TIMEOUT_SCALE)  # a heartbeat until the poll asks
    took, answers = {}, {}

    def timed(name, ask):
        began = time.monotonic()
        try:
            answers[name] = ask()
        except Exception as error:  # noqa: BLE001 (shown below)
            answers[name] = error
        took[name] = time.monotonic() - began

    asks = {f"node-b's statement {i}": lambda: alive_names(b) for i in range(1, 5)}
    asks["node-a's cluster check"] = lambda: check_unreachable_peer(session=session, peer=nodes["node-c"])
    with contextlib.closing(thing=session.client), contextlib.closing(thing=session), frozen(node=nodes["node-c"]):
        froze = time.monotonic()
        threads = [threading.Thread(target=timed, kwargs={"name": name, "ask": ask}, daemon=True) for name, ask in asks.items()]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join(timeout=max(0.0, froze + 4 * one_wait - time.monotonic()))
        print("\n".join(f"{name}: {took.get(name, float('nan')):.1f} s" for name in asks))
        assert set(took) == set(asks), f"still waiting for the frozen node after {4 * one_wait:.0f} s: {sorted(set(asks) - set(took))}"
        assert all(seconds < one_wait for seconds in took.values()), took
        # node-b's statements saw node-a alive all along, and node-c no more by the time they ran.
        assert all(answers[name] == {"node-a", "node-b"} for name in asks if name.startswith("node-b")), answers
        assert answers["node-a's cluster check"] is True, answers
        # Membership has its own HTTP deadline. A failure from an earlier connection attempt does not count.
        while not membership_poll_timed_out(observer=b, peer=nodes["node-c"]) and time.monotonic() < froze + poll_wait:
            time.sleep(0.2)
        assert membership_poll_timed_out(observer=b, peer=nodes["node-c"]), peer_log(node=b, message="cluster: a peer did not answer")
    assert eventually(check=lambda: alive_names(b) == {"node-a", "node-b", "node-c"}, timeout=20)


@posix_only
@pytest.mark.parametrize("certificates", [False, True], ids=["tokens", "certificates"])
def test_a_session_let_go_of_on_a_frozen_peer_is_ended_when_the_peer_answers_again(launcher, pki, certificates):
    """A node that gives up a question to a silent peer lets go of the session it had there
    without asking the peer to end it (the test above). The peer still has that session when
    it goes on, so the node asks it to end the session once it has heard from it again: in
    the background, within a heartbeat or two, and waited for by no statement. (Nothing
    ended it but the peer's session_idle_timeout, 15 minutes by default; with 0, which keeps
    idle sessions for good, each freeze left the sessions of every node's links on the peer
    until it was started again.) With the nodes' own tokens, and with node certificates,
    where the request that ends a session signs in anew."""
    nodes = three_nodes_with_a_node_timeout(launcher=launcher, node_timeout=4, pki=pki if certificates else None,
                                            args=["--session-idle-timeout", "0"])
    a, b, c = nodes["node-a"], nodes["node-b"], nodes["node-c"]
    watch = c.running.admin()  # one session, on the client port

    def node_sessions():
        """The sessions other nodes have on node-c (they sign in on its cluster port)."""
        return {row["session_id"] for row in watch.rows(
            sql="SELECT session_id FROM hardcharger_sessions() WHERE auth_method IN ('cluster', 'client_certificate')")}

    def session_on_c(session):
        rows = session.rows(sql="SELECT node_error, session_id FROM hardcharger_cluster_query("
                                "'SELECT session_id FROM hardcharger_sessions() WHERE is_current') WHERE node_name='node-c'")
        assert len(rows) == 1 and rows[0]["node_error"] is None, rows
        return rows[0]["session_id"]

    def ended_on_c(node):
        return [record["session_id"] for record in peer_log(node=node, message="cluster: a session let go of while a node was silent was ended on it")
                if record.get("node") == "node-c"]

    sessions = [node.running.admin() for node in (a, b, c)]
    try:
        for session in sessions:
            session.execute(sql="SET hardcharger.distribution='off'")
        # The two coordinators' reusable SQL sessions, plus node-c's own unaffected SQL session.
        # The HTTP membership poll opens none. Observe the identities on the actual connections.
        owned = [session_on_c(session=session) for session in sessions]
        before = node_sessions()
        assert len(set(owned)) == 3 and before == set(owned), (before, owned)
        with ThreadPoolExecutor(max_workers=2) as pool, frozen(node=c):
            asks = [pool.submit(check_unreachable_peer, session=session, peer=c) for session in sessions[:2]]
            for ask in asks:
                assert ask.result(timeout=40 * max(1.0, TIMEOUT_SCALE))
            assert eventually(check=lambda: all(membership_poll_timed_out(observer=n, peer=c) for n in (a, b)), timeout=20)
            time.sleep(3)
            assert not ended_on_c(node=a) and not ended_on_c(node=b)
        # Only the two abandoned sessions disappear, each ended once by its own coordinator.
        assert eventually(check=lambda: node_sessions() == {owned[2]}, timeout=6), (owned, node_sessions())
        assert eventually(check=lambda: ended_on_c(node=a) == [owned[0]] and ended_on_c(node=b) == [owned[1]],
                          timeout=5), (ended_on_c(node=a), ended_on_c(node=b))
        assert eventually(check=lambda: alive_names(node=a) == alive_names(node=b) == {"node-a", "node-b", "node-c"}, timeout=20)
        replacements = {session_on_c(session=session) for session in sessions[:2]}
        assert len(replacements) == 2 and replacements.isdisjoint(owned), (replacements, owned)
        time.sleep(2 * max(1.0, TIMEOUT_SCALE))
        assert node_sessions() == replacements | {owned[2]}
    finally:
        for session in [*sessions, watch]:
            session.close()
            session.client.close()


@posix_only
@pytest.mark.services
def test_a_session_let_go_of_on_a_peer_of_the_store_is_ended_or_forgotten_with_the_peer(launcher, pg_store):
    """The same where the nodes know each other from the membership store: a node hears a
    peer again there (the peer's own heartbeats; nothing polls it). And a peer that leaves
    the membership while a session waits takes the session along: the node forgets it, and
    asks nobody to end it."""
    import psycopg
    cluster_id = str(uuid.uuid4())
    uri = pg_store.new_database()
    args = ["--cluster-node-timeout-seconds", "4", "--session-idle-timeout", "0"]
    a, b, c = (start_node(launcher=launcher, cluster_id=cluster_id, node_name=name, env=rbac_env(store_uri=uri), args=args)
               for name in ("node-a", "node-b", "node-c"))
    members = {"node-a", "node-b", "node-c"}
    assert eventually(check=lambda: all(alive_names(node=node) == members for node in (a, b, c)), timeout=30)
    watch = c.running.admin()

    def node_sessions():
        return {row["session_id"] for row in watch.rows(sql="SELECT session_id FROM hardcharger_sessions() WHERE auth_method = 'cluster'")}

    def cluster_check():
        return a.running.admin().rows(sql="SELECT * FROM hardcharger_cluster_check()")

    def gave_up():
        return [record for record in peer_log(a, "cluster: a node did not answer a cluster-wide statement")
                if record.get("node") == "node-c" and "no answer for" in record.get("error", "")]

    def ended_on_c():
        return {record.get("session_id") for record in peer_log(a, "cluster: a session let go of while a node was silent was ended on it")
                if record.get("node") == "node-c"}

    def forgotten():
        return [record.get("sessions") for record in peer_log(a, "cluster: a node left with sessions this node had let go of on it; nothing is left to end")
                if record.get("node") == "node-c"]

    cluster_check()
    # Membership and exchange discovery use HTTP. Give node-b its own SQL link
    # to node-c so ending node-a's session also proves another owner's survives.
    from_a = node_sessions()
    assert from_a
    b.running.admin().rows(sql="SELECT * FROM hardcharger_cluster_check()")
    before = node_sessions()
    from_b = before - from_a
    assert from_b and from_a < before, (from_a, before)
    with frozen(node=c):
        cluster_check()  # asked while node-c has not missed its heartbeats yet, and given up
        assert len(gave_up()) == 1, peer_log(a, "cluster: a node did not answer a cluster-wide statement")
        time.sleep(3)
        assert not ended_on_c()
    # node-c's next heartbeat, node-a's next read of the store, and the turn after it.
    assert eventually(check=lambda: len(ended_on_c()) == 1, timeout=8), a.members()
    assert ended_on_c() < before and not (ended_on_c() & node_sessions())
    assert ended_on_c() <= from_a and from_b <= node_sessions()

    # Silent again with a session let go of, node-c leaves the membership.
    assert eventually(check=lambda: alive_names(node=a) == members, timeout=20)
    cluster_check()
    with frozen(node=c):
        cluster_check()
        assert len(gave_up()) == 2
        # A row is taken out when its last heartbeat is five minutes old (looked for every
        # 5 heartbeats): the row's clock is moved instead of waiting for that.
        with psycopg.connect(conninfo=uri) as pg:
            pg.execute(query="UPDATE hardcharger_cluster.members SET heartbeat_at = now() - interval '6 minutes' "
                             "WHERE cluster_id = %s AND node_name = 'node-c'", params=(cluster_id,))
        assert eventually(check=lambda: a.member("node-c") is None, timeout=45), a.members()
        assert eventually(check=lambda: forgotten() == ["1"], timeout=5), forgotten()
        assert len(ended_on_c()) == 1  # and nothing was asked of it



@pytest.mark.services
def test_a_stopped_member_is_gone_then_forgotten_and_a_restart_under_its_name_replaces_it(launcher, pg_store):
    """With a membership store, every start of a node is a new instance. A node that stops is
    listed as gone, and forgotten five minutes after its last heartbeat; one that starts again
    under its name (a cluster restarted, or its workers going 3 -> 2 -> 3) is listed once, as
    the new start, never beside its earlier ones."""
    import psycopg
    cluster_id = str(uuid.uuid4())
    uri = pg_store.new_database()

    def start(name):
        return start_node(launcher=launcher, cluster_id=cluster_id, node_name=name, env=rbac_env(store_uri=uri))

    def listed(name):
        return [m["state"] for m in a.members() if m["node_name"] == name]

    def stored(name):
        with psycopg.connect(conninfo=uri) as pg:
            return pg.execute(query="SELECT instance_id::text, state FROM hardcharger_cluster.members "
                                    "WHERE cluster_id = %s AND node_name = %s", params=(cluster_id, name)).fetchall()

    a, b = start("node-a"), start("node-b")
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}, timeout=30)
    assert len(stored("node-b")) == 1
    instances = {stored("node-b")[0][0]}
    b.stop()
    assert eventually(check=lambda: listed("node-b") == ["gone"], timeout=20), a.members()
    for _ in range(2):
        b = start("node-b")
        assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}, timeout=30)
        # The new start's row only: its earlier ones go as it joins (its first heartbeat).
        assert eventually(check=lambda: len(stored("node-b")) == 1, timeout=10), stored("node-b")
        (instance, state), = stored("node-b")
        assert instance not in instances and state == "ready", (instance, state, instances)
        instances.add(instance)
        # node-a's view: what it read from the store at its own last heartbeat.
        assert eventually(check=lambda: listed("node-b") == ["ready"], timeout=10), a.members()
        b.stop()
        assert eventually(check=lambda: listed("node-b") == ["gone"], timeout=20), a.members()
    # Gone, it stays listed for diagnosis until its last heartbeat is five minutes old (looked for
    # every 5 heartbeats): the row's clock is moved instead of waiting for that.
    time.sleep(3)
    assert listed("node-b") == ["gone"]
    with psycopg.connect(conninfo=uri) as pg:
        pg.execute(query="UPDATE hardcharger_cluster.members SET heartbeat_at = now() - interval '6 minutes' "
                         "WHERE cluster_id = %s AND node_name = 'node-b'", params=(cluster_id,))
    assert eventually(check=lambda: listed("node-b") == [] and stored("node-b") == [], timeout=20), \
        (a.members(), stored("node-b"))
    assert listed("node-a") == ["ready"]

def test_a_long_cluster_wide_statement_does_not_make_the_peers_look_dead(launcher):
    """A node goes on hearing its peers while it asks them something that takes long (an
    administrator's cluster-wide statement that runs for more than five heartbeats on every
    node), and goes on asking them other things: the heartbeat's poll has a link of its own,
    and a question takes one of its own when the kept one is busy. (Both waited for the one
    link the statement held: every peer missed its heartbeats in this node's eyes, so its
    statements were planned for one node, and a second cluster-wide question, a cancel sent
    to every node among them, was answered when the first had ended.)"""
    nodes = three_nodes_with_a_node_timeout(launcher=launcher, node_timeout=4)
    a = nodes["node-a"]
    slow = "SELECT count(*) AS n FROM range({rows}) r(i) WHERE i % 7 = 3"
    # About 15 s on every node at once, from what a fifteenth of it takes on one.
    began = time.monotonic()
    a.running.admin().rows(sql=slow.format(rows=1_000_000_000))
    rows = int(1_000_000_000 * 15 / max(time.monotonic() - began, 0.05))
    done = {}

    def ask_all():
        try:
            done["rows"] = a.running.admin().rows(
                sql=f"SELECT node_name, node_error FROM hardcharger_cluster_query('{slow.format(rows=rows)}') ORDER BY node_name")
        except Exception as error:  # noqa: BLE001 (shown below)
            done["rows"] = error

    thread = threading.Thread(target=ask_all, daemon=True)
    began = time.monotonic()
    thread.start()
    short = []
    while thread.is_alive() and time.monotonic() - began < 120:
        assert alive_names(a) == set(nodes), f"{time.monotonic() - began:.1f} s into the cluster-wide statement"
        asked = time.monotonic()
        rows = a.running.admin().rows(sql="SELECT node_name, node_error, one FROM hardcharger_cluster_query('SELECT 1 AS one') ORDER BY node_name")
        if thread.is_alive():
            assert rows == [{"node_name": name, "node_error": None, "one": 1} for name in sorted(nodes)], rows
            short.append(time.monotonic() - asked)
        time.sleep(0.5)
    took = time.monotonic() - began
    thread.join(timeout=5)
    assert done.get("rows") == [{"node_name": name, "node_error": None} for name in sorted(nodes)], done
    assert took > 8, f"the statement took {took:.1f} s: too short to outlast five heartbeats and show anything"
    assert len(short) >= 4 and max(short) < 3 * max(1.0, TIMEOUT_SCALE), short


@posix_only
def test_a_statement_that_waits_for_a_frozen_node_can_be_cancelled(launcher):
    """Cancelling a statement whose reader waits for a frozen node ends it in a few seconds,
    long before the node timeout (ten minutes here) would."""
    nodes = three_nodes_with_a_node_timeout(launcher=launcher, node_timeout=600)
    reader, statement_id = start_waiting(nodes=nodes)
    with frozen(node=nodes["node-c"]):
        time.sleep(1)
        began = time.monotonic()
        cancelled = reader.http.post(url=f"{reader.url}/statements/{statement_id}/cancel", headers=reader.headers(),
                                     timeout=15 * max(1.0, TIMEOUT_SCALE))
        assert cancelled.status_code in (200, 202, 204), cancelled.text
        done = reader.wait_done(statement_id=statement_id, timeout=12 * max(1.0, TIMEOUT_SCALE))
        seconds = time.monotonic() - began
    assert done["state"] == "cancelled", done
    assert seconds < 12 * max(1.0, TIMEOUT_SCALE), seconds


def test_a_node_that_is_killed_in_the_middle_of_its_rows_fails_the_statement_at_once(launcher):
    """A killed node's sockets close, and its reader sees that without asking: the statement
    fails naming the node well within the node timeout (ten minutes here)."""
    nodes = three_nodes_with_a_node_timeout(launcher=launcher, node_timeout=600)
    reader, statement_id = start_waiting(nodes=nodes)
    nodes["node-c"].running.process.kill()
    done = reader.wait_done(statement_id=statement_id, timeout=15 * max(1.0, TIMEOUT_SCALE))
    assert done["state"] == "failed", done
    assert "fragment: reading node node-c's rows failed" in done["error"]["detail"], done


@pytest.mark.parametrize(argnames="kind", argvalues=["fragments", "fragments over TLS"])
def test_a_node_that_computes_for_longer_than_the_node_timeout_is_waited_for(launcher, pki, kind):
    """A node that sends nothing for several node timeouts because it is still computing (an
    aggregate before its first row) is not given up: it answers on its cluster port all the
    while (with node certificates too), and the statement gets its rows."""
    node_timeout = 2
    rows = 25_000_000  # about 10 s before a node's one row
    nodes = three_nodes_with_a_node_timeout(launcher=launcher, node_timeout=node_timeout,
                                            pki=pki if kind.endswith("TLS") else None)
    reader = nodes["node-a"].running.admin()
    reader.execute(sql="SET hardcharger.distribution='off'")
    producer = f"SELECT count(*) AS x FROM range({rows}) WHERE {SLOW_ROW}"
    began = time.monotonic()
    sql = f"SELECT count(*) AS n, sum(x) AS total FROM hardcharger_cluster_fragments($f${producer}$f$, 'node-a,node-b,node-c')"
    assert reader.rows(sql=sql) == [{"n": 3, "total": 3 * rows}]
    seconds = time.monotonic() - began
    assert seconds >= 3 * node_timeout, f"the nodes answered after {seconds:.1f} s: too soon to prove anything"
