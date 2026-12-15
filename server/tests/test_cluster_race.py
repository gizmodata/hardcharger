"""The race of one node against the cluster (hardcharger.race_delay_ms): the cluster winning
with the same answer, the statement after it, a lost race that costs the winner nothing,
what the race leaves alone (a transaction, session state) and a result too big to hold."""

import csv
import io
import json
import subprocess
import sys
import time
import uuid
from contextlib import ExitStack, contextmanager

import duckdb
import httpx
import pytest

from chargewire_client import ARROW_STREAM, read_table
import cluster_harness as h
from conftest import TIMEOUT_SCALE, free_port
from test_cluster import alive_names, eventually, member_token, pki, start_node, two_nodes  # noqa: F401 (pki is a fixture)
from test_cluster_distributed import make_data
from test_cluster_regressions import aggregate_cluster
from test_cluster_tpcds import assert_same_result, run_query

HEAVY = "sum(length(md5(i::VARCHAR)))"


@contextmanager
def blocked_peer(*, launcher, pki, tmp_path):
    _, a, b = two_nodes(
        launcher=launcher, pki=pki,
        args_a=["--enable-instrumentation", "--instrumentation-db-path", str(object=tmp_path / "monitor.duckdb")],
        env={"HARDCHARGER_MEMORY_LIMIT": "2GiB", "HARDCHARGER_INIT_SQL_COMMANDS": "SET threads = 2"},
    )
    assert eventually(check=lambda: alive_names(node=a) == alive_names(node=b) == {"node-a", "node-b"})
    worker_path = f"{b.cluster_url}/hardcharger/cluster/v1/admission"
    coordinator_path = f"{a.cluster_url}/hardcharger/cluster/v1/admission"
    attempt = str(object=uuid.uuid4())

    def member_http(*, node):
        token = member_token(cluster_id=node.cluster_id, node_name=node.node_name, bound_to=node.identity)
        return httpx.Client(verify=pki.context(identity=node.identity), headers={"Authorization": f"Bearer {token}"})

    with member_http(node=a) as from_a, member_http(node=b) as from_b:
        def wait_reason(*, coordinator=False):
            # Probe B for one slot behind the contender, or A for its whole
            # memory budget. Release every probe, including a granted one.
            requester, target, slots = (from_b, coordinator_path, 7) if coordinator else (from_a, worker_path, 1)
            probe = str(object=uuid.uuid4())
            try:
                response = requester.post(url=f"{target}/acquire/{probe}/{slots}")
                if response.status_code == 200:
                    return None
                assert response.status_code == 202
                return response.headers["Hardcharger-Admission-Wait"]
            finally:
                assert requester.post(url=f"{target}/release/{probe}/0").status_code == 200

        # Hold the worker's memory reservation. No user settings changed yet.
        assert from_a.post(url=f"{worker_path}/acquire/{attempt}/7").status_code == 200
        try:
            assert wait_reason() == "memory:0"
            yield a.running, wait_reason
        finally:
            assert from_a.post(url=f"{worker_path}/release/{attempt}/0").status_code == 200


def race_sql(*, tmp_path):
    # The one-node run needs to outlast the default head start. Every result
    # has 64 characters, so the reference answer is independent of the hash.
    files = heavy_files(tmp_path=tmp_path, files=6, rows=1_000_000)
    return f"SELECT sum(length(sha256(sha256(sha256(sha256(i::VARCHAR)))))) AS n FROM read_parquet('{files}')"


def live_race(*, monitor, statement):
    rows = monitor.rows(sql=f"SELECT status, distribution FROM hardcharger_live_queries() "
                            f"WHERE statement_id = '{statement}'")
    assert len(rows) == 1
    return rows[0]["status"], json.loads(s=rows[0]["distribution"] or "{}")


