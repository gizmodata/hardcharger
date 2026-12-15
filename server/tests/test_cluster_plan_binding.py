"""A statement in a cluster is bound twice: once as its caller to be planned across the nodes,
then to run. What the first of the two must not do: the work of a function of this server
that answers when it is bound (it would be done twice), and anything of a statement the
session's own checks refuse before a statement is bound (it would be done at all). The planner
also binds SQL it writes for a stage, to learn the stage's columns: that starts no stage."""

import socket
import threading
import uuid

import duckdb
import pytest

import cluster_harness as h
from conftest import free_port

NODES = "node-a,node-b"
# A fragment (always one SELECT) that leaves a trace on every node it runs on: it moves the node's sequence.
WRITES = f"hardcharger_cluster_fragments('SELECT nextval(''once'') AS n', '{NODES}')"
REASON = "it calls hardcharger_cluster_fragments(), which answers on the node that is asked"


@pytest.fixture
def pair(launcher):
    """Two nodes that count their statements (hardcharger_metrics())."""
    cluster_id = str(uuid.uuid4())
    names = ["node-a", "node-b"]
    ports = [free_port() for _ in names]
    nodes = [h.start_node(launcher, cluster_id=cluster_id, node_name=name, pki=None, cluster_port=ports[i],
                          peers=[f"http://127.0.0.1:{port}" for port in ports if port != ports[i]], env=None,
                          args=["--memory-limit", "1GiB", "--init-sql-commands", "SET threads=2",
                                "--enable-metrics", "--metrics-port", "0"])
             for i, name in enumerate(names)]
    assert h.eventually(check=lambda: all(h.alive_names(node) == set(names) for node in nodes), timeout=30)
    return [node.running for node in nodes]


def test_a_function_of_the_server_answers_once_for_a_statement_that_is_planned(pair):
    a, b = (running.admin() for running in pair)
    for session in (a, b):
        session.execute(sql="CREATE SEQUENCE once")
    a.execute(sql=f"CREATE MACRO writes() AS TABLE SELECT * FROM {WRITES}")

    counters = [running.admin() for running in pair]  # in the default mode, whatever `a` is set to

    def written() -> list[int]:
        return [session.scalar(sql="SELECT coalesce(last_value, 0) FROM duckdb_sequences() WHERE sequence_name = 'once'")
                for session in counters]

    # Whatever making the macro did (DuckDB binds its body), the count starts from here.
    expected = written()[0]
    assert written() == [expected, expected]
    for mode in ("off", "auto"):
        a.execute(sql=f"SET hardcharger.distribution = '{mode}'")
        # Named in the statement, and behind a macro, where only binding finds it.
        for statement in (f"SELECT * FROM {WRITES}", "SELECT * FROM writes()", f"SELECT count(*) FROM (SELECT * FROM {WRITES})"):
            a.rows(sql=statement)
            expected += 1
            assert written() == [expected, expected], (mode, statement)
        # Explained, it is planned and never run.
        plan = h.explain(a, f"SELECT * FROM {WRITES}")
        assert plan["eligible"] == "false" and (mode == "off" or plan["reason"] == REASON), plan
        assert written() == [expected, expected], mode
    # Where the mode says the cluster or nothing, nothing: refused, and not run for it.
    for mode, says in (("force", REASON), ("cluster", "this statement stays on one node")):
        a.execute(sql=f"SET hardcharger.distribution = '{mode}'")
        for statement in (f"SELECT * FROM {WRITES}", "SELECT * FROM writes()"):
            assert says in a.error(sql=statement)["detail"], (mode, statement)
        assert written() == [expected, expected], mode


class Listener:
    """A port on this machine that counts who connects to it, and answers nothing."""

    def __init__(self):
        self.sock = socket.socket(family=socket.AF_INET, type=socket.SOCK_STREAM)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(16)
        self.sock.settimeout(0.2)
        self.port = self.sock.getsockname()[1]
        self.connections = 0
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._accept, daemon=True)
        self._thread.start()

    def _accept(self):
        while not self._stop.is_set():
            try:
                connection, _ = self.sock.accept()
            except TimeoutError:
                continue
            except OSError:
                return
            self.connections += 1
            connection.close()

    def close(self):
        self._stop.set()
        self._thread.join(timeout=5)
        self.sock.close()


