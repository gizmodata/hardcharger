"""The plan-based planner's statements under failure: the one-node race and
its estimate gate, a worker killed or frozen mid-statement (retried on another node at the pinned
snapshot), a cancelled statement and a dead coordinator (nothing left on any node)."""

from concurrent.futures import ThreadPoolExecutor
import json
import os
import shutil
import signal
import sys
import threading
import time
import uuid

import duckdb
import httpx
import pyarrow.compute as pc
import pytest

import cluster_harness as h
from chargewire_client import ARROW_STREAM, TERMINAL, read_table
from conftest import TIMEOUT_SCALE, free_port
from test_cluster import alive_names, eventually, member_token, pki, start_node  # noqa: F401 (pki is a fixture)
from test_cluster_runtime_filters import FILTERS_ALWAYS, assert_test_hooks
from test_cluster_tpcds import QueryFailure, assert_same_result, run_query, sql_literal

NODE_TIMEOUT = 2  # cluster_node_timeout_seconds for these clusters


def plan_cluster(launcher, count=3, threads=2, args=(), args_for=None, env=None):
    ports = [free_port() for _ in range(count)]
    cid = str(uuid.uuid4())
    names = [f"node-{chr(ord('a') + i)}" for i in range(count)]
    nodes = [start_node(launcher=launcher, cluster_id=cid, node_name=name, cluster_port=port,
                        peers=[f"http://127.0.0.1:{p}" for p in ports if p != port],
                        env=env,
                        args=["--cluster-node-timeout-seconds", str(NODE_TIMEOUT),
                              "--init-sql-commands", f"SET threads={threads}", *args,
                              *(args_for(name) if args_for else [])])
             for name, port in zip(names, ports)]
    assert eventually(check=lambda: all(alive_names(node=n) == set(names) for n in nodes), timeout=30)
    return nodes


STAGE_FILE = "HARDCHARGER_TEST_STAGE_FILE"


@pytest.fixture
def three(launcher, tmp_path):
    nodes = plan_cluster(launcher=launcher, env={STAGE_FILE: str(tmp_path / "hold-stage")})
    client = nodes[0].running.admin()
    yield nodes, client
    close_all([client])


@pytest.fixture
def three_gathering(launcher, tmp_path):
    """Three nodes that send each other no rows: a side of a join that must move is gathered. They run
    cluster_exchange_mode direct, and node-b opens no exchange port (it exchanges through object storage
    only): no node can send it rows."""
    location = tmp_path / "exchange"
    location.mkdir()
    nodes = plan_cluster(launcher=launcher, args_for=lambda name: ["--cluster-exchange-mode", "object_store" if name == "node-b" else "direct",
                                                          "--cluster-exchange-location", str(location)],
                         env={STAGE_FILE: str(tmp_path / "hold-stage")})
    client = nodes[0].running.admin()
    yield nodes, client
    close_all([client])


def files_of(tmp_path, files=6, rows=400_000, name="data"):
    d = tmp_path / name
    d.mkdir()
    con = duckdb.connect()
    for f in range(files):
        con.execute(f"COPY (SELECT range AS i, range % 7 AS g, md5(range::VARCHAR) AS s FROM range({f * rows}, {(f + 1) * rows})) "
                    f"TO '{d / f'part-{f}.parquet'}' (FORMAT parquet, ROW_GROUP_SIZE 50000)")
    return str(d / "*.parquet")


def explain(client, sql):
    return {r["item"]: r["value"] for r in client.rows(sql="EXPLAIN DISTRIBUTED " + sql)}


def one_node(client, sql):
    client.execute(sql="SET hardcharger.distribution='off'")
    rows, _ = run_query(session=client, sql=sql)
    return rows


HEAVY = "length(md5(md5(md5(md5(md5(md5(md5(md5(s))))))))) = 32"


def fragment_nodes(doc):
    return sorted({f["node"] for f in doc["distribution"]["fragments"]})


def last_run_nodes(doc):
    """The nodes the statement's last run had fragments on. A run planned again after a lost
    node has stages of its own (`attempt` 2 on); the first run's stay in the record."""
    attempt = {s["stage"]: s.get("attempt", 1) for s in doc["distribution"].get("stages", [])}
    last = max(attempt.values(), default=1)
    if last > 1:
        # The first run is in the record too, node-c with it.
        assert any(attempt.get(f["stage"], 1) == 1 and f["node"] == "node-c" for f in doc["distribution"]["fragments"]), doc["distribution"]
    return sorted({f["node"] for f in doc["distribution"]["fragments"] if attempt.get(f["stage"], 1) == last})


def fragment_ms(doc, node):
    return max(f["duration_ms"] for f in doc["distribution"]["fragments"] if f["node"] == node)


def gathered(files):
    # A stage that gives many batches per node (a share's rows, not a partial aggregate), under a result
    # stage that sorts and aggregates: no row reaches the client before every node is done.
    return (f"SELECT g, count(*) AS n, count(DISTINCT md5(s)) AS d FROM "
            f"(SELECT g, s FROM read_parquet('{files}') WHERE {HEAVY}) GROUP BY g ORDER BY g")


def lost_logs(node):
    return [r for r in node.running.log_records() if r.get("message") == "distributed statement lost a node: planned again without it"]


def watchers(nodes):
    return [n.running.admin() for n in nodes]


def close_all(sessions):
    for w in sessions:
        try:
            w.close()
            w.client.close()
        except Exception:
            pass


def busy(watcher):
    """Statements still running on a node, other than the watcher's own."""
    return watcher.rows(sql="SELECT session_id, username FROM hardcharger_sessions() WHERE running AND NOT is_current")


def kill_when_busy(node, after_seconds=0.0, timeout=60.0):
    """Kills `node` `after_seconds` after a statement starts running there in a session that
    was not there when this was called: its share of the statement the caller starts next.
    Timed from the share's own start, not the client's (which a slow or fast runner moves by
    seconds), and never on a session of an earlier statement still ending. The returned
    thread is joined by the caller."""
    watcher = node.running.admin()
    # Not the other nodes' own questions (membership polls), which sign in as a node.
    sessions = ("SELECT session_id, running FROM hardcharger_sessions() WHERE NOT is_current "
                "AND auth_method NOT IN ('cluster', 'client_certificate')")
    earlier = {r["session_id"] for r in watcher.rows(sql=sessions)}

    def watch():
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if any(r["running"] and r["session_id"] not in earlier for r in watcher.rows(sql=sessions)):
                time.sleep(after_seconds)
                node.running.process.kill()
                return
            time.sleep(0.02)

    thread = threading.Thread(target=watch, daemon=True)
    thread.start()
    return thread


def stage_on_worker(document, kind, node_name="node-c"):
    distribution = document["distribution"]
    stages = {s["stage"] for s in distribution["stages"] if s.get("kind") == kind}
    parts = [f for f in distribution["fragments"] if f["node"] == node_name and f["stage"] in stages]
    assert parts, (kind, distribution)
    # A gather with enough rows to exercise an open stream. Stage numbers are stable across executions.
    return max(parts, key=lambda part: part.get("rows", 0))["stage"].rsplit(sep="-", maxsplit=1)[-1]


def worker_reached(node, stage):
    return any(row.get("message") == "test hook: worker reached stage" and row.get("stage") == stage
               for row in node.running.log_records())


def run_killing_held(client, node, sql, stage, mode, hold_file):
    hold_file.write_text(data=f"node-c:{stage}:{mode}")
    with ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(run_query, session=client, sql=sql)
        try:
            assert eventually(check=lambda: future.done() or worker_reached(node=node, stage=stage), timeout=60)
            assert worker_reached(node=node, stage=stage) and not future.done(), ("worker did not hold its part", stage)
            node.running.process.kill()
            node.running.process.wait(timeout=10 * TIMEOUT_SCALE)
        finally:
            hold_file.unlink(missing_ok=True)
        return future.result(timeout=180 * TIMEOUT_SCALE)


def memory(watcher):
    return int(watcher.scalar(sql="SELECT sum(memory_usage_bytes) FROM duckdb_memory()"))


@pytest.mark.test_hooks
@pytest.mark.parametrize(argnames="retries", argvalues=[0, 1])
def test_another_gather_finishes_while_the_first_is_streaming(launcher, tmp_path, retries):
    """Three units remain after the first gather. The aggregate needs
    two live units and, on its last attempt, one spare."""
    assert_test_hooks()
    hold = tmp_path / "hold-stage"
    nodes = plan_cluster(launcher=launcher, env={STAGE_FILE: str(object=hold), "HARDCHARGER_MEMORY_LIMIT": "2GiB"})
    slow, fast = [nodes[0].running.admin() for _ in range(2)]
    try:
        files = files_of(tmp_path=tmp_path, rows=250_000)
        scan = gathered(files=files)
        small = f"SELECT sum(i) AS total FROM read_parquet('{files}')"
        expected_scan = one_node(client=slow, sql=scan)
        expected_small = one_node(client=fast, sql=small)
        for client in (slow, fast):
            client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1; "
                               "SET hardcharger.bypass_queue=false")
        _, plan = run_query(session=slow, sql=scan)
        stage = stage_on_worker(document=plan, kind="gather")
        # The first gather streams many batches. The second sends one per
        # node, so it never reaches the hook on the third read.
        hold.write_text(data=f"node-c:{stage}:stream")
        with ThreadPoolExecutor(max_workers=2) as pool:
            first = pool.submit(run_query, session=slow, sql=scan)
            try:
                assert eventually(check=lambda: worker_reached(node=nodes[2], stage=stage), timeout=60)
                # The coordinator sees a remote worker's pinned session on a heartbeat.
                # The reservation for possible local recovery is not a running fragment.
                def held_on_worker():
                    members = fast.rows(sql="SELECT fragment_slots, running_fragments FROM hardcharger_cluster_members() "
                                            "WHERE node_name='node-c'")
                    return len(members) == 1 and 0 < members[0]["running_fragments"] <= members[0]["fragment_slots"]

                fast.execute(sql="SET hardcharger.distribution='off'")
                assert eventually(check=held_on_worker)
                fast.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.distribution_admission_timeout=5; "
                                 f"SET hardcharger.stage_retries={retries}")
                second = pool.submit(run_query, session=fast, sql=small)
                answer, doc = second.result(timeout=30 * TIMEOUT_SCALE)
                assert not first.done()
                assert fragment_nodes(doc=doc) == ["node-a", "node-b", "node-c"]
                assert_same_result(expected=expected_small, actual=answer)
                grants = [(r["requested"], r["granted"]) for r in nodes[0].running.log_records()
                          if "requested" in r and "granted" in r]
                assert grants == [("3", "1" if retries else "2")]
            finally:
                hold.unlink(missing_ok=True)
            answer, doc = first.result(timeout=60 * TIMEOUT_SCALE)
            assert fragment_nodes(doc=doc) == ["node-a", "node-b", "node-c"]
            assert_same_result(expected=expected_scan, actual=answer)
    finally:
        close_all(sessions=[slow, fast])


