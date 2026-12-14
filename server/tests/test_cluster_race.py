"""The race of one node against the cluster (hardcharger.race_delay_ms): the cluster winning
with the same answer, the statement after it, a lost race that costs the winner nothing,
what the race leaves alone (a transaction, session state) and a result too big to hold."""

import csv
import io
import subprocess
import sys
import time
import uuid

import duckdb
import pytest

from chargewire_client import ARROW_STREAM
import cluster_harness as h
from conftest import TIMEOUT_SCALE, free_port
from test_cluster import alive_names, eventually, start_node
from test_cluster_distributed import make_data
from test_cluster_regressions import aggregate_cluster
from test_cluster_tpcds import assert_same_result, run_query

HEAVY = "sum(length(md5(i::VARCHAR)))"


def explain(client, sql):
    return {r["item"]: r["value"] for r in client.rows(sql="EXPLAIN DISTRIBUTED " + sql)}


def uneven_cluster(launcher, count=3):
    """n0, the node the client asks, has one thread and the others four: the cluster beats
    one node on a CPU-heavy aggregate (n0's own share alone is a third of the work)."""
    ports = [free_port() for _ in range(count)]
    cid = str(uuid.uuid4())
    nodes = [start_node(launcher=launcher, cluster_id=cid, node_name=f"n{i}", cluster_port=port,
                        peers=[f"http://127.0.0.1:{p}" for p in ports if p != port],
                        args=["--init-sql-commands", f"SET threads={1 if i == 0 else 4}"])
             for i, port in enumerate(ports)]
    assert eventually(check=lambda: all(len(alive_names(node=node)) == count for node in nodes))
    return nodes


@pytest.fixture
def uneven(launcher):
    nodes = uneven_cluster(launcher)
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