def test_a_statement_its_session_may_not_bind_is_refused_before_it_is_planned(pair):
    running = pair[0]
    user = running.as_role(role="user", subject="pat")
    counter = running.admin()

    def failed() -> float:
        return counter.scalar(sql="SELECT value FROM hardcharger_metrics() WHERE name = 'hardcharger_statements_total' "
                                  "AND labels::VARCHAR LIKE '%error%'")

    listener = Listener()
    try:
        reads = f"SELECT count(*) FROM read_parquet('http://127.0.0.1:{listener.port}/rows.parquet')"
        asks = "SELECT count(*) FROM hardcharger_cluster_members()"
        refusals = {}
        for mode in ("off", "auto", "cluster", "force"):
            user.execute(sql=f"SET hardcharger.distribution = '{mode}'")
            for statement in (reads, asks):
                for text in (statement, "EXPLAIN DISTRIBUTED " + statement):
                    before = failed()
                    error = user.error(sql=text)
                    assert error["code"] == "permission_denied", (mode, text, error)
                    # The refusal one node gives, whatever the mode, and counted as there.
                    assert refusals.setdefault(statement, error["detail"]) == error["detail"], (mode, text)
                    assert text != statement or failed() - before == 1, (mode, text)
        assert "READ HTTP" in refusals[reads] and "the table function hardcharger_cluster_members" in refusals[asks], refusals
        assert listener.connections == 0, "a refused statement was bound: the server went to the address it names"
        # The same statement from the administrator is bound, and the server does go there.
        admin = running.admin()
        admin.execute(sql="SET hardcharger.distribution = 'force'")
        assert admin.error(sql=reads)
        assert listener.connections > 0
    finally:
        listener.close()


@pytest.mark.test_hooks
def test_collated_set_inputs_stay_on_one_node(launcher, tmp_path):
    """A collation can live only on the right input. A gather strips it from
    Arrow's VARCHAR and changes which pairs of rows DuckDB compares equal."""
    h.assert_test_hooks()
    cluster = h.start_cluster(launcher=launcher, count=3, threads=2, memory="1GiB", env_for=lambda name: h.PLAN_AS_LARGE)
    with duckdb.connect() as writer:
        for part in range(6):
            writer.execute(query=f"""
                COPY (SELECT i, i % 11 AS g, i % 31 AS n,
                             CASE WHEN i % 17 <> 0 THEN repeat('A' || (i % 13)::VARCHAR, 12) END AS s,
                             CASE WHEN i % 19 <> 0 THEN DATE '2024-01-01' + (i % 137)::INT END AS t
                      FROM range({part * 24000}, {(part + 1) * 24000}) AS x(i))
                TO '{tmp_path / f"part-{part}.parquet"}' (FORMAT parquet)
            """)
    source = f"read_parquet('{tmp_path / '*.parquet'}')"
    session = cluster.coordinator.running.admin()
    try:
        session.execute(sql="SET hardcharger.race_delay_ms=-1; SET hardcharger.ndv_background=false")
        for op in ("EXCEPT", "EXCEPT ALL", "INTERSECT", "INTERSECT ALL", "UNION", "UNION ALL"):
            for distinct in ("DISTINCT ", ""):
                left = f"SELECT {distinct}s,t FROM {source} WHERE i%3<>2"
                right = f"SELECT {distinct}lower(s) COLLATE nocase,t FROM {source} WHERE i%3=2 AND g<3 AND n>5"
                sql = f"SELECT count(*) AS n FROM (({left}) {op} ({right}))"
                session.execute(sql="SET hardcharger.distribution='off'")
                expected = session.scalar(sql=sql)
                session.execute(sql="SET hardcharger.distribution='auto'")
                plan = h.explain(session=session, sql=sql)
                assert session.scalar(sql=sql) == expected, (op, distinct)
                assert plan["eligible"] == "false" and "collation" in plan["reason"], (op, distinct)
                session.execute(sql="SET hardcharger.distribution='force'")
                assert "collation" in session.error(sql=sql)["detail"], (op, distinct)
    finally:
        session.close()