@pytest.mark.test_hooks
@pytest.mark.parametrize(argnames="retries", argvalues=[0, 1])
@pytest.mark.parametrize(argnames="top_n", argvalues=[False, True], ids=["scan", "top-n"])
def test_same_coordinator_admits_a_second_nonaggregate_gather(launcher, tmp_path, top_n, retries):
    """Seven memory units fit the first grant (four) and one live share,
    its coordinator and one spare for the second gather."""
    assert_test_hooks()
    hold = tmp_path / "hold-stage"
    nodes = plan_cluster(launcher=launcher, env={STAGE_FILE: str(object=hold), "HARDCHARGER_MEMORY_LIMIT": "2GiB"})
    slow, fast = [nodes[0].running.admin() for _ in range(2)]
    try:
        files = files_of(tmp_path=tmp_path, rows=250_000)
        scan = f"SELECT i, g, s FROM read_parquet('{files}') WHERE g=3"
        # The stream hook holds node-c at its third read. Keep the second
        # result in one batch per worker, even for the unordered scan.
        other = (scan + " ORDER BY s, i LIMIT 20" if top_n else
                 f"SELECT i, g, s FROM read_parquet('{files}') WHERE i BETWEEN 345 AND 354")
        expected = one_node(client=slow, sql=scan).sort_by(sorting="i")
        other_expected = one_node(client=fast, sql=other)
        for client in (slow, fast):
            client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1; "
                               "SET hardcharger.bypass_queue=false")
        _, plan = run_query(session=slow, sql=scan)
        stage = stage_on_worker(document=plan, kind="gather")
        hold.write_text(data=f"node-c:{stage}:stream")
        with ThreadPoolExecutor(max_workers=1) as pool:
            first = pool.submit(run_query, session=slow, sql=scan)
            try:
                assert eventually(check=lambda: worker_reached(node=nodes[2], stage=stage), timeout=60)
                fast.execute(sql="SET hardcharger.distribution_admission_timeout=5; "
                                 f"SET hardcharger.stage_retries={retries}")
                answer, doc = run_query(session=fast, sql=other, timeout_seconds=30)
                assert not first.done()
                assert fragment_nodes(doc=doc) == ["node-a", "node-b", "node-c"]
                if not top_n:
                    answer = answer.sort_by(sorting="i")
                    other_expected = other_expected.sort_by(sorting="i")
                assert_same_result(expected=other_expected, actual=answer)
            finally:
                hold.unlink(missing_ok=True)
            answer, doc = first.result(timeout=60 * TIMEOUT_SCALE)
            assert fragment_nodes(doc=doc) == ["node-a", "node-b", "node-c"]
            assert answer.sort_by(sorting="i").equals(other=expected)
    finally:
        close_all(sessions=[slow, fast])


@pytest.mark.test_hooks
def test_replacing_a_range_preserves_node_call_text_in_paths(launcher, tmp_path):
    assert_test_hooks()
    hold = tmp_path / "hold-stage"
    nodes = plan_cluster(launcher=launcher, env={STAGE_FILE: str(object=hold)})
    client = nodes[0].running.admin()
    try:
        source = tmp_path / "source.parquet"
        files = tmp_path / "many"
        files.mkdir()
        with duckdb.connect() as writer:
            writer.execute(query=f"COPY (SELECT range AS i FROM range(32)) TO '{source}' (FORMAT parquet)")
        for i in range(1056):
            shutil.copyfile(src=source, dst=files / f"雪-it's-hardcharger_cluster_node()-{i:04d}.parquet")
        sql = f"SELECT sum(i) AS total FROM read_parquet('{files}/*.parquet')"
        expected = one_node(client=client, sql=sql)
        client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1; "
                           "SET hardcharger.stage_retries=0")
        _, plan = run_query(session=client, sql=sql)
        stage = stage_on_worker(document=plan, kind="gather")
        answer, _ = run_killing_held(client=client, node=nodes[2], sql=sql, stage=stage, mode="hold", hold_file=hold)
        assert_same_result(expected=expected, actual=answer)
        assert any(record.get("message") == "fragment retried on another node"
                   for record in nodes[0].running.log_records())
    finally:
        close_all(sessions=[client])


@pytest.mark.test_hooks
@pytest.mark.parametrize(argnames="retries", argvalues=[0, 1])
def test_a_gather_losing_a_worker_uses_only_the_recovery_it_reserved(launcher, tmp_path, retries):
    """Three memory units cover a live gather and one spare. A partial
    aggregate can waive the spare only while it can retry the statement."""
    assert_test_hooks()
    hold = tmp_path / "hold-stage"
    nodes = plan_cluster(launcher=launcher, count=4, env={STAGE_FILE: str(object=hold)})
    client = nodes[0].running.admin()
    try:
        files = files_of(tmp_path=tmp_path, files=8, rows=50_000)
        sql = f"SELECT sum(i) AS total FROM read_parquet('{files}')"
        expected = one_node(client=client, sql=sql)
        client.execute(sql="SET memory_limit='768MiB'; SET hardcharger.distribution='force'; "
                           f"SET hardcharger.race_delay_ms=-1; SET hardcharger.stage_retries={retries}")
        _, plan = run_query(session=client, sql=sql)
        stage = stage_on_worker(document=plan, kind="gather")
        offset = len(nodes[0].running.log_records())
        answer, doc = run_killing_held(client=client, node=nodes[2], sql=sql, stage=stage, mode="hold", hold_file=hold)
        assert_same_result(expected=expected, actual=answer)
        log = nodes[0].running.log_records()[offset:]
        grants = [(r["requested"], r["granted"]) for r in log if "requested" in r and "granted" in r]
        # Without retries, replace the lost share locally. With one retry,
        # the replan still has two peers and keeps a spare on its last attempt.
        assert grants == ([("4", "1"), ("3", "2")] if retries else [("4", "2")])
        assert bool(lost_logs(node=nodes[0])) == bool(retries)
        if retries:
            assert last_run_nodes(doc=doc) == ["node-a", "node-b", "node-d"]
        else:
            assert_gather_recovered(coordinator=nodes[0], doc=doc, stage=stage, since=offset)
    finally:
        close_all(sessions=[client])


@pytest.mark.test_hooks
@pytest.mark.parametrize(argnames="retries", argvalues=[0, 1])
def test_streaming_gather_keeps_a_spare_for_one_missing_worker(launcher, tmp_path, retries):
    """Three units cover one spare even with statement retries disabled."""
    assert_test_hooks()
    hold = tmp_path / "hold-stage"
    nodes = plan_cluster(launcher=launcher, env={STAGE_FILE: str(object=hold)})
    client = nodes[0].running.admin()
    try:
        files = files_of(tmp_path=tmp_path, rows=50_000)
        sql = f"SELECT i, g, s FROM read_parquet('{files}') WHERE g=3"
        expected = one_node(client=client, sql=sql).sort_by(sorting="i")
        client.execute(sql="SET memory_limit='768MiB'; SET hardcharger.distribution='force'; "
                           f"SET hardcharger.race_delay_ms=-1; SET hardcharger.stage_retries={retries}")
        _, plan = run_query(session=client, sql=sql)
        stage = stage_on_worker(document=plan, kind="gather")
        offset = len(nodes[0].running.log_records())
        # The other shares can already be streaming. Lose node-c before its
        # first batch so just its share can be replayed on the coordinator.
        answer, doc = run_killing_held(client=client, node=nodes[2], sql=sql, stage=stage, mode="hold", hold_file=hold)
        assert answer.sort_by(sorting="i").equals(other=expected)
        distribution = doc["distribution"]
        assert all(s.get("attempt", 1) == 1 for s in distribution["stages"])
        assert [(f["state"], f.get("retried_on")) for f in distribution["fragments"]
                if f["node"] == "node-c"] == [("succeeded", "node-a")]
        grants = [(r["requested"], r["granted"]) for r in nodes[0].running.log_records()[offset:]
                  if "requested" in r and "granted" in r]
        assert grants == [("3", "2")]
    finally:
        close_all(sessions=[client])