@pytest.mark.serial
@pytest.mark.native_speed
def test_auto_wait_belongs_to_the_contender_that_is_blocked(launcher, pki, tmp_path):
    sql = race_sql(tmp_path=tmp_path)

    def submitted(text):
        return client.submit(sql=text, headers={"Prefer": "respond-async"}).json()["statement_id"]

    with blocked_peer(launcher=launcher, pki=pki, tmp_path=tmp_path) as (server, wait_reason):
        client, monitor = server.admin(), server.admin()
        assert explain(client=client, sql=sql)["race"].startswith("one node first")
        assert wait_reason(coordinator=True) is None
        statement = submitted(text=sql)
        assert eventually(check=lambda: wait_reason() == "fifo:1")
        # Nodes are reserved in name order. The contender has A's grant
        # already while it waits at B, even though no fragment has started.
        assert wait_reason(coordinator=True) == "memory:0"
        status, distribution = live_race(monitor=monitor, statement=statement)
        doc = client.status(statement_id=statement)
        assert status == "executing" and doc["state"] == "running"
        assert "admission" not in distribution and "admission" not in (doc.get("distribution") or {})
        result = client.wait_done(statement_id=statement)
        assert result["state"] == "succeeded"
        race = result["distribution"]
        assert race["winner"] == "one node" and race["cluster_side"] == "running"
        assert "admission" not in race
        # Before fetching the winning result or closing anything, the loser
        # must give back A's grant and remove its queued request from B.
        assert eventually(check=lambda: wait_reason() == "memory:0" and wait_reason(coordinator=True) is None)
        assert read_table(content=client.result(statement_id=statement).content).to_pylist() == [{"n": 384_000_000}]
        status, distribution = live_race(monitor=monitor, statement=statement)
        assert status == "success" and distribution["winner"] == "one node"
        assert "admission" not in distribution
        winner = statement

        # Still in auto, cap the race size to exercise a direct distributed
        # plan. With no local contender the same wait now blocks the user.
        client.execute(sql="SET hardcharger.race_max_rows = 1")
        statement = submitted(text=sql + " /* direct */")
        assert eventually(check=lambda: (client.status(statement_id=statement).get("distribution") or {}).get("admission"))
        blocked = client.status(statement_id=statement)["distribution"]
        assert blocked["state"] == "queued" and blocked["admission"]["resource"] == "memory"
        status, distribution = live_race(monitor=monitor, statement=statement)
        assert status == "queued" and distribution["admission"]["node"] == "node-b"
        assert distribution["admission"] == blocked["admission"]
    result = client.wait_done(statement_id=statement)
    assert result["state"] == "succeeded"
    assert "admission" not in result["distribution"]
    assert read_table(content=client.result(statement_id=statement).content).to_pylist() == [{"n": 384_000_000}]
    status, distribution = live_race(monitor=monitor, statement=statement)
    assert status == "success" and "admission" not in distribution

    # History is written asynchronously. The local winner must survive there
    # too, and neither completed statement should still look blocked.
    def history_ready():
        rows = monitor.rows(sql="SELECT statement_id, distribution FROM _hardcharger_instr.main.execution_details "
                                "WHERE statement_id IN (?, ?) AND status = 'success'",
                            parameters=[winner, statement])
        if len(rows) != 2:
            return False
        saved = {row["statement_id"]: json.loads(s=row["distribution"] or "{}") for row in rows}
        return (saved[winner].get("winner") == "one node" and bool(saved[statement])
                and all("admission" not in record for record in saved.values()))

    assert eventually(check=history_ready)


@pytest.mark.serial
@pytest.mark.native_speed
@pytest.mark.pty
def test_cli_progress_reports_the_winner_and_a_statement_wait(launcher, pki, tmp_path):
    import pexpect
    from test_client_cli import binary, client_env, conn_args

    sql = race_sql(tmp_path=tmp_path)
    def cli(text):
        child = pexpect.spawn(command=binary(), args=[*conn_args(server=server), "-c", text],
                              env=client_env(server=server, home=tmp_path), encoding="utf-8", timeout=30 * TIMEOUT_SCALE)
        stack.callback(child.close)
        return child

    with ExitStack() as stack:
        with blocked_peer(launcher=launcher, pki=pki, tmp_path=tmp_path) as (server, _):
            raced = cli(text=sql)
            raced.expect(pattern=pexpect.EOF)
            assert "Waiting for" not in raced.before
            assert "This node answered first" in raced.before
            assert "0/1 tasks complete" not in raced.before
            assert "384000000" in raced.before
            # The same blocked peer now prevents the whole statement from running.
            waiting = cli(text="SET hardcharger.race_max_rows=1; " + sql)
            waiting.expect_exact(pattern_list="Waiting for memory on node-b")
        waiting.expect(pattern=pexpect.EOF)
        assert "384000000" in waiting.before
    assert raced.exitstatus == waiting.exitstatus == 0