@pytest.mark.test_hooks
def test_planning_starts_no_stage_and_a_run_starts_each_stage_once(launcher, tmp_path):
    """A scalar subquery over the files: its aggregate is computed on the nodes, gathered and finished on the
    asking node, and the one row is sent to every node for the outer query. The stage that sends it is bound
    when the statement is planned (the nodes' stage that reads it must name its columns), and it reads the
    gathered stage."""
    h.assert_test_hooks()
    cluster = h.start_cluster(launcher, count=3, threads=2, memory="1GiB", args=["--print-queries", "true"],
                              env_for=lambda name: h.PLAN_AS_LARGE)  # 600,000 rows, placed as many more would be
    directory = tmp_path / "rows"
    directory.mkdir()
    writer = duckdb.connect()
    for f in range(6):
        writer.execute(f"COPY (SELECT range AS i, range % 7 AS g FROM range({f * 100_000}, {(f + 1) * 100_000})) "
                       f"TO '{directory / f'part-{f}.parquet'}' (FORMAT parquet)")
    files = str(directory / "*.parquet")
    session = cluster.coordinator.running.admin()
    session.execute(sql="SET hardcharger.race_delay_ms = -1")
    session.execute(sql="SET hardcharger.ndv_estimates = false")  # no sketch is asked of the nodes while planning
    session.execute(sql="SET hardcharger.exchange_bloom = false")
    sql = (f"SELECT g, count(*) AS n FROM read_parquet('{files}') "
           f"WHERE i > (SELECT avg(i) FROM read_parquet('{files}') WHERE g <> 3) GROUP BY g ORDER BY g")
    session.execute(sql="SET hardcharger.distribution = 'off'")
    expected = session.rows(sql=sql)
    session.execute(sql="SET hardcharger.distribution = 'force'")
    workers = cluster.nodes[1:]

    def statements() -> list[list[str]]:
        """What each node other than the asking one was sent to run, so far (its query log)."""
        return [[record["sql"] for record in node.running.log_records() if record.get("message") == "statement" and "sql" in record]
                for node in workers]

    def stages(sent: list[str]) -> list[str]:
        """The stages among them: both of this statement's stages on the nodes read the files."""
        return [text for text in sent if "read_parquet(" in text]

    before = statements()
    plan = h.explain(session, sql)
    placement = plan["placement"].splitlines()
    assert "on every node -> gather" in placement[0] and "on the asking node, reads 0 -> broadcast" in placement[1], placement
    on_nodes = sum("on every node" in line for line in placement if line.startswith("stage "))
    assert on_nodes == 2, placement
    # Planned and explained, never run: no node was sent a stage, or anything but what planning
    # may ask of the cluster: the nodes' exchange endpoints when one isn't known yet (a slow
    # build's node may publish its endpoint after the cluster forms), on a peer connection that
    # may be new (its session setup and membership poll).
    lookups = {"SET SESSION arrow_output_version = '1.5'",
               "SELECT * FROM hardcharger_cluster_members() WHERE this_node",
               "SELECT node, endpoint FROM hardcharger_cluster_exchange_endpoint()"}
    planned = statements()
    assert [[text for text in sent[len(seen):] if text not in lookups] for sent, seen in zip(planned, before)] == [[], []], \
        [sent[len(seen):] for sent, seen in zip(planned, before)]
    assert session.rows(sql=sql) == expected
    # Run (and planned again for it): each node ran each of the two stages on the nodes once.
    ran = [stages(sent[len(seen):]) for sent, seen in zip(statements(), planned)]
    assert [len(sent) for sent in ran] == [on_nodes, on_nodes], ran
    assert all(len(set(sent)) == on_nodes for sent in ran), ran