@pytest.mark.parametrize(argnames="retries", argvalues=[0, 1])
def test_a_worker_lost_during_admission_uses_only_a_reserved_spare(launcher, pki, tmp_path, retries):
    """The coordinator's reduced grant is in hand when the last peer disappears."""
    a, b, c = h.start_cluster(launcher=launcher, pki=pki, memory="2GiB",
                              args=["--cluster-node-timeout-seconds", str(object=NODE_TIMEOUT)]).nodes
    client = a.running.admin()
    try:
        files = files_of(tmp_path=tmp_path, rows=50_000)
        sql = f"SELECT sum(i) AS total FROM read_parquet('{files}')"
        expected = one_node(client=client, sql=sql)
        client.execute(sql="SET memory_limit='768MiB'; SET hardcharger.distribution='force'; "
                           f"SET hardcharger.stage_retries={retries}; SET hardcharger.race_delay_ms=-1")
        # Hold all seven working-memory units on the last peer in admission order.
        token = member_token(cluster_id=a.cluster_id, node_name=a.node_name, bound_to=a.identity)
        with httpx.Client(verify=pki.context(identity=a.identity), headers={"Authorization": f"Bearer {token}"}) as http:
            path = f"{c.cluster_url}/hardcharger/cluster/v1/admission/acquire/{uuid.uuid4()}/7"
            assert http.post(url=path).status_code == 200
        with ThreadPoolExecutor(max_workers=1) as pool:
            result = pool.submit(run_query, session=client, sql=sql, timeout_seconds=30)
            assert eventually(check=lambda: any(r.get("message") == "distributed statement waiting for worker capacity"
                                                and r.get("node") == c.node_name for r in a.running.log_records()))
            c.running.process.kill()
            c.running.process.wait(timeout=10 * TIMEOUT_SCALE)
            answer, doc = result.result(timeout=60 * TIMEOUT_SCALE)
        assert_same_result(expected=expected, actual=answer)
        assert bool(lost_logs(node=a)) == bool(retries)
        if retries:
            # Admission failed before the first attempt could open a fragment.
            assert fragment_nodes(doc=doc) == [a.node_name, b.node_name]
        else:
            assert [f.get("retried_on") for f in doc["distribution"]["fragments"] if f["node"] == c.node_name] == [a.node_name]
    finally:
        close_all(sessions=[client])


@pytest.mark.test_hooks
@pytest.mark.parametrize(argnames="reduced", argvalues=[False, True], ids=["all-spares", "one-spare"])
def test_last_attempt_replaces_only_as_many_shares_as_it_reserved(three, tmp_path, reduced):
    """Kill both peers before they emit rows. A second loss exceeds a
    reduced grant and must fail instead of borrowing a slot or replaying."""
    assert_test_hooks()
    nodes, client = three
    files = files_of(tmp_path=tmp_path, rows=50_000)
    sql = f"SELECT sum(i) AS total FROM read_parquet('{files}')"
    expected = one_node(client=client, sql=sql)
    limit = "768MiB" if reduced else "2GiB"
    client.execute(sql=f"SET memory_limit='{limit}'; SET hardcharger.distribution='force'; "
                       "SET hardcharger.race_delay_ms=-1; SET hardcharger.stage_retries=0")
    _, plan = run_query(session=client, sql=sql)
    stage = stage_on_worker(document=plan, kind="gather")
    hold = tmp_path / "hold-stage"
    hold.write_text(data=f"node-b:{stage}:hold\nnode-c:{stage}:hold\n")
    with ThreadPoolExecutor(max_workers=1) as pool:
        running = pool.submit(run_query, session=client, sql=sql)
        try:
            assert eventually(check=lambda: all(worker_reached(node=n, stage=stage) for n in nodes[1:]), timeout=60)
            for node in nodes[1:]:
                node.running.process.kill()
            for node in nodes[1:]:
                node.running.process.wait(timeout=10 * TIMEOUT_SCALE)
        finally:
            hold.unlink(missing_ok=True)
        if reduced:
            with pytest.raises(expected_exception=QueryFailure, match="gave up after 0 retries"):
                running.result(timeout=60 * TIMEOUT_SCALE)
        else:
            answer, _ = running.result(timeout=60 * TIMEOUT_SCALE)
            assert_same_result(expected=expected, actual=answer)
    replacements = [r for r in nodes[0].running.log_records() if r.get("message") == "fragment retried on another node"]
    assert len(replacements) == (1 if reduced else 2)
    assert not lost_logs(node=nodes[0])
    client.execute(sql="SET hardcharger.distribution='off'")
    assert eventually(check=lambda: client.scalar(sql="SELECT running_fragments FROM hardcharger_cluster_members() "
                                                     "WHERE this_node") == 0)


@pytest.mark.test_hooks
def test_a_wide_plan_can_replace_one_peer_across_all_its_gathers(launcher, tmp_path):
    """22 readers on three nodes need 66 slots for full recovery. The limit is 64.
    All 22 readers can still replace one missing worker, each from its own spare.
    When only the original 22 slots fit, the plan can still run without spares."""
    assert_test_hooks()
    hold = tmp_path / "hold-stage"
    nodes = plan_cluster(launcher=launcher, env={STAGE_FILE: str(object=hold), **h.PLAN_AS_LARGE},
                         args=["--memory-limit", "2GiB"])
    client = nodes[0].running.admin()
    try:
        files = files_of(tmp_path=tmp_path, rows=7500)
        sql = "SELECT " + ", ".join(
            f"(SELECT sum(i) FROM read_parquet('{files}') WHERE i % 37 = {i}) AS n{i}" for i in range(22))
        expected = one_node(client=client, sql=sql)
        client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1; "
                           "SET hardcharger.ndv_background=false; SET hardcharger.stage_retries=0; SET threads=1; "
                           "SET memory_limit='6GiB'")
        plan = explain(client=client, sql=sql)
        capacity = json.loads(s=plan["worker_capacity"])["node-a"]
        assert (capacity["base_slots"], capacity["replacement_slots"]) == (22, 22)

        # 24 memory units cover the base plus reducer. No room for the 22 spares.
        answer, doc = run_query(session=client, sql=sql)
        assert answer.equals(other=expected)
        grants = [(r["requested"], r["granted"]) for r in nodes[0].running.log_records()
                  if r.get("message") == "admitted without local replacement slots"]
        assert grants == [("44", "22")]
        stages = {s["stage"].rsplit(sep="-", maxsplit=1)[-1] for s in doc["distribution"]["stages"]
                  if s["kind"] == "gather"}
        assert len(stages) == 22

        # 48 units admit one spare per reader. Hold every share on node-c so
        # losing it before any of its rows arrive is independent of stage order.
        client.execute(sql="SET memory_limit='12GiB'")
        hold.write_text(data="".join(f"node-c:{stage}:hold\n" for stage in stages))

        def blocked():
            return any(r.get("message") == "test hook: worker reached stage" and r.get("stage") in stages
                       for r in nodes[2].running.log_records())

        with ThreadPoolExecutor(max_workers=1) as pool:
            running = pool.submit(run_query, session=client, sql=sql)
            try:
                assert eventually(check=lambda: running.done() or blocked(), timeout=60)
                assert blocked() and not running.done()
                nodes[2].running.process.kill()
                nodes[2].running.process.wait(timeout=10 * TIMEOUT_SCALE)
            finally:
                hold.unlink(missing_ok=True)
            answer, doc = running.result(timeout=60 * TIMEOUT_SCALE)
        assert answer.equals(other=expected)
        replaced = [f for f in doc["distribution"]["fragments"] if f["node"] == "node-c"]
        assert len(replaced) == 22
        assert all(f["state"] == "succeeded" and f.get("retried_on") == "node-a" for f in replaced)
    finally:
        close_all(sessions=[client])


@pytest.mark.test_hooks
def test_auto_retry_reconsiders_a_grouped_semi_join_on_the_survivors(launcher, tmp_path):
    """At these costs Q20 needs the recheck both on five nodes and on the
    four survivors. A local retry could lose the original DuckLake snapshot."""
    assert_test_hooks()
    hold = tmp_path / "hold-stage"
    env = {**h.PLAN_AS_LARGE, "HARDCHARGER_PLACEMENT_FILTERED_MAX_BYTES": "70000", STAGE_FILE: str(object=hold)}
    data = h.tpch_data(scale=1, files=32)
    cluster = h.start_cluster(launcher=launcher, count=5, threads=2, memory="2GiB", env_for=lambda name: env,
                              exchange_mode="direct", args=["--cluster-node-timeout-seconds", str(object=NODE_TIMEOUT)])
    client = cluster.coordinator.running.admin()
    try:
        h.attach_data(cluster=cluster, data=data, source="lake")
        client.execute(sql="USE lake.main; SET threads=44; SET hardcharger.race_delay_ms=-1; "
                           "SET hardcharger.ndv_background=false; SET hardcharger.stage_retries=1")
        sql = data["queries"][20]
        expected = one_node(client=client, sql=sql)
        client.execute(sql="SET hardcharger.distribution='auto'")
        assert "semi join with unmeasured filters" in explain(client=client, sql=sql)["placement"]
        _, plan = run_query(session=client, sql=sql)
        stage = stage_on_worker(document=plan, kind="exchange")
        answer, doc = run_killing_held(client=client, node=cluster.nodes[2], sql=sql, stage=stage, mode="hold", hold_file=hold)
        assert_same_result(expected=expected, actual=answer)
        assert last_run_nodes(doc=doc) == ["node-a", "node-b", "node-d", "node-e"]
        assert any(s.get("attempt") == 2 for s in doc["distribution"]["stages"])
    finally:
        close_all(sessions=[client])
        cluster.stop()


@pytest.mark.test_hooks
@pytest.mark.parametrize(argnames=("count", "retries", "view"),
                         argvalues=[(2, 1, False), (2, 1, True), (2, 0, False), (3, 1, True)])