def explain(client, sql):
    return {r["item"]: r["value"] for r in client.rows(sql="EXPLAIN DISTRIBUTED " + sql)}


def uneven_cluster(launcher, tmp_path, count=3):
    """n0, the node the client asks, has one thread and the others four: the cluster beats
    one node on a CPU-heavy aggregate (n0's own share alone is a third of the work)."""
    ports = [free_port() for _ in range(count)]
    cid = str(uuid.uuid4())
    observe = ["--enable-instrumentation", "--instrumentation-db-path", str(object=tmp_path / "monitor.duckdb")]
    nodes = [start_node(launcher=launcher, cluster_id=cid, node_name=f"n{i}", cluster_port=port,
                        peers=[f"http://127.0.0.1:{p}" for p in ports if p != port],
                        args=["--init-sql-commands", f"SET threads={1 if i == 0 else 4}", *(observe if i == 0 else [])])
             for i, port in enumerate(ports)]
    assert eventually(check=lambda: all(len(alive_names(node=node)) == count for node in nodes))
    return nodes


@pytest.fixture
def uneven(launcher, tmp_path):
    nodes = uneven_cluster(launcher=launcher, tmp_path=tmp_path)
    client = nodes[0].running.admin()
    yield nodes, client
    client.close()
    client.client.close()


@pytest.fixture
def three(launcher):
    nodes = aggregate_cluster(launcher=launcher, count=3)
    client = nodes[0].running.admin()
    yield nodes, client
    client.close()
    client.client.close()


def heavy_files(tmp_path, files=6, rows=1500000):
    d = tmp_path / "heavy"
    d.mkdir()
    con = duckdb.connect()
    for f in range(files):
        con.execute(f"COPY (SELECT range AS i, range % 5 AS g FROM range({f * rows}, {(f + 1) * rows})) "
                    f"TO '{d / f'part-{f}.parquet'}' (FORMAT parquet)")
    return str(d / "*.parquet")


# The tests' data is small: every race here starts the cluster's side at any size (by default
# only statements estimated above a million rows race).


def one_node(client, sql):
    client.execute(sql="SET hardcharger.distribution='off'")
    expected, _ = run_query(session=client, sql=sql)
    return expected


def test_the_cluster_wins_the_race_with_the_one_node_answer(uneven, tmp_path):
    _, client = uneven
    files = heavy_files(tmp_path)
    won = 0
    for attempt in range(3):
        sql = f"SELECT g, count(*) AS n, {HEAVY} AS h FROM read_parquet('{files}') GROUP BY g ORDER BY g /* {attempt} */"
        expected = one_node(client, sql)
        client.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=0; SET hardcharger.race_min_rows=0")
        actual, document = run_query(session=client, sql=sql)
        assert_same_result(expected=expected, actual=actual)
        race = document["distribution"]
        # The race is the statement's whole plan, and it finished.
        assert race["plan"] == "race" and race["state"] == "succeeded", race
        assert "admission" not in race
        status, recorded = live_race(monitor=client, statement=document["statement_id"])
        assert status == "success" and recorded["winner"] == race["winner"]
        assert "admission" not in recorded
        assert [f["race"] for f in race["fragments"]] == ["cluster"], race
        # The session's own run was interrupted, not the session: the next statement runs.
        assert client.scalar(sql="SELECT 42") == 42
        if race["winner"] != "cluster":
            continue
        won += 1
        assert race["fragments"][0]["won"] is True, race
        # Remembered: the same text is planned across the cluster at once, with the same rows.
        actual, document = run_query(session=client, sql=sql)
        assert_same_result(expected=expected, actual=actual)
        assert document["distribution"]["plan"] != "race", document
        break
    assert won, "the cluster never won the race on an aggregate a third of whose work is all n0 does"