VOLATILE = {
    "nextval": "SELECT count(DISTINCT v) AS d, count(*) AS n FROM (SELECT nextval('ids') AS v, i FROM read_parquet('{files}'))",
    "a macro of nextval": "SELECT count(DISTINCT v) AS d, count(*) AS n FROM (SELECT next_id() AS v, i FROM read_parquet('{files}'))",
    "random": "SELECT count(*) AS d, count(*) AS n FROM read_parquet('{files}') WHERE random() < 2",
    "uuid": "SELECT count(DISTINCT uuid()) AS d, count(*) AS n FROM read_parquet('{files}')",
}


def test_a_statement_that_calls_a_volatile_function_runs_on_one_node(launcher, tmp_path):
    """nextval (directly or in a macro), random and uuid are called once per row by the one node that runs
    the statement: every value of a sequence once, no other node's sequence moved. Under force such a
    statement is refused, naming the function. now() and the like answer one value per statement wherever
    the statement runs, and a statement that calls them is still planned across the nodes."""
    cluster = h.start_cluster(launcher, count=3, threads=2, memory="1GiB", env_for=lambda name: h.PLAN_AS_LARGE)
    try:
        directory = tmp_path / "rows"
        directory.mkdir()
        writer = duckdb.connect()
        for f in range(6):
            writer.execute(f"COPY (SELECT range AS i, range % 7 AS g FROM range({f * 4000}, {(f + 1) * 4000})) "
                           f"TO '{directory / f'part-{f}.parquet'}' (FORMAT parquet)")
        files = str(directory / "*.parquet")
        session = cluster.coordinator.running.admin()
        session.execute(sql="SET hardcharger.race_delay_ms = -1")
        # The same sequence on every node: a node other than the asking one that called nextval would answer.
        for node in cluster.nodes:
            node.running.admin().execute(sql="CREATE SEQUENCE ids")
        session.execute(sql="CREATE MACRO next_id() AS nextval('ids')")
        calls = 0
        for name, template in VOLATILE.items():
            sql = template.format(files=files)
            plan = h.explain(session, sql)
            called = "nextval" if "nextval" in name else name
            assert plan["eligible"] == "false" and f"calls a volatile function ({called})" in plan["reason"], (name, plan)
            for mode in ("off", "auto"):
                session.execute(sql=f"SET hardcharger.distribution = '{mode}'")
                assert session.rows(sql=sql) == [{"d": 24000, "n": 24000}], (name, mode)
                calls += 24000 if "nextval" in name else 0
            session.execute(sql="SET hardcharger.distribution = 'force'")
            # Force does not put it on the nodes: still not eligible, and refused, naming the function.
            forced = h.explain(session, sql)
            assert forced["eligible"] == "false" and f"calls a volatile function ({called})" in forced["reason"], (name, forced)
            error = session.error(sql=sql)
            assert f"calls a volatile function ({called})" in error["detail"], (name, error)
            session.execute(sql="SET hardcharger.distribution = 'auto'")
        # Raced (one node against the cluster, both at once): the cluster's side is never planned, and the
        # one node calls nextval once per row.
        session.execute(sql="SET hardcharger.race_delay_ms = 0")
        for name in ("nextval", "a macro of nextval"):
            assert session.rows(sql=VOLATILE[name].format(files=files)) == [{"d": 24000, "n": 24000}], name
            calls += 24000
        # The asking node's sequence gave every value once; no other node's moved.
        assert session.scalar(sql="SELECT nextval('ids')") == calls + 1
        for node in cluster.nodes[1:]:
            assert node.running.admin().scalar(sql="SELECT nextval('ids')") == 1, node
        # One value per statement, wherever it runs.
        sql = (f"SELECT count(DISTINCT now()) AS a, count(DISTINCT current_timestamp) AS b, count(DISTINCT current_date) AS c, "
               f"count(*) AS n FROM read_parquet('{files}')")
        # (Forced: at 24,000 rows the cost rule alone would keep it on one node.)
        session.execute(sql="SET hardcharger.distribution = 'force'")
        assert h.explain(session, sql)["eligible"] == "true"
        assert session.rows(sql=sql) == [{"a": 1, "b": 1, "c": 1, "n": 24000}]
    finally:
        cluster.stop()