def test_auto_retry_preserves_the_lake_snapshot_or_fails(launcher, tmp_path, count, retries, view):
    """Commit after dispatch. A replay of the original SQL would pick up the extra row."""
    assert_test_hooks()
    hold = tmp_path / "hold-stage"
    nodes = plan_cluster(launcher=launcher, count=count, args=["--memory-limit", "2GiB"],
                         env={**h.PLAN_AS_LARGE, STAGE_FILE: str(object=hold)})
    reader = nodes[0].running.admin()
    writer, *peers = watchers(nodes=nodes)
    try:
        catalog = sql_literal(value="ducklake:sqlite:" + (tmp_path / "catalog.sqlite").as_posix())
        data = sql_literal(value=(tmp_path / "files").as_posix() + "/")
        attach = f"SET hardcharger.distribution='off'; LOAD ducklake; ATTACH {catalog} AS lake (DATA_PATH {data})"
        writer.execute(sql=attach)
        writer.execute(sql="CREATE TABLE lake.main.events(i BIGINT)")
        for part in range(4):
            writer.execute(sql=f"INSERT INTO lake.main.events (i) SELECT range FROM range({part * 100_000}, "
                               f"{(part + 1) * 100_000})")
        for peer in peers:
            peer.execute(sql=attach)
        if view:
            writer.execute(sql="CREATE VIEW selected AS SELECT i FROM lake.main.events")
        sql = "SELECT sum(i) AS total FROM " + ("selected" if view else "lake.main.events")
        original = writer.scalar(sql=sql)
        reader.execute(sql="SET memory_limit='512MiB'; SET hardcharger.distribution='auto'; "
                           "SET hardcharger.race_delay_ms=-1; SET hardcharger.ndv_background=false; "
                           f"SET hardcharger.stage_retries={retries}")
        _, plan = run_query(session=reader, sql=sql)
        stage = stage_on_worker(document=plan, kind="gather", node_name="node-b")
        offset = len(nodes[0].running.log_records())
        hold.write_text(data=f"node-b:{stage}:hold")
        with ThreadPoolExecutor(max_workers=1) as pool:
            pending = pool.submit(run_query, session=reader, sql=sql)
            try:
                assert eventually(check=lambda: worker_reached(node=nodes[1], stage=stage), timeout=30)
                reduced = any(r.get("message") == "admitted without local replacement slots"
                              for r in nodes[0].running.log_records()[offset:])
                assert reduced == bool(retries)
                writer.execute(sql="INSERT INTO lake.main.events (i) VALUES (1)")
                assert writer.scalar(sql=sql) == original + 1
                nodes[1].running.process.kill()
                nodes[1].running.process.wait(timeout=10 * TIMEOUT_SCALE)
            finally:
                hold.unlink(missing_ok=True)
            if count == 2 and retries:
                with pytest.raises(expected_exception=QueryFailure, match="cannot preserve the original lake snapshot"):
                    pending.result(timeout=60 * TIMEOUT_SCALE)
            else:
                result, doc = pending.result(timeout=60 * TIMEOUT_SCALE)
                assert result.to_pylist() == [{"total": original}]
                if retries:
                    assert last_run_nodes(doc=doc) == ["node-a", "node-c"]
        assert bool(lost_logs(node=nodes[0])) == bool(retries)
        reader.execute(sql="SET hardcharger.distribution='off'")
        assert reader.scalar(sql=sql) == original + 1
    finally:
        close_all(sessions=[reader, writer, *peers])


def assert_gather_recovered(coordinator, doc, stage, since=0):
    """Check the actual recovery of node-c's held share, however far the reader had got."""
    replans = lost_logs(node=coordinator)
    if replans:
        record = replans[-1]
        assert record["lost"] == "node-c" and record["attempt"] == "1", record
        assert last_run_nodes(doc=doc) == ["node-a", "node-b"], doc["distribution"]
        return

    # The worker pauses before its third read. Its first batches can still be
    # buffered when it dies, so the coordinator may lose the stream while
    # opening it or while reading rows. Both routes log the same replacement.
    retried = [f for f in doc["distribution"]["fragments"] if f["node"] == "node-c"
               and f["stage"].rsplit(sep="-", maxsplit=1)[-1] == stage]
    assert len(retried) == 1 and retried[0]["state"] == "succeeded", retried
    replacement = retried[0].get("retried_on")
    assert replacement in ("node-a", "node-b"), "node-c's held share was never retried"
    assert any(r.get("message") == "fragment retried on another node" and r.get("lost") == "node-c"
               and r.get("on") == replacement for r in coordinator.running.log_records()[since:]), retried


@pytest.mark.test_hooks
def test_a_worker_killed_mid_statement_is_replaced_and_the_answer_is_right(three, tmp_path):
    """A worker dies while it is streaming its share of a gather stage."""
    assert_test_hooks()
    nodes, client = three
    files = files_of(tmp_path, rows=1_000_000)
    sql = gathered(files)
    expected = one_node(client, sql)
    client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1")
    rows, doc = run_query(session=client, sql=sql)
    assert fragment_nodes(doc) == ["node-a", "node-b", "node-c"], doc["distribution"]
    stage = stage_on_worker(document=doc, kind="gather")
    rows, doc = run_killing_held(client=client, node=nodes[2], sql=sql, stage=stage,
                                 mode="stream", hold_file=tmp_path / "hold-stage")
    assert_same_result(expected=expected, actual=rows)
    assert_gather_recovered(coordinator=nodes[0], doc=doc, stage=stage)


@pytest.mark.test_hooks
def test_a_retried_statement_builds_its_runtime_filters_again(three_gathering, tmp_path):
    """A plan with a runtime filter has a stage of its own before the statement that reads the
    nodes' rows. The plan made again after a lost node has its own filter, under its own id:
    it is built before the retry reads it (the retry failed with "no stage ... on this node").
    On nodes that send each other no rows (three_gathering): the big side
    moves to the asking node there, where nodes that do would send the wanted keys to every node. node-c is
    killed while streaming a gather stage."""
    assert_test_hooks()
    nodes, client = three_gathering
    files = files_of(tmp_path, rows=1_000_000)
    # A table only the asking node has: the shared-out side moves to it, less the rows the
    # filter of the wanted keys drops on the nodes.
    client.execute(sql="CREATE TABLE wanted AS SELECT range AS k, range % 100 AS grp FROM range(6000000)")
    sql = (f"SELECT f.g, count(*) AS n, count(DISTINCT md5(f.s)) AS d FROM "
           f"(SELECT i, g, md5(md5(md5(md5(md5(md5(md5(md5(s)))))))) AS s FROM read_parquet('{files}')) f JOIN wanted w ON f.i = w.k "
           f"WHERE w.grp < 30 GROUP BY f.g ORDER BY f.g")
    expected = one_node(client, sql)
    client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1; SET hardcharger.exchange_bloom=true")
    placement = explain(client, sql)["placement"]
    assert "runtime filter" in placement and "tests filters" in placement, placement
    rows, doc = run_query(session=client, sql=sql)
    assert_same_result(expected=expected, actual=rows)
    assert fragment_nodes(doc) == ["node-a", "node-b", "node-c"], doc["distribution"]
    stage = stage_on_worker(document=doc, kind="gather")
    rows, doc = run_killing_held(client=client, node=nodes[2], sql=sql, stage=stage,
                                 mode="stream", hold_file=tmp_path / "hold-stage")
    assert_same_result(expected=expected, actual=rows)
    assert_gather_recovered(coordinator=nodes[0], doc=doc, stage=stage)


@pytest.mark.test_hooks
def test_a_retried_statement_builds_the_filter_an_exchange_sink_makes_again(launcher, tmp_path):
    """Nodes that send each other rows. TPC-H Q21 over Parquet: one side's exchange sink builds a runtime
    filter of the keys it sends, merged on the asking node under the statement's own id, and lineitem's stage
    tests it before its rows leave. A node killed in the middle: the plan made again without it builds and
    merges its own filter from the sinks of its own run, and the answer is the one node's. The filter costs
    more than it saves on three local nodes: the test hook takes it anyway (a test build). node-c is killed
    while running an exchange stage."""
    assert_test_hooks()
    nodes = plan_cluster(launcher=launcher, env={FILTERS_ALWAYS: "1", STAGE_FILE: str(tmp_path / "hold-stage")})
    client = nodes[0].running.admin()
    data = h.tpch_data(scale=1, files=32)
    for table in data["tables"]:
        files = (data["directory"] / "parquet" / table / "**" / "*.parquet").as_posix()
        client.execute(sql=f'CREATE OR REPLACE VIEW "{table}" AS SELECT * FROM read_parquet({h.sql_literal(files)}, hive_partitioning = false)')
    sql = data["queries"][21]
    expected = one_node(client, sql)
    assert len(expected) == 100
    client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1; SET hardcharger.exchange_bloom=true; "
                       "SET hardcharger.ndv_background=false")
    placement = explain(client, sql)["placement"]
    assert "building a runtime filter" in placement and "tests filters" in placement, placement
    rows, doc = run_query(session=client, sql=sql)
    assert_same_result(expected=expected, actual=rows)
    assert fragment_nodes(doc) == ["node-a", "node-b", "node-c"], doc["distribution"]
    rows, doc = run_killing_held(client=client, node=nodes[2], sql=sql, stage=stage_on_worker(document=doc, kind="exchange"),
                                 mode="hold", hold_file=tmp_path / "hold-stage")
    assert_same_result(expected=expected, actual=rows)
    assert lost_logs(nodes[0]), "node-c died after the statement had read its share: the kill came too late"
    assert last_run_nodes(doc) == ["node-a", "node-b"], doc["distribution"]
    # The retry's lineitem stage tested a filter of its own run.
    stages = doc["distribution"]["stages"]
    tested = [stage for stage in stages if stage.get("filters") and stage.get("attempt", 1) > 1]
    assert tested, stages
    close_all([client])