@pytest.mark.test_hooks
def test_a_lost_race_does_not_wait_for_the_cluster_run_to_stop(held, tmp_path):
    h.assert_test_hooks()
    nodes, client = held
    held_dir = tmp_path / "hold_fragment_data"
    held_dir.mkdir()
    files = make_data(tmp_path=held_dir, files=6, rows=20000)
    # Fast on one node (DuckDB filters a's rows first); slow across the cluster, whose
    # fragments can't take the subquery's filter and exchange every row, and whose third node
    # starts its part HOLD_MS late (the held cluster): the cluster's side loses on any build,
    # sanitizers included, and is still running when the one-node answer comes.
    sql = (f"SELECT count(*) AS n FROM read_parquet('{files}') a, read_parquet('{files}') b "
           f"WHERE a.g = b.g AND hash(a.i, b.i) %% 1000 = 0 AND a.i < (SELECT 50) /* %s */")
    client.execute(sql="SET hardcharger.distribution='off'")
    alone = []
    for k in range(3):
        began = time.monotonic()
        expected, _ = run_query(session=client, sql=sql % f"off {k}")
        alone.append(time.monotonic() - began)
    client.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=0; SET hardcharger.race_min_rows=0")
    raced = []
    for k in range(3):
        began = time.monotonic()
        actual, document = run_query(session=client, sql=sql % f"race {k}")
        elapsed = time.monotonic() - began
        assert_same_result(expected=expected, actual=actual)
        race = document.get("distribution")
        if race:  # the cluster's side started, and lost while still running
            assert race["fragments"][0]["won"] is False, race
            assert race.get("cluster_side") == "running", ("precondition: the cluster's side had finished", race)
            raced.append((elapsed, race))
    assert raced, "the cluster's side never started at race_delay_ms=0"
    # The winner returns at its own pace: the cancelled run stops on the registry's thread.
    assert max(elapsed for elapsed, _ in raced) < max(alone) + 0.5 * TIMEOUT_SCALE, (raced, alone)
    assert all(race["winner"] == "one node" and race["state"] == "succeeded" for _, race in raced), raced
    # And it does stop: no stage left on any node.
    watchers = [node.running.admin() for node in nodes]
    try:
        assert eventually(check=lambda: all(
            w.scalar(sql="SELECT count(*) FROM hardcharger_cluster_stages()") == 0 for w in watchers))
    finally:
        for w in watchers:
            w.close()
            w.client.close()


# The third node starts its part of any statement naming hold_fragment_* this long after it is
# asked to (a test build's hook): a race's cluster side is still running when one node answers,
# however slow the build (sanitizers) makes the one-node run.
HOLD_MS = int(5000 * TIMEOUT_SCALE)


@pytest.fixture
def held(launcher):
    nodes = aggregate_cluster(launcher=launcher, count=3, env={"HARDCHARGER_TEST_HOLD_NODE": f"n2:{HOLD_MS}"})
    client = nodes[0].running.admin()
    yield nodes, client
    client.close()
    client.client.close()


def assert_one_node_outran_the_cluster(document):
    race = document["distribution"]
    assert race["plan"] == "race", document
    assert race["winner"] == "one node", document
    # The precondition: the cluster's side was still running when the one-node answer came.
    assert race["cluster_side"] == "running", ("precondition: the cluster's side had finished", document)


@pytest.mark.test_hooks
def test_a_local_win_over_a_running_cluster_side_races_again(held, tmp_path):
    h.assert_test_hooks()
    _, client = held
    held_dir = tmp_path / "hold_fragment_data"
    held_dir.mkdir()
    files = make_data(tmp_path=held_dir, files=6, rows=20000)
    sql = (f"SELECT count(*) AS n FROM read_parquet('{files}') a, read_parquet('{files}') b "
           "WHERE a.g = b.g AND hash(a.i, b.i) % 1000 = 0 AND a.i < (SELECT 50)")
    expected = one_node(client=client, sql=sql)
    client.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=1; SET hardcharger.race_min_rows=0")
    actual, document = run_query(session=client, sql=sql)
    assert_same_result(expected=expected, actual=actual)
    assert_one_node_outran_the_cluster(document)
    # The measured loser is not given the repeats: the same SQL races again, every time
    # (before, the repeat was planned distributed and ran several times slower).
    for _ in range(3):
        plan = explain(client=client, sql=sql)
        assert plan["race"].startswith("one node first"), (plan, document)
        actual, document = run_query(session=client, sql=sql)
        assert_same_result(expected=expected, actual=actual)
        assert_one_node_outran_the_cluster(document)