def test_with_no_retries_a_lost_worker_fails_the_statement_naming_it(three, tmp_path):
    nodes, client = three
    files = files_of(tmp_path, rows=1_000_000)
    sql = gathered(files)
    client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1; SET hardcharger.stage_retries=0")
    _, doc = run_query(session=client, sql=sql)
    # In the middle of node-c's share: past its first batch (a loss before that is replaced
    # whatever stage_retries says, the stream holding that batch back), before its end.
    killer = kill_when_busy(nodes[2], after_seconds=fragment_ms(doc, "node-c") * 0.4 / 1000)
    print("node-c's share took", fragment_ms(doc, "node-c"), "ms")
    with pytest.raises(QueryFailure) as failure:
        run_query(session=client, sql=sql + " -- after the kill")
    killer.join()
    detail = failure.value.document["error"]["detail"]
    assert "the distributed statement lost node node-c and gave up after 0 retries (hardcharger.stage_retries is 0)" in detail, detail


# A timing gate (how soon a lost node is given up): alone, after the parallel pass (on CI's 2-CPU
# runners, 6 parallel workers stretched it past the bound: 17.6 s and 19.7 s).
@pytest.mark.serial
@pytest.mark.skipif(sys.platform == "win32", reason="freezes a process with SIGSTOP")
def test_a_frozen_worker_is_given_up_after_the_node_timeout_and_its_share_runs_elsewhere(three, tmp_path):
    nodes, client = three
    files = files_of(tmp_path, rows=1_000_000)
    sql = gathered(files)
    expected = one_node(client, sql)
    client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1")
    _, doc = run_query(session=client, sql=sql)
    pid = nodes[2].running.process.pid
    freezer = threading.Timer(fragment_ms(doc, "node-c") / 2000, lambda: os.kill(pid, signal.SIGSTOP))
    freezer.start()
    began = time.monotonic()
    try:
        rows, doc = run_query(session=client, sql=sql + " -- while node-c is frozen")
        took = time.monotonic() - began
        freezer.join()
        assert_same_result(expected=expected, actual=rows)
        # Waited for about the node timeout, not forever, and answered while node-c was still frozen: by the
        # statement's retry, or (frozen before its second batch) by the stream's own.
        assert NODE_TIMEOUT * 0.8 < took < (NODE_TIMEOUT + 15) * TIMEOUT_SCALE, took
        if lost_logs(nodes[0]):
            assert last_run_nodes(doc) == ["node-a", "node-b"], doc["distribution"]
            assert lost_logs(nodes[0])[-1]["lost"] == "node-c"
        else:
            assert [f["retried_on"] for f in doc["distribution"]["fragments"] if f["node"] == "node-c"][0], doc["distribution"]
    finally:
        os.kill(pid, signal.SIGCONT)


def test_race_max_rows_default_override_and_reset(three):
    _, client = three
    # DuckDB estimates range exactly. EXPLAIN does not execute the billion-row scan.
    sql = "SELECT sum(i) FROM range(1000000001) AS t(i)"

    def check(*, expected):
        rows = client.rows(sql="SELECT value, default_value FROM hardcharger_settings() "
                               "WHERE name = 'hardcharger.race_max_rows'")
        assert rows == [{"value": expected, "default_value": "1000000000"}]
        plan = explain(client=client, sql=sql)
        # The large scan rules out a race at the default, but there is no shared source for a cluster plan.
        if expected == "1000000000":
            assert plan["eligible"] == "false" and plan["would_distribute"] == "false"
            assert plan["race"].endswith("runs on one node")
        return plan["race"]

    initial = check(expected="1000000000")
    assert "more than hardcharger.race_max_rows (1000000000)" in initial
    client.execute(sql="SET hardcharger.race_max_rows = 2000000000")
    assert check(expected="2000000000").startswith("one node first")
    client.execute(sql="SET hardcharger.race_max_rows = 0")
    assert check(expected="0").startswith("one node first")
    client.execute(sql="RESET hardcharger.race_max_rows")
    assert check(expected="1000000000") == initial


def test_the_race_is_skipped_by_the_plans_estimates(three, tmp_path):
    _, client = three
    files = files_of(tmp_path)  # 2.4M rows
    sql = f"SELECT g, count(*) AS n FROM read_parquet('{files}') GROUP BY g ORDER BY g"
    client.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=0")
    # In between the bounds: races.
    assert explain(client, sql)["race"].startswith("one node first"), explain(client, sql)
    # A statement whose plan has work for the nodes in auto (a join of the files with themselves).
    join = f"SELECT a.g, count(*) AS n FROM read_parquet('{files}') a JOIN read_parquet('{files}') b ON a.i = b.i GROUP BY a.g ORDER BY 1"
    assert explain(client, join)["would_distribute"] == "true", explain(client, join)
    # Tiny: one node, no race, nothing across the nodes; and the plan's own answer says so too.
    client.execute(sql="SET hardcharger.race_min_rows = 10000000")
    race = explain(client, sql)["race"]
    assert race.startswith("no: its scans read about 2400000 rows by the plan's estimate, fewer than hardcharger.race_min_rows "
                           "(10000000); runs on one node"), race
    assert explain(client, sql)["would_distribute"] == "false", explain(client, sql)
    expected = one_node(client, sql)
    client.execute(sql="SET hardcharger.distribution='auto'")
    rows, doc = run_query(session=client, sql=sql)
    assert_same_result(expected=expected, actual=rows)
    assert not doc.get("distribution"), doc.get("distribution")
    # The rule also keeps a statement whose plan has work for the nodes on one node, and the plan's answer follows it.
    plan = explain(client, join)
    assert plan["eligible"] == "true" and "runs on one node" in plan["race"] and plan["would_distribute"] == "false", plan
    # Huge: no race; across the nodes at once, planned as it will run, with a stage on the nodes...
    client.execute(sql="RESET hardcharger.race_min_rows; SET hardcharger.race_max_rows = 1000")
    race = explain(client, join)["race"]
    assert race.startswith("no: its scans read about 4800000 rows of their tables, more than hardcharger.race_max_rows "
                           "(1000); runs across the cluster, unless one node is estimated at under half its cost"), race
    plan = explain(client, join)
    assert plan["would_distribute"] == "true" and "on every node" in plan["placement"], plan
    expected_join = one_node(client, join)
    client.execute(sql="SET hardcharger.distribution='auto'")
    rows, doc = run_query(session=client, sql=join)
    assert_same_result(expected=expected_join, actual=rows)
    assert doc["distribution"]["plan"] != "race", doc["distribution"]
    # A GROUP BY of few groups over the files: its cluster plan (partial aggregates) is not clearly
    # dearer than one node, so it too runs across the nodes. (A plan one node clearly beats stays
    # there: Placement.AStatementTooBigToRaceStaysOnOneNodeWhereThatIsClearlyCheaper.)
    plan = explain(client, sql)
    assert plan["would_distribute"] == "true" and "on every node" in plan["placement"], plan
    rows, doc = run_query(session=client, sql=sql)
    assert_same_result(expected=expected, actual=rows)
    assert doc["distribution"]["plan"] != "race", doc["distribution"]
    # The upper bound weighs the rows the scans read, not the rows their filters keep (DuckDB guesses
    # a fifth for a range): one node reads all 2.4M rows whatever the filter keeps.
    client.execute(sql="SET hardcharger.race_max_rows = 1000000")
    kept = f"SELECT g, count(*) AS n FROM read_parquet('{files}') WHERE i > 5 GROUP BY g ORDER BY g"
    plan = explain(client=client, sql=kept)
    race = plan["race"]
    assert race.startswith("no: its scans read about 2400000 rows of their tables, more than hardcharger.race_max_rows "
                           "(1000000); runs "), race
    expected_kept = one_node(client, kept)
    client.execute(sql="SET hardcharger.distribution='auto'")
    rows, doc = run_query(session=client, sql=kept)
    assert_same_result(expected=expected_kept, actual=rows)
    # No race either way: where the plan's answer is, across the nodes or (clearly cheaper) on one.
    if plan["would_distribute"] == "true":
        assert race.endswith("runs across the cluster, unless one node is estimated at under half its cost"), race
        assert doc["distribution"]["plan"] != "race", doc["distribution"]
    else:
        assert race.endswith("runs on one node"), race
        assert plan["reason"].startswith("one node: estimated at") and not doc.get("distribution"), (plan, doc.get("distribution"))
    client.execute(sql="RESET hardcharger.race_max_rows")
    # Writes never race.
    assert explain(client, f"CREATE TABLE t AS {sql}")["race"] == "no"


def test_the_race_gives_the_one_node_answer_and_the_loser_leaves_nothing_behind(three, tmp_path):
    nodes, client = three
    files = files_of(tmp_path)
    # Many groups per node (each node's partial gives several batches), a small answer.
    sql = f"SELECT s, count(*) AS n FROM read_parquet('{files}') GROUP BY s ORDER BY n DESC, s LIMIT 5"
    expected = one_node(client, sql)
    sessions = watchers(nodes)
    try:
        before = [memory(w) for w in sessions]
        client.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=1; SET hardcharger.race_min_rows=0")
        assert explain(client, sql)["race"].startswith("one node first"), explain(client, sql)
        winners = set()
        for k in range(4):
            rows, doc = run_query(session=client, sql=sql + f" -- race {k}")
            assert_same_result(expected=expected, actual=rows)
            race = doc.get("distribution")
            assert race, (k, winners, explain(client, sql + f" -- race {k}")["race"])
            assert race["plan"] == "race" and race["state"] == "succeeded", race
            winners.add(race["winner"])
        print("race winners:", winners)
        # The losing side was cancelled: no statement and no stage left on any node, memory back.
        assert eventually(check=lambda: all(not busy(w) for w in sessions), timeout=10 * TIMEOUT_SCALE), [busy(w) for w in sessions]
        assert all(w.scalar(sql="SELECT count(*) FROM hardcharger_cluster_stages()") == 0 for w in sessions)
        assert eventually(check=lambda: all(memory(w) <= b + (32 << 20) for w, b in zip(sessions, before)),
                          timeout=10 * TIMEOUT_SCALE), ([memory(w) for w in sessions], before)
    finally:
        close_all(sessions)


def test_a_statement_too_big_to_race_is_planned_on_its_sketches(three, tmp_path):
    # Its choice of one node or many rests on its groups and joins: on DuckDB's guess of them, TPC-DS
    # Q67 at SF1000 on fresh nodes took 630 s across the nodes; sketched first (3 s), one node.
    _, client = three
    client.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=0")
    join = "SELECT a.g, count(*) AS n FROM read_parquet('{f}') a JOIN read_parquet('{f}') b ON a.i = b.i GROUP BY a.g ORDER BY 1"
    # Raced: planned at once, its sketches taken behind it.
    raced = join.format(f=files_of(tmp_path, name="raced"))
    plan = explain(client, raced)
    assert plan["race"].startswith("one node first"), plan
    assert "being sketched in the background" in plan["placement"], plan
    # Too big to race: its sketches are taken before it is planned.
    client.execute(sql="SET hardcharger.race_max_rows = 1000")
    big = join.format(f=files_of(tmp_path, name="big"))
    plan = explain(client, big)
    assert "runs across the cluster" in plan["race"], plan
    assert "being sketched" not in (plan["placement"] or "") + (plan["reason"] or "") and "(hll)" in plan["placement"], plan
    expected = one_node(client, big)
    client.execute(sql="SET hardcharger.distribution='auto'")
    rows, _ = run_query(session=client, sql=big)
    assert_same_result(expected=expected, actual=rows)
    client.execute(sql="RESET hardcharger.race_max_rows")


@pytest.mark.native_speed
@pytest.mark.test_hooks
def test_attempt_cancel_survives_worker_query_start(launcher, tmp_path):
    """Only the reservation cancel reaches node-c. No client cancel or session close can rescue it."""
    assert_test_hooks()
    control = tmp_path / "hold-stage"
    nodes = plan_cluster(launcher=launcher, args=["--memory-limit", "512MiB"], env={STAGE_FILE: str(object=control)})
    first, second = nodes[0].running.admin(), nodes[2].running.admin()
    monitors = watchers(nodes=nodes)
    try:
        for client in (first, second):
            client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1; "
                               "SET hardcharger.stage_retries=0")
        source = files_of(tmp_path=tmp_path, rows=200_000)
        small = f"SELECT g, count(*) AS n FROM read_parquet('{source}') GROUP BY g ORDER BY g"
        expected, doc = run_query(session=first, sql=small)
        stage = stage_on_worker(document=doc, kind="gather")
        control.write_text(data=f"node-c:{stage}:cancel-at-start")
        slow = small.replace(" GROUP BY", " WHERE length(md5(repeat(s, 64))) = 32 GROUP BY")
        start = time.monotonic()
        statement = first.submit(sql=slow, headers={"Prefer": "respond-async"}).json()["statement_id"]
        done = first.wait_done(statement_id=statement, timeout=10 * TIMEOUT_SCALE)
        assert any(r.get("message") == "test hook: delivered attempt cancel" for r in nodes[2].running.log_records())
        assert done["state"] in ("failed", "cancelled"), done["state"]
        assert "cancel" in str(object=done.get("error")).lower(), done.get("error")
        control.unlink()
        actual, replacement = run_query(session=second, sql=small)
        assert time.monotonic() - start < 5 * TIMEOUT_SCALE
        assert fragment_nodes(doc=replacement) == ["node-a", "node-b", "node-c"]
        assert_same_result(expected=expected, actual=actual)
        assert eventually(check=lambda: all(m.scalar(sql="SELECT running_fragments FROM hardcharger_cluster_members() "
                                                         "WHERE this_node") == 0 for m in monitors),
                          timeout=5 * TIMEOUT_SCALE)
    finally:
        control.unlink(missing_ok=True)
        close_all(sessions=[first, second, *monitors])


@pytest.mark.parametrize(argnames="mode", argvalues=["direct", "object_store"])
@pytest.mark.native_speed
@pytest.mark.test_hooks
def test_cancelled_exchange_frees_capacity_for_a_waiting_aggregate(launcher, tmp_path, mode):
    """Keep the CPU busy inside the worker query, then prove the next real query starts."""
    assert_test_hooks()
    location = tmp_path / "exchange"
    location.mkdir()
    nodes = plan_cluster(
        launcher=launcher, threads=2,
        args=["--memory-limit", "512MiB", "--cluster-exchange-mode", mode,
              "--cluster-exchange-location", str(object=location)],
        env={"HARDCHARGER_PLACEMENT_OBJECT_STAGE_SECONDS": "0", "HARDCHARGER_PLACEMENT_COST_SCALE": "1000"},
    )
    readers = [nodes[0].running.admin(), nodes[0].running.admin()]
    monitors = watchers(nodes=nodes)
    try:
        for reader in readers:
            reader.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1")
        source = files_of(tmp_path=tmp_path, rows=400_000)
        first, second = readers
        # A high-cardinality grouping key forces an exchange. The computation
        # happens in the scan, before it can send the completed groups.
        digest = "s"
        for _ in range(64):
            digest = f"md5({digest})"
        long_sql = (f"SELECT i AS k, count(*) AS n FROM read_parquet('{source}') "
                    f"WHERE length({digest}) = 32 GROUP BY k ORDER BY n DESC, k LIMIT 10")
        placement = explain(client=first, sql=long_sql)["placement"]
        assert "on every node -> hash" in placement, placement
        first_id = first.submit(sql=long_sql, headers={"Prefer": "respond-async"}).json()["statement_id"]

        def pins():
            return [monitor.scalar(sql="SELECT running_fragments FROM hardcharger_cluster_members() WHERE this_node")
                    for monitor in monitors]

        assert eventually(check=lambda: all(pins()), timeout=15 * TIMEOUT_SCALE), pins()
        short_sql = f"SELECT g, count(*) FROM read_parquet('{source}') GROUP BY g ORDER BY g"
        second_id = second.submit(sql=short_sql, headers={"Prefer": "respond-async"}).json()["statement_id"]
        assert eventually(check=lambda: (second.status(statement_id=second_id).get("distribution") or {}).get("admission"),
                          timeout=10 * TIMEOUT_SCALE), second.status(statement_id=second_id)
        started = time.monotonic()
        response = first.http.post(url=f"{first.url}/statements/{first_id}/cancel", headers=first.headers())
        assert response.status_code == 202
        assert first.wait_done(statement_id=first_id, timeout=5 * TIMEOUT_SCALE)["state"] == "cancelled"
        document = second.wait_done(statement_id=second_id, timeout=5 * TIMEOUT_SCALE)
        assert document["state"] == "succeeded" and document["distribution"]["fragments"], document
        assert time.monotonic() - started < 5 * TIMEOUT_SCALE
        result = second.result(statement_id=second_id)
        assert result.status_code == 200
        from chargewire_client import read_table
        counts = read_table(content=result.content)
        assert counts.num_rows == 7 and sum(counts.columns[1].to_pylist()) == 2_400_000
        assert eventually(check=lambda: not any(pins()), timeout=5 * TIMEOUT_SCALE), pins()
    finally:
        close_all(sessions=monitors + readers)


def test_cancel_with_an_unread_result_admits_another_coordinator(launcher, tmp_path, record_property):
    """Leave the client's Arrow response open until the waiting query has all its rows."""
    nodes = plan_cluster(launcher=launcher, args=["--memory-limit", "512MiB", "--cluster-stream-idle-seconds", "4"])
    first, second = watchers(nodes=nodes[:2])
    monitors = watchers(nodes=nodes)

    def pins():
        return [m.scalar(sql="SELECT running_fragments FROM hardcharger_cluster_members() WHERE this_node")
                for m in monitors]

    def backed_up():
        # The gather has run out of room for incoming batches. A response header
        # alone would not prove that the stalled client has blocked the workers.
        return any(r.get("message") == "a stream's reader has no room: its rows are taken slowly until it has"
                   for r in nodes[0].running.log_records())

    try:
        for client in (first, second):
            client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1")
        files = files_of(tmp_path=tmp_path, files=6, rows=350_000)
        scan = f"SELECT i, repeat(s, 8) AS padded FROM read_parquet('{files}')"
        aggregate = f"SELECT g, count(*) AS n FROM read_parquet('{files}') GROUP BY g ORDER BY g"
        with first.http.stream(method="POST", url=f"{first.url}/statements", json={"sql": scan},
                               headers=first.headers(Accept=ARROW_STREAM), timeout=60 * TIMEOUT_SCALE) as response:
            assert response.status_code == 200 and response.headers["content-type"].startswith(ARROW_STREAM)
            first_id = response.headers["Chargewire-Statement-Id"]
            assert eventually(check=backed_up, timeout=15), "the gather did not back up"
            second_id = second.submit(sql=aggregate, headers={"Prefer": "respond-async"}).json()["statement_id"]

            def waiting_for_memory():
                progress = second.status(statement_id=second_id).get("distribution") or {}
                return (progress.get("admission") or {}).get("resource") == "memory"

            assert eventually(check=waiting_for_memory, timeout=10)
            assert all(pins()), pins()
            started = time.monotonic()
            cancel = first.http.post(url=f"{first.url}/statements/{first_id}/cancel", headers=first.headers())
            assert cancel.status_code == 202
            state = first.wait_done(statement_id=first_id, timeout=5 * TIMEOUT_SCALE)["state"]
            assert state == "cancelled"
            record_property(name="cancel_seconds", value=time.monotonic() - started)
            done = second.wait_done(statement_id=second_id, timeout=5 * TIMEOUT_SCALE)
            assert done["state"] == "succeeded"
            assert fragment_nodes(doc=done) == ["node-a", "node-b", "node-c"]
            assert "admission" not in done["distribution"]
            result = second.result(statement_id=second_id)
            assert result.status_code == 200
            counts = read_table(content=result.content)
            assert counts.to_pylist() == [{"g": g, "n": 300_000} for g in range(7)]
            assert eventually(check=lambda: not any(pins()), timeout=5), pins()
            elapsed = time.monotonic() - started
            record_property(name="cancel_to_result_and_release_seconds", value=elapsed)
            assert elapsed < 5 * TIMEOUT_SCALE
    finally:
        close_all(sessions=[first, second, *monitors])