def test_the_race_leaves_an_open_transaction_alone(uneven, tmp_path):
    _, client = uneven
    files = heavy_files(tmp_path)
    client.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=0; SET hardcharger.race_min_rows=0")
    client.execute(sql="CREATE TABLE notes (x INTEGER)")
    sql = f"SELECT g, count(*) AS n, {HEAVY} AS h FROM read_parquet('{files}') WHERE g < 2 GROUP BY g ORDER BY g"
    client.execute(sql="BEGIN")
    client.execute(sql="INSERT INTO notes VALUES (1), (2), (3)")
    table, document = run_query(session=client, sql=sql)
    assert table.num_rows == 2
    # The transaction is whole: its rows, its next statement, its COMMIT.
    assert client.scalar(sql="SELECT count(*) FROM notes") == 3
    assert not document.get("distribution"), document  # neither raced nor distributed
    assert explain(client, sql)["race"] == "no"
    client.execute(sql="SET hardcharger.distribution='force'")
    assert "transaction is open" in client.error(sql=sql)["detail"]
    client.execute(sql="SET hardcharger.distribution='auto'")
    client.execute(sql="COMMIT")
    assert client.scalar(sql="SELECT count(*) FROM notes") == 3
    # Out of the transaction, the same statement races again.
    assert explain(client, sql)["race"].startswith("one node first")


def test_the_race_and_the_fragments_keep_to_a_session_like_a_fresh_one(uneven, tmp_path):
    nodes, client = uneven
    files = heavy_files(tmp_path)
    client.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=0; SET hardcharger.race_min_rows=0")
    plain = f"SELECT g, count(*) AS n, {HEAVY} AS h FROM read_parquet('{files}') GROUP BY g ORDER BY g"
    assert explain(client, plain)["race"].startswith("one node first")
    # USE is what the cluster's side is given too: the session still races.
    client.execute(sql=f"USE \"{client.scalar(sql='SELECT current_database()')}\".main")
    assert explain(client, plain)["race"].startswith("one node first")

    cases = [
        ("SET VARIABLE factor = 10",
         f"SELECT count(*) * getvariable('factor') AS n10, {HEAVY} AS h FROM read_parquet('{files}')"),
        ("SET TimeZone = 'Asia/Tokyo'",
         f"SELECT max(to_timestamp(i))::VARCHAR AS latest, count(*) AS n, {HEAVY} AS h FROM read_parquet('{files}')"),
        # The fragments too (before the race, auto's plan ran them without the variable).
        ("SET VARIABLE cutoff = 6000000",
         f"SELECT count(*) AS n, {HEAVY} AS h FROM read_parquet('{files}') WHERE i < getvariable('cutoff')"),
    ]
    for setup, sql in cases:
        session = nodes[0].running.admin()
        try:
            session.execute(sql=setup)
            expected = one_node(session, sql)
            for delay in ("0", "-1"):
                session.execute(sql=f"SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms={delay}; SET hardcharger.race_min_rows=0")
                actual, document = run_query(session=session, sql=sql + f" /* {delay} */")
                assert_same_result(expected=expected, actual=actual)
                assert not document.get("distribution"), (setup, document)
                assert explain(session, sql)["race"] == "no", setup
            session.execute(sql="SET hardcharger.distribution='force'")
            why = "session variables" if "VARIABLE" in setup else "session settings"
            assert why in session.error(sql=sql)["detail"]
            plan = explain(client=session, sql=sql)
            assert plan["would_distribute"] == "false" and why in plan["reason"], plan
            session.execute(sql="SET hardcharger.distribution='cluster'")
            assert "stays on one node" in session.error(sql=sql)["detail"]
        finally:
            session.close()
            session.client.close()

    # Temporary objects (a macro here), SET ROLE's stand-in: nothing races.
    session = nodes[0].running.admin()
    try:
        session.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=0; SET hardcharger.race_min_rows=0")
        assert explain(session, plain)["race"].startswith("one node first")
        session.execute(sql="CREATE TEMP MACRO twice(x) AS x * 2")
        assert explain(session, plain)["race"] == "no"
        session.execute(sql="DROP MACRO temp.main.twice")
        assert explain(session, plain)["race"].startswith("one node first")
        # A side effect would happen in both runs.
        session.execute(sql="CREATE SEQUENCE s")
        assert explain(session, f"SELECT nextval('s') AS v, count(*) AS n FROM read_parquet('{files}')")["race"] == "no"
    finally:
        session.close()
        session.client.close()


def test_session_state_is_checked_after_each_step_of_a_batch(three, tmp_path):
    _, client = three
    files = make_data(tmp_path=tmp_path, files=6, rows=10)
    # (Unset, the variable is NULL and the filter keeps every row: the statement still has rows
    # to share out, where `i < NULL` alone would be folded to nothing.)
    sql = f"SELECT count(*) AS n FROM read_parquet('{files}') WHERE coalesce(i < getvariable('cutoff'), true)"
    client.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=-1; SET hardcharger.race_min_rows=0")
    client.execute(sql=f"EXPLAIN DISTRIBUTED {sql}; SET VARIABLE cutoff=7")
    assert client.scalar(sql=sql) == 7
    client.execute(sql="SET hardcharger.distribution='force'")
    assert "session variables" in client.error(sql=sql)["detail"]
    client.execute(sql="RESET VARIABLE cutoff")
    assert explain(client=client, sql=sql)["would_distribute"] == "true"
    assert client.scalar(sql=sql) == 60


def rss_mib(pid):
    if sys.platform == "win32":  # no ps: tasklist's "Mem Usage" (the working set, "123,456 K")
        out = subprocess.run(["tasklist", "/FI", f"PID eq {pid}", "/FO", "CSV", "/NH"], capture_output=True, text=True,
                             check=True).stdout
        row = next(csv.reader(io.StringIO(out)))
        return int("".join(c for c in row[4] if c.isdigit())) // 1024
    return int(subprocess.run(["ps", "-o", "rss=", "-p", str(pid)], capture_output=True, text=True).stdout.strip()) // 1024


def test_a_raced_statement_streams_its_rows(three):
    nodes, client = three
    pid = nodes[0].running.process.pid
    # ~700 MiB of Arrow: a bounded SELECT (it has a LIMIT) that is anything but small.
    sql = "SELECT range AS i, range * 2 AS j, range % 1000 AS k FROM range(100000000) LIMIT 30000000"
    client.execute(sql="SET hardcharger.distribution='auto'; RESET hardcharger.race_delay_ms")
    before = rss_mib(pid)
    headers = client.headers()
    headers["Accept"] = ARROW_STREAM
    with client.http.stream("POST", f"{client.url}/statements", headers=headers, json={"sql": sql},
                            timeout=120 * TIMEOUT_SCALE) as response:
        assert response.status_code == 200
        got = 0
        for chunk in response.iter_raw(chunk_size=65536):
            got += len(chunk)
            if got >= 1 << 20:
                break
        # The client holds the stream: what the server holds meanwhile.
        peak = rss_mib(pid)
        for _ in range(6):
            time.sleep(0.5)
            peak = max(peak, rss_mib(pid))
    assert peak - before < 250, (before, peak)
    assert client.scalar(sql="SELECT 42") == 42
    assert explain(client, sql)["race"].startswith("one node first")  # it did race


def test_cluster_mode_is_for_sessions_only(three):
    nodes, client = three
    detail = client.error(sql="SET GLOBAL hardcharger.distribution = 'cluster'")["detail"]
    assert "session setting" in detail, detail
    # Every other session still runs what stays on one node.
    other = nodes[0].running.admin()
    try:
        assert other.scalar(sql="SELECT 42") == 42
        assert other.scalar(sql="SELECT count(*) > 0 FROM duckdb_settings()") is True
    finally:
        other.close()
        other.client.close()