def test_a_cancelled_statement_leaves_nothing_on_any_node(three, tmp_path):
    nodes, client = three
    files = files_of(tmp_path, rows=1_500_000)
    sql = gathered(files)
    sessions = watchers(nodes)
    try:
        before = [memory(w) for w in sessions]
        client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1")
        response = client.submit(sql=sql, headers={"Prefer": "respond-async"})
        statement_id = response.json()["statement_id"]
        # Cancelled while every node runs its share.
        assert eventually(check=lambda: all(busy(w) for w in sessions[1:]), timeout=20 * TIMEOUT_SCALE)
        began = time.monotonic()
        response = client.http.post(url=f"{client.url}/statements/{statement_id}/cancel", headers=client.headers())
        assert response.status_code == 202, response.text
        document = client.wait_done(statement_id=statement_id, timeout=60 * TIMEOUT_SCALE)
        assert document["state"] == "cancelled", document
        assert time.monotonic() - began < 5 * TIMEOUT_SCALE
        assert eventually(check=lambda: all(not busy(w) for w in sessions), timeout=10 * TIMEOUT_SCALE), [busy(w) for w in sessions]
        assert eventually(check=lambda: all(memory(w) <= b + (32 << 20) for w, b in zip(sessions, before)),
                          timeout=10 * TIMEOUT_SCALE), ([memory(w) for w in sessions], before)
        # The cluster answers after it.
        client.execute(sql="SET hardcharger.distribution='off'")
        assert client.scalar(sql="SELECT 41 + 1") == 42
    finally:
        close_all(sessions)


def test_a_reader_with_no_room_for_a_while_loses_no_stream(launcher, tmp_path):
    """A node drops a result stream whose reader takes nothing of it for cluster_stream_idle_seconds: that
    reader is taken for gone. A reader that is only held back (here its own client reads nothing for four
    times as long; a statement that is busy with another of its inputs is held back the same way) goes on
    taking a little of each stream, and gets every row. (The nodes dropped their streams, and the statement
    failed with "reading node ...'s rows failed: statement_cancelled: the statement was cancelled (client)".)"""
    idle = 2
    nodes = plan_cluster(launcher, args=["--cluster-stream-idle-seconds", str(idle)])
    client = nodes[0].running.admin()
    try:
        rows = 1_000_000
        files = files_of(tmp_path, rows=rows)
        total = 6 * rows
        client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1")
        sql = f"SELECT i, s FROM read_parquet('{files}')"
        assert "on every node -> gather" in explain(client, sql)["placement"], explain(client, sql)
        pause = 4 * idle * max(1.0, TIMEOUT_SCALE)
        with client.http.stream(method="POST", url=f"{client.url}/statements", json={"sql": sql}, timeout=300,
                                headers=client.headers(Accept=ARROW_STREAM)) as response:
            assert response.status_code == 200 and response.headers["content-type"].startswith(ARROW_STREAM), response.read()
            statement_id = response.headers["Chargewire-Statement-Id"]
            # The client takes nothing: the statement's rows back up into the nodes' streams, which stand
            # still for longer than a node keeps a stream nobody takes anything of.
            time.sleep(pause)
            try:
                body = response.read()
            except httpx.RemoteProtocolError:
                document = client.wait_done(statement_id=statement_id, timeout=30 * TIMEOUT_SCALE)
                pytest.fail(f"the statement failed after its reader had no room for {pause} s: {document.get('error')}")
        table = read_table(content=body)
        assert table.num_rows == total, table.num_rows
        assert pc.sum(table.column("i")).as_py() == total * (total - 1) // 2
        assert pc.min_max(pc.utf8_length(table.column("s"))).as_py() == {"min": 32, "max": 32}
        # The pause did what it is there for: the streams stood still, and the reader kept them.
        kept = [record for record in nodes[0].running.log_records()
                if record.get("message") == "a stream's reader has no room: its rows are taken slowly until it has"]
        assert kept, "no stream stood still for long enough"
        dropped = [(node.node_name, record) for node in nodes[1:] for record in node.running.log_records()
                   if record.get("message") == "statement cancelled" and record.get("reason") == "client"]
        assert not dropped, dropped
        client.execute(sql="SET hardcharger.distribution='off'")
        assert client.scalar(sql="SELECT 41 + 1") == 42
    finally:
        close_all([client])


def exchange_stages(watcher):
    row = watcher.rows(sql="SELECT stages, stages_released_by_lease FROM hardcharger_cluster_exchange_endpoint()")[0]
    return row["stages"], row["stages_released_by_lease"]


def test_a_dead_coordinators_statements_and_stages_are_let_go_within_the_lease(three, tmp_path):
    nodes, client = three
    files = files_of(tmp_path, rows=1_500_000)
    workers = watchers(nodes[1:])
    try:
        before = [memory(w) for w in workers]
        # A distributed statement, and an exchange whose consumers are still to come, both in flight.
        client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1")
        client.submit(sql=gathered(files), headers={"Prefer": "respond-async"})
        q = lambda x: "'" + x.replace("'", "''") + "'"  # noqa: E731
        other = nodes[0].running.admin()
        other.submit(sql="SELECT * FROM hardcharger_cluster_exchange_run("
                         f"{q('SELECT i AS k FROM range(3000000000) t(i) WHERE hash(i) % 1000000007 = 0')}, 'k', "
                         f"{q('SELECT count(*) AS n FROM {exchange}')})", headers={"Prefer": "respond-async"})
        assert eventually(check=lambda: all(busy(w) for w in workers), timeout=20 * TIMEOUT_SCALE)
        assert eventually(check=lambda: all(exchange_stages(w)[0] >= 1 for w in workers), timeout=20 * TIMEOUT_SCALE)
        nodes[0].running.process.kill()
        killed = time.monotonic()
        lease = 2 * NODE_TIMEOUT
        assert eventually(check=lambda: all(not busy(w) and exchange_stages(w)[0] == 0 for w in workers),
                          timeout=(lease + 10) * TIMEOUT_SCALE), [(busy(w), exchange_stages(w)) for w in workers]
        print(f"workers let go of a dead coordinator's work {time.monotonic() - killed:.1f} s after it died (lease {lease} s)")
        assert eventually(check=lambda: all(memory(w) <= b + (32 << 20) for w, b in zip(workers, before)),
                          timeout=10 * TIMEOUT_SCALE), ([memory(w) for w in workers], before)
    finally:
        close_all(workers)


def sessions_ended_by_lease(watcher):
    return int(watcher.scalar(sql="SELECT sessions_ended_by_lease FROM hardcharger_cluster_exchange_endpoint()"))


@pytest.mark.skipif(sys.platform == "win32", reason="freezes a process with SIGSTOP")
def test_a_frozen_coordinators_sessions_on_the_nodes_end_within_the_lease(three, tmp_path):
    """A coordinator that stops reading without closing anything (frozen: its connections stay open) leaves
    its fragments on the nodes with rows nobody reads, and no request of its in flight to fail. Each node
    ends the sessions that coordinator opened there once it has been gone half the lease, not at the
    session's idle timeout (a quarter of an hour)."""
    nodes, client = three
    files = files_of(tmp_path, rows=1_500_000)
    workers = watchers(nodes[1:])
    pid = nodes[0].running.process.pid
    try:
        before = [memory(w) for w in workers]
        client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1")
        # Every row of the nodes' shares comes back: far more than a stream holds when nobody reads it.
        sql = f"SELECT i, s, md5(s) AS m FROM read_parquet('{files}') WHERE {HEAVY} AND {HEAVY.replace('(s)', '(s || i)')}"
        first = client.submit(sql=sql, headers={"Prefer": "respond-async"}).json()["statement_id"]
        assert eventually(check=lambda: all(busy(w) for w in workers), timeout=20 * TIMEOUT_SCALE)
        lease = 2 * NODE_TIMEOUT
        # While the coordinator lives, its sessions stay, however long they run (each node's share takes
        # longer than the lease here).
        time.sleep(lease * 1.5)
        assert all(sessions_ended_by_lease(w) == 0 for w in workers), [sessions_ended_by_lease(w) for w in workers]
        # The client's session runs one statement at a time: on a slow runner the first can still be running
        # (macOS CI: 27 s), and the second would wait behind it. It ends first, cancelled if need be.
        if client.status(statement_id=first)["state"] not in TERMINAL:
            response = client.http.post(url=f"{client.url}/statements/{first}/cancel", headers=client.headers())
            assert response.status_code in (202, 409), response.text
        client.wait_done(statement_id=first, timeout=60 * TIMEOUT_SCALE)
        # Then the same statement again, and the coordinator freezes in the middle of it: once its
        # share runs on every node (a session that was not running before; the first statement's
        # shares may still be, and busy() alone let the freeze land before node-c's share began).
        earlier = [{r["session_id"] for r in busy(w)} for w in workers]
        client.submit(sql=sql, headers={"Prefer": "respond-async"})
        assert eventually(check=lambda: all({r["session_id"] for r in busy(w)} - seen for w, seen in zip(workers, earlier)),
                          timeout=20 * TIMEOUT_SCALE)
        os.kill(pid, signal.SIGSTOP)
        frozen = time.monotonic()
        assert eventually(check=lambda: all(not busy(w) for w in workers), timeout=(lease + 10) * TIMEOUT_SCALE), \
            [busy(w) for w in workers]
        print(f"nodes ended a frozen coordinator's sessions {time.monotonic() - frozen:.1f} s after it froze (lease {lease} s)")
        assert all(sessions_ended_by_lease(w) >= 1 for w in workers), [sessions_ended_by_lease(w) for w in workers]
        ended = [r for w in nodes[1:] for r in w.running.log_records() if r.get("message") == "a lost node's session here was ended"]
        assert ended and all(r["coordinator"] == "node-a" for r in ended), ended
        assert eventually(check=lambda: all(memory(w) <= b + (32 << 20) for w, b in zip(workers, before)),
                          timeout=10 * TIMEOUT_SCALE), ([memory(w) for w in workers], before)
    finally:
        os.kill(pid, signal.SIGKILL)
        close_all(workers)


SLOW_LINES = "length(md5(md5(md5(md5(md5(md5(l_comment))))))) = 32"


@pytest.fixture
def tpch_three(launcher):
    """Three nodes over the harness's TPC-H SF1 lake (32 files a table), node timeout as above."""
    import cluster_harness as h
    data = h.tpch_data(scale=1, files=32)
    cluster = h.start_cluster(launcher, count=3, threads=2, memory="2GiB", env_for=lambda name: h.PLAN_AS_LARGE,
                              args=["--cluster-node-timeout-seconds", str(NODE_TIMEOUT)])
    h.attach_data(cluster, data, "lake")
    client = cluster.coordinator.running.admin()
    # The plan waits for the distinct counts it asks for: the one that knows its groups hashes them
    # (scale factor 1 planned as a larger one would be: PLAN_AS_LARGE).
    client.execute(sql="SET hardcharger.race_delay_ms=-1; SET hardcharger.ndv_background=false")
    yield cluster.nodes, client
    close_all([client])


def test_a_worker_killed_while_it_sends_through_a_hash_exchange_costs_a_retry(tpch_three):
    nodes, client = tpch_three
    # Every node sends its share of the lines by order (no node has all of an order's lines); the node that
    # gets an order counts it whole. Slow the scan to leave time to observe the sending stage.
    sql = (f"SELECT l_orderkey, count(*) AS n, sum(l_quantity) AS q FROM lineitem WHERE {SLOW_LINES} "
           f"GROUP BY l_orderkey ORDER BY n DESC, q DESC, l_orderkey LIMIT 10")
    expected = one_node(client=client, sql=sql)
    client.execute(sql="SET hardcharger.distribution='force'")
    placement = explain(client=client, sql=sql)["placement"]
    assert "on every node -> hash" in placement.splitlines()[0], placement
    rows, doc = run_query(session=client, sql=sql)
    assert_same_result(expected=expected, actual=rows)
    stage_on_worker(document=doc, kind="exchange")
    # A timer based on the first run can fire after a faster repeat has finished.
    # Watch node-c's live exchange instead. Its byte counter excludes heartbeats
    # and control frames. The optional object-store harness buffers batches until
    # commit, so watch for a pinned producer in an active stage in that mode.
    watcher = nodes[2].running.admin()
    try:
        endpoint = "hardcharger_cluster_exchange_endpoint()"
        assert eventually(check=lambda: exchange_stages(watcher=watcher)[0] == 0)
        before = watcher.rows(sql=f"SELECT bytes_sent, endpoint = '' AS object_store FROM {endpoint}")[0]
        if before["object_store"]:
            producing = "(SELECT running_fragments > 0 FROM hardcharger_cluster_members() WHERE this_node)"
        else:
            assert before["bytes_sent"] > 0
            producing = f"bytes_sent > {before['bytes_sent']}"
        with ThreadPoolExecutor(max_workers=1) as pool:
            repeat = pool.submit(run_query, session=client, sql=sql + " -- kill during exchange")
            deadline = time.monotonic() + 60 * TIMEOUT_SCALE
            while not repeat.done() and time.monotonic() < deadline:
                if watcher.scalar(sql=f"SELECT stages > 0 AND {producing} FROM {endpoint}"):
                    nodes[2].running.process.kill()
                    nodes[2].running.process.wait(timeout=10 * TIMEOUT_SCALE)
                    break
                time.sleep(0.01)
            else:
                if repeat.done():
                    repeat.result()  # surface an execution failure before diagnosing a missed stage
                pytest.fail(reason="did not observe node-c producing the hash exchange")
            rows, doc = repeat.result(timeout=180 * TIMEOUT_SCALE)
    finally:
        close_all(sessions=[watcher])
    assert_same_result(expected=expected, actual=rows)
    retries = lost_logs(node=nodes[0])
    assert [(r["lost"], r["attempt"]) for r in retries] == [("node-c", "1")]
    assert any(stage.get("attempt") == 2 for stage in doc["distribution"]["stages"])
    stage_on_worker(document=doc, kind="exchange")
    assert last_run_nodes(doc=doc) == ["node-a", "node-b"]
    workers = watchers(nodes=nodes[:2])
    try:
        assert eventually(check=lambda: all(not busy(watcher=w) and exchange_stages(watcher=w)[0] == 0 for w in workers),
                          timeout=10 * TIMEOUT_SCALE), [(len(busy(watcher=w)), exchange_stages(watcher=w)) for w in workers]
    finally:
        close_all(sessions=workers)


def test_a_limit_ends_the_stages_of_a_hash_exchange_on_every_node(tpch_three):
    nodes, client = tpch_three
    # Any ten orders' counts: the result has them once the nodes counted their orders, and the statement's
    # stages are let go on every node when it ends.
    sql = f"SELECT l_orderkey, count(*) AS n FROM lineitem WHERE {SLOW_LINES} GROUP BY l_orderkey LIMIT 10"
    client.execute(sql="SET hardcharger.distribution='force'")
    assert "on every node -> hash" in explain(client, sql)["placement"].splitlines()[0], explain(client, sql)["placement"]
    rows, doc = run_query(session=client, sql=sql)
    assert len(rows) == 10, rows
    got = {r["l_orderkey"]: r["n"] for r in rows.to_pylist()}
    keys = ", ".join(str(k) for k in got)
    whole = one_node(client, f"SELECT l_orderkey, count(*) AS n FROM lineitem WHERE {SLOW_LINES} AND l_orderkey IN ({keys}) GROUP BY l_orderkey")
    assert {r["l_orderkey"]: r["n"] for r in whole.to_pylist()} == got
    workers = watchers(nodes)
    try:
        assert eventually(check=lambda: all(not busy(w) and exchange_stages(w)[0] == 0 for w in workers), timeout=10 * TIMEOUT_SCALE), \
            [(busy(w), exchange_stages(w)) for w in workers]
    finally:
        close_all(workers)


@pytest.mark.test_hooks
def test_a_feeding_stage_cancels_other_workers_on_its_first_error(launcher, tmp_path):
    assert_test_hooks()
    control = tmp_path / "stage-control"
    nodes = plan_cluster(launcher=launcher, env={**h.PLAN_AS_LARGE, STAGE_FILE: str(control)})
    client = nodes[0].running.admin()
    try:
        files = files_of(tmp_path=tmp_path, rows=100_000)
        sql = (f"SELECT i % 100003 AS k, count(*) AS n FROM read_parquet('{files}') "
               "GROUP BY k ORDER BY n DESC, k LIMIT 10")
        client.execute(sql="SET hardcharger.race_delay_ms=-1; SET hardcharger.ndv_background=false; "
                           "SET hardcharger.distribution='force'")
        _, reference = run_query(session=client, sql=sql)
        stage = stage_on_worker(document=reference, kind="exchange")
        hold_c = f"node-c:{stage}:hold"
        control.write_text(data=f"{hold_c}\nnode-b:{stage}:hold")
        response = client.submit(sql=sql, headers={"Prefer": "respond-async"})
        assert response.status_code in (200, 201, 202), response.text
        statement = response.json()["statement_id"]
        assert eventually(check=lambda: all(worker_reached(node=node, stage=stage) for node in nodes[1:]), timeout=30)
        # Replace atomically so node-c never sees an empty or partially rewritten file.
        update = tmp_path / "stage-update"
        update.write_text(data=f"{hold_c}\nnode-b:{stage}:fail")
        update.replace(target=control)
        ended = client.wait_done(statement_id=statement, timeout=10 * TIMEOUT_SCALE)
        assert ended["state"] == "failed", ended
        assert "injected stage failure on node-b" in ended["error"]["detail"], ended
    finally:
        control.unlink(missing_ok=True)
        close_all(sessions=[client])
