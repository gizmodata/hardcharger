"""Phase 1, first milestone: one aggregate query across the cluster's nodes, with no planner
yet. Every node runs the same fragment on its own share of the files
(HARDCHARGER_CLUSTER_RANK() / HARDCHARGER_CLUSTER_SIZE()), exports aggregate states, the
states travel between nodes as a Chargewire result (hardcharger_cluster_query), and the
asking node merges them with combine() and finalize(). The answer is the single node's,
exactly. The membership and trust the fragments ride on are test_cluster.py's.

Found here: an aggregate with ORDER BY (string_agg(k ORDER BY i)) cannot be rebuilt from
its Arrow-carried value with to_aggregate_state(value, 'string_agg', ...): the ordered
form's state is the sorted-aggregate wrapper's, and the rebuild as the plain function gives
a wrong merge (the merged text came out ten times too long). Ordered aggregates stay out of
the distributable class until the rebuild carries the ORDER BY, or the state travels as an
AGGREGATE_STATE type end to end."""

import os
import pathlib
import time
import uuid

import duckdb
import pytest

import cluster_harness as h
from conftest import TIMEOUT_SCALE, free_port
from test_cluster import alive_names, eventually, pki, start_node, two_nodes  # noqa: F401 (pki is a fixture)
from test_cluster_tpcds import run_query


def exchanged(document) -> bool:
    """Whether a stage of the statement sent its rows between the nodes."""
    return "exchange" in [stage["kind"] for stage in document["distribution"]["stages"]]

FRAGMENT = """
    SELECT g, sum(i) EXPORT_STATE AS s_sum, count(*) EXPORT_STATE AS s_cnt,
           approx_count_distinct(k) EXPORT_STATE AS s_hll, avg(i) EXPORT_STATE AS s_avg,
           max(k) EXPORT_STATE AS s_max
    FROM read_parquet('{files}', filename = true)
    WHERE hash(filename) % HARDCHARGER_CLUSTER_SIZE() = HARDCHARGER_CLUSTER_RANK()
    GROUP BY g"""

MERGE = """
    SELECT g,
           finalize(list_reduce(list(to_aggregate_state(s_sum::VARIANT, 'sum', ['BIGINT'])), lambda x, y: combine(x, y))) AS total,
           finalize(list_reduce(list(to_aggregate_state(s_cnt::VARIANT, 'count', [])), lambda x, y: combine(x, y))) AS n,
           finalize(list_reduce(list(to_aggregate_state(s_hll::VARIANT, 'approx_count_distinct', ['VARCHAR'])), lambda x, y: combine(x, y))) AS nd,
           finalize(list_reduce(list(to_aggregate_state(s_avg::VARIANT, 'avg', ['BIGINT'])), lambda x, y: combine(x, y))) AS mean,
           finalize(list_reduce(list(to_aggregate_state(s_max::VARIANT, 'max', ['VARCHAR'])), lambda x, y: combine(x, y))) AS top,
           count(*) AS fragments, list(node_name ORDER BY node_name) AS nodes
    FROM hardcharger_cluster_query(?)
    GROUP BY g ORDER BY g"""

SINGLE = """
    SELECT g, sum(i) AS total, count(*) AS n, approx_count_distinct(k) AS nd, avg(i) AS mean, max(k) AS top
    FROM read_parquet('{files}') GROUP BY g ORDER BY g"""


@pytest.mark.parametrize(argnames="resource", argvalues=["worker_slots", "working_memory"])
def test_two_coordinators_wait_for_the_same_nodes_capacity(launcher, pki, tmp_path, resource):
    import concurrent.futures
    import httpx
    from chargewire_client import Client
    from test_cluster import member_token

    files = make_data(tmp_path=tmp_path)
    query = f"SELECT g, sum(i) AS total FROM read_parquet('{files}') GROUP BY g ORDER BY g"
    # Each coordinator occupies its node's sole general statement slot. Its
    # own workers and the other coordinator's workers must still make progress.
    cluster_id, a, b = two_nodes(launcher=launcher, pki=pki, env={
        "HARDCHARGER_MAX_CONCURRENT_STATEMENTS": "1", "HARDCHARGER_ADMIN_BYPASS_QUEUE_DEFAULT": "false",
        "HARDCHARGER_MEMORY_LIMIT": "2GiB", "HARDCHARGER_INIT_SQL_COMMANDS": "SET threads = 2",
    })
    assert eventually(check=lambda: alive_names(node=a) == alive_names(node=b) == {"node-a", "node-b"})
    # One coordinator runs on the ordinary client listener. The other is a directly
    # authenticated session on the cluster listener and occupies one of its threads.
    direct = Client(base_url=b.cluster_url, token=b.running.token())
    direct.http.close()
    direct.http = httpx.Client(base_url=b.cluster_url, verify=pki.context(identity=a.identity), timeout=60 * TIMEOUT_SCALE)
    clients = [a.running.admin(), direct.new_session()]
    probe = direct.new_session()
    try:
        probe.execute(sql="SET hardcharger.max_queue_wait = 1")
        clients[0].execute(sql="SET hardcharger.distribution = 'off'")
        expected = clients[0].query(sql=query)
        for client in clients:
            client.execute(sql="SET hardcharger.distribution = 'force'; SET hardcharger.race_delay_ms = -1")
        ready = next(record for record in b.running.log_records() if record.get("message") == "Hardcharger is ready")
        # 2 GiB less the stream reservation leaves 1.875 GiB in DuckDB. The
        # shared half holds seven 128 MiB working sets, far fewer than the port slots.
        worker_slots = int(ready["cluster_port_engine_threads"]) // 2
        held_slots = worker_slots if resource == "worker_slots" else 7
        attempt = str(uuid.uuid4())
        path = f"{b.cluster_url}/hardcharger/cluster/v1/admission"
        token = member_token(cluster_id=cluster_id, node_name="node-a", bound_to=a.identity)
        with httpx.Client(verify=pki.context(identity=a.identity), headers={"Authorization": f"Bearer {token}"}) as http:
            held = http.post(url=f"{path}/acquire/{attempt}/{held_slots}")
            assert held.status_code == 200, held.text
            with concurrent.futures.ThreadPoolExecutor(max_workers=2) as workers:
                try:
                    runs = [workers.submit(run_query, session=client, sql=query) for client in clients]

                    def waiting(node):
                        return any(record.get("message") == "distributed statement waiting for worker capacity"
                                   and record.get("node") == "node-b" for record in node.running.log_records())

                    assert eventually(check=lambda: waiting(node=a) and waiting(node=b))
                    assert all(not run.done() for run in runs)
                    if resource == "working_memory":
                        # Even both queries together would fit in node-b's free worker slots.
                        demands = [next(int(record["slots"]) for record in node.running.log_records()
                                        if record.get("message") == "distributed statement waiting for worker capacity"
                                        and record.get("node") == "node-b") for node in (a, b)]
                        assert held_slots + sum(demands) < worker_slots
                    # The direct listener keeps the ordinary caller's SQL quota.
                    assert "max_queue_wait" in probe.error(sql="SELECT 42")["detail"]
                finally:
                    released = http.post(url=f"{path}/release/{attempt}/0")
                    assert released.status_code == 200, released.text
                for run in runs:
                    answer, document = run.result(timeout=60 * TIMEOUT_SCALE)
                    assert answer.equals(other=expected)
                    assert document["distribution"]["stages"], document
    finally:
        probe.close()
        for client in clients:
            client.close()
            client.client.close()


def test_distributed_wait_reports_capacity_fifo_and_timeout(launcher, pki, tmp_path):
    import json
    import httpx
    from test_cluster import member_token

    files = make_data(tmp_path=tmp_path)
    sql = f"SELECT g, sum(i) AS total FROM read_parquet('{files}') GROUP BY g ORDER BY g"
    cluster_id, a, b = two_nodes(
        launcher=launcher, pki=pki,
        args_a=["--enable-instrumentation", "--instrumentation-db-path", str(object=tmp_path / "monitor.duckdb")],
        env={"HARDCHARGER_MEMORY_LIMIT": "2GiB", "HARDCHARGER_INIT_SQL_COMMANDS": "SET threads = 2"},
    )
    assert eventually(check=lambda: alive_names(node=a) == alive_names(node=b) == {"node-a", "node-b"})
    monitor = a.running.admin()
    first, second = a.running.admin(), a.running.admin()
    for client in (first, second):
        client.execute(sql="SET hardcharger.distribution = 'force'; SET hardcharger.race_delay_ms = -1")
    # The first client inherits the administrator's default. The second overrides it.
    monitor.execute(sql=f"SET GLOBAL hardcharger.distribution_admission_timeout = {int(3 * TIMEOUT_SCALE)}")
    second.execute(sql="SET hardcharger.distribution_admission_timeout = 0")

    def submit(client):
        response = client.submit(sql=sql, headers={"Prefer": "respond-async"})
        return response.json()["statement_id"]

    def wait_for(client, statement, reason, ahead):
        def queued():
            doc = client.status(statement_id=statement)
            distribution = doc.get("distribution") or {}
            blocked = distribution.get("admission") or {}
            return (distribution.get("state") == "queued" and blocked.get("resource") == reason
                    and blocked.get("ahead") == ahead and blocked.get("node") == "node-b"
                    and blocked.get("slots", 0) > 0)

        assert eventually(check=queued), client.status(statement_id=statement)
        rows = monitor.rows(sql=f"SELECT status, distribution FROM hardcharger_live_queries() "
                                f"WHERE statement_id = '{statement}'")
        assert rows and rows[0]["status"] == "queued", rows
        assert json.loads(s=rows[0]["distribution"])["admission"]["resource"] == reason

    path = f"{b.cluster_url}/hardcharger/cluster/v1/admission"
    token = member_token(cluster_id=cluster_id, node_name="node-a", bound_to=a.identity)
    attempt = str(object=uuid.uuid4())
    with httpx.Client(verify=pki.context(identity=a.identity), headers={"Authorization": f"Bearer {token}"}) as http:
        # Hold node-b's working memory while leaving its physical slots available.
        assert http.post(url=f"{path}/acquire/{attempt}/7").status_code == 200
        try:
            first_id = submit(client=first)
            wait_for(client=first, statement=first_id, reason="memory", ahead=0)
            second_id = submit(client=second)
            wait_for(client=second, statement=second_id, reason="fifo", ahead=1)
            ended = first.wait_done(statement_id=first_id, timeout=10 * TIMEOUT_SCALE)
            assert ended["error"]["code"] == "statement_timeout", ended
            assert "node-b" in ended["error"]["detail"] and "memory" in ended["error"]["detail"], ended
            assert monitor.scalar(sql=f"SELECT status FROM hardcharger_live_queries() "
                                      f"WHERE statement_id = '{first_id}'") == "timeout"
            wait_for(client=second, statement=second_id, reason="memory", ahead=0)
            response = second.http.post(url=f"{second.url}/statements/{second_id}/cancel", headers=second.headers())
            assert response.status_code == 202
            assert second.wait_done(statement_id=second_id)["state"] == "cancelled"
        finally:
            assert http.post(url=f"{path}/release/{attempt}/0").status_code == 200
    # The timed out and cancelled statements must both leave the queue.
    monitor.execute(sql="RESET GLOBAL hardcharger.distribution_admission_timeout")
    table, doc = run_query(session=first, sql=sql)
    assert table.num_rows == 5 and "admission" not in doc["distribution"]


def test_an_aggregate_runs_across_the_nodes_and_matches_one_node(launcher, pki, tmp_path):
    data = tmp_path / "data"
    data.mkdir()
    con = duckdb.connect()
    for f in range(8):
        con.execute(f"COPY (SELECT range AS i, range % 5 AS g, 'k' || (range % 97) AS k "
                    f"FROM range({f * 50000}, {(f + 1) * 50000})) TO '{data / f'part-{f}.parquet'}' (FORMAT parquet)")
    cluster_id, a, b = two_nodes(launcher, pki)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin = a.running.admin()
    assert admin.rows(sql="SELECT HARDCHARGER_CLUSTER_RANK() AS rank, HARDCHARGER_CLUSTER_SIZE() AS size") == [{"rank": 0, "size": 2}]
    assert b.running.admin().scalar(sql="SELECT HARDCHARGER_CLUSTER_RANK()") == 1
    # This hand-written fragment splits by filename hash, unlike the planner's balanced
    # assignments. Arbitrary temporary paths can all hash to one node. Use the server's
    # hash to give each node four files, keeping the two-contributor assertion meaningful.
    for index, original in enumerate(sorted(data.glob("*.parquet"))):
        for salt in range(100):
            candidate = data / f"share-{index}-{salt}.parquet"
            rank = admin.scalar(sql="SELECT hash($filename) % 2", parameters={"filename": str(candidate)})
            if rank == index % 2:
                original.rename(target=candidate)
                break
        else:
            pytest.fail("could not assign a fixture file to its node")
    files = str(data / "*.parquet")
    merged = admin.rows(sql=MERGE, parameters=[FRAGMENT.format(files=files)])
    # The reference answer from one node: the planner would distribute this one too.
    admin.execute(sql="SET hardcharger.distribution = 'off'")
    single = admin.rows(sql=SINGLE.format(files=files))
    admin.execute(sql="SET hardcharger.distribution = 'auto'")
    assert len(merged) == 5 and len(single) == 5
    for distributed, local in zip(merged, single):
        assert distributed["fragments"] == 2 and distributed["nodes"] == ["node-a", "node-b"], distributed
        for column in ("g", "total", "n", "nd", "mean", "top"):
            assert distributed[column] == local[column], (column, distributed, local)
    # Each node scanned its share and only its share: the eight files split by hash.
    shares = admin.rows(sql="SELECT node_name, files FROM hardcharger_cluster_query(?) ORDER BY node_name",
                        parameters=[f"SELECT count(DISTINCT filename) AS files FROM read_parquet('{files}', filename = true) "
                                    "WHERE hash(filename) % HARDCHARGER_CLUSTER_SIZE() = HARDCHARGER_CLUSTER_RANK()"])
    assert sum(r["files"] for r in shares) == 8 and all(r["files"] >= 1 for r in shares), shares


def test_outside_a_cluster_a_node_is_rank_zero_of_one(launcher):
    running = launcher.start()
    assert running.admin().rows(sql="SELECT HARDCHARGER_CLUSTER_RANK() AS rank, HARDCHARGER_CLUSTER_SIZE() AS size") == [{"rank": 0, "size": 1}]


# ---- The planner: a plain statement, distributed by the server ----

def make_data(tmp_path, files: int = 8, rows: int = 50000):
    data = tmp_path / "data"
    data.mkdir(exist_ok=True)
    con = duckdb.connect()
    for f in range(files):
        con.execute(f"COPY (SELECT range AS i, range % 5 AS g, 'k' || (range % 97) AS k, range % 2 = 0 AS even "
                    f"FROM range({f * rows}, {(f + 1) * rows})) TO '{data / f'part-{f}.parquet'}' (FORMAT parquet)")
    return str(data / "*.parquet")


def test_the_planner_distributes_an_aggregate_statement(launcher, pki, tmp_path):
    files = make_data(tmp_path)
    # Placed at the files' own size: five groups stay five however large the files are, and
    # costing their ten partial rows a thousand times over (PLAN_AS_LARGE) makes a plan of them
    # that no table of any size gets (sent by hash to be finished on both nodes).
    cluster_id, a, b = two_nodes(launcher, pki)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin = a.running.admin()
    admin.execute(sql="SET hardcharger.race_delay_ms = -1")  # auto's own plan, not the one-node race
    # The plan below is the one made with the sketch of g (five groups), not the first one's
    # guess while it is being taken (as many groups as DuckDB guesses: 80,000).
    admin.execute(sql="SET hardcharger.ndv_background = false")
    statement = (f"SELECT g, sum(i) AS total, count(*) AS n, avg(i) AS mean, max(k) AS top, "
                 f"sum(i) / count(*) AS ratio, count(*) FILTER (WHERE even) AS evens, "
                 f"CASE WHEN min(i) < 10 THEN 'low' ELSE 'high' END AS band "
                 f"FROM read_parquet('{files}') WHERE i % 3 <> 1 GROUP BY g HAVING count(*) > 10 ORDER BY total DESC LIMIT 3")
    # The plan: shared out to both nodes (under force: at this size one node is the cheaper plan).
    admin.execute(sql="SET hardcharger.distribution = 'force'")
    plan = {r["item"]: r["value"] for r in admin.rows(sql=f"EXPLAIN DISTRIBUTED {statement}")}
    assert plan["eligible"] == "true" and plan["would_distribute"] == "true" and plan["planner"] == "plan", plan
    assert plan["live_nodes"] == "2" and plan["files"] == "8" and plan["nodes"] == "node-a, node-b", plan
    assert plan["placement"].startswith("stage 0: partial AGGREGATE, on every node -> gather"), plan
    # Off: the statement runs here; force: across the nodes; auto: as it chooses; all give the single node's rows.
    admin.execute(sql="SET hardcharger.distribution = 'off'")
    local = admin.rows(sql=statement)
    admin.execute(sql="SET hardcharger.distribution = 'force'")
    distributed, document = run_query(session=admin, sql=statement)
    assert local == distributed.to_pylist(), (local, distributed)
    assert {f["node"] for f in document["distribution"]["fragments"]} == {"node-a", "node-b"}, document
    admin.execute(sql="SET hardcharger.distribution = 'auto'")
    assert admin.rows(sql=statement) == local
    assert len(local) == 3 and list(local[0]) == ["g", "total", "n", "mean", "top", "ratio", "evens", "band"]
    assert any(r.get("message") == "distributed" for r in a.running.log_records())
    # What the first planner could not take runs across the nodes too, with one node's rows
    # (in any order where the statement gives none).
    for sql in [
        f"SELECT g, count(DISTINCT k) FILTER (WHERE even) AS d FROM read_parquet('{files}') GROUP BY g",
        f"SELECT g, string_agg(k ORDER BY i) AS s FROM read_parquet('{files}') GROUP BY g",
        f"SELECT i, row_number() OVER (ORDER BY i) AS r FROM read_parquet('{files}') ORDER BY i LIMIT 1",
        f"SELECT g, sum(i) FROM read_parquet('{files}') GROUP BY ALL",
    ]:
        admin.execute(sql="SET hardcharger.distribution = 'off'")
        expected = admin.rows(sql=sql)
        admin.execute(sql="SET hardcharger.distribution = 'force'")
        actual, document = run_query(session=admin, sql=sql)
        assert sorted(map(repr, actual.to_pylist())) == sorted(map(repr, expected)), (sql, actual.to_pylist(), expected)
        assert document.get("distribution"), (sql, document)
    # Nothing to share out: force fails, saying why; auto runs it on one node.
    admin.execute(sql="SET hardcharger.distribution = 'force'")
    problem = admin.error(sql="SELECT sum(i) FROM range(10) AS t(i)")
    assert "can't be distributed" in problem["detail"] and "nothing in it can be shared out" in problem["detail"], problem
    admin.execute(sql="SET hardcharger.distribution = 'auto'")
    assert admin.rows(sql="SELECT sum(i) AS s FROM range(10) AS t(i)") == [{"s": 45}]
    # One file can't be shared out: auto leaves it to this node.
    one = str(tmp_path / "data" / "part-0.parquet")
    plan = {r["item"]: r["value"] for r in admin.rows(sql=f"EXPLAIN DISTRIBUTED SELECT g, sum(i) FROM read_parquet('{one}') GROUP BY g")}
    assert plan["would_distribute"] == "false" and plan["reason"] == "one node is the cheaper plan", plan
    before = sum(1 for r in a.running.log_records() if r.get("message") == "distributed")
    assert len(admin.rows(sql=f"SELECT g, sum(i) FROM read_parquet('{one}') GROUP BY g")) == 5
    assert sum(1 for r in a.running.log_records() if r.get("message") == "distributed") == before
    # A statement with no aggregate is a scan every node streams its share of (under force:
    # five rows of files this small are cheaper to read on one node).
    admin.execute(sql="SET hardcharger.distribution = 'force'")
    plan = {r["item"]: r["value"] for r in admin.rows(sql=f"EXPLAIN DISTRIBUTED SELECT i FROM read_parquet('{files}') LIMIT 5")}
    assert plan["eligible"] == "true", plan


def test_a_user_gets_the_same_answer_distributed(launcher, pki, tmp_path):
    """Fragments run on the other node as the user who asked (a token of theirs), not as
    the administrator."""
    files = make_data(tmp_path, files=4)
    cluster_id, a, b = two_nodes(launcher, pki)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    # (Without an access-control store only an administrator may read files, so pat is one;
    # the point is whose name the fragments carry.)
    user = a.running.as_role(role="admin", subject="pat")
    statement = f"SELECT g, sum(i) AS total, count(*) AS n FROM read_parquet('{files}') GROUP BY g ORDER BY g"
    user.execute(sql="SET hardcharger.distribution = 'force'")
    distributed = user.rows(sql=statement)
    user.execute(sql="SET hardcharger.distribution = 'off'")
    assert distributed == user.rows(sql=statement)
    # The fragment ran on node-b as pat: node-b's sessions show pat, never the administrator
    # for this work (node-b's own node sessions aside).
    assert any(r.get("message") == "distributed" and r.get("user") == "pat" for r in a.running.log_records())
    # node-b ran pat's fragment as pat: it validated a token of pat's (the test nodes print no
    # queries), and never signed the administrator in for it.
    validated = [r.get("user") for r in b.running.log_records() if r.get("message") == "Bearer Token was validated successfully"]
    assert "pat" in validated, validated


@pytest.mark.services
def test_a_store_user_runs_distributed_under_its_own_privileges(launcher, pg_store, pki, tmp_path):
    """A store user who is no administrator: with READ FILESYSTEM the fragments run on the
    other node as that user and the answer matches one node; without it the statement is
    refused the same way distributed as on one node, before any node is asked (the token
    node-a mints for the fragments carries the user's privileges, no more)."""
    from rbac import rbac_env
    from test_cluster import start_node
    files = make_data(tmp_path, files=4)
    cluster_id = str(uuid.uuid4())
    env = rbac_env(store_uri=pg_store.new_database())
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, env=env)
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, env=env)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin = a.running.admin()
    admin.execute(sql="CREATE USER pat WITH PASSWORD 'pat-pw-12345'")
    admin.execute(sql="CREATE USER sam WITH PASSWORD 'sam-pw-12345'")
    admin.execute(sql="CREATE ROLE file_readers")
    admin.execute(sql="GRANT READ FILESYSTEM TO file_readers")
    admin.execute(sql="GRANT file_readers TO USER pat")
    pat_token = a.running.token(username="pat", password="pat-pw-12345")
    pat = a.running.client(token=pat_token).new_session()
    sam = a.running.client(token=a.running.token(username="sam", password="sam-pw-12345")).new_session()
    statement = f"SELECT g, sum(i) AS total, count(*) AS n FROM read_parquet('{files}') GROUP BY g ORDER BY g"
    # The user and the grant reach node-b with its next look at the store: wait there first.
    def readable_on_b() -> bool:
        try:
            return len(b.running.client(token=pat_token).new_session().rows(sql=statement)) == 5
        except Exception:  # noqa: BLE001
            return False

    assert eventually(check=readable_on_b, timeout=30)
    # The default mode first: what every user of a cluster under access control gets.
    assert pat.rows(sql=statement), "a user's aggregate over files fails under auto"
    pat.execute(sql="SET hardcharger.distribution = 'force'")
    distributed = pat.rows(sql=statement)
    pat.execute(sql="SET hardcharger.distribution = 'off'")
    assert distributed == pat.rows(sql=statement)
    assert any(r.get("message") == "distributed" and r.get("user") == "pat" for r in a.running.log_records())
    # The same files named one by one: a list of paths is checked on the nodes like one path.
    import glob
    listed = statement.replace(f"'{files}'", "[" + ", ".join(f"'{path}'" for path in sorted(glob.glob(files))) + "]")
    assert listed != statement
    pat.execute(sql="SET hardcharger.distribution = 'force'")
    assert pat.rows(sql=listed) == distributed
    pat.execute(sql="SET hardcharger.distribution = 'off'")
    validated = [r.get("user") for r in b.running.log_records() if r.get("message") == "Bearer Token was validated successfully"]
    assert "pat" in validated, validated
    # Reading the source files does not grant access to a view. Keep the view
    # boundary for restricted sessions even if its projection could be inlined.
    admin.execute(sql=f"CREATE VIEW private_events AS SELECT i + 1 AS v FROM read_parquet('{files}')")
    pat.execute(sql="SET hardcharger.distribution='auto'")
    assert pat.error(sql="SELECT sum(v) FROM private_events")["code"] == "permission_denied"
    admin.execute(sql="GRANT SELECT ON private_events TO file_readers")
    assert pat.scalar(sql="SELECT sum(v) FROM private_events") > 0
    # No privilege: refused, distributed or not, and nothing of sam's ran on node-b.
    sam.execute(sql="SET hardcharger.distribution = 'force'")
    forced = sam.error(sql=statement)
    sam.execute(sql="SET hardcharger.distribution = 'off'")
    alone = sam.error(sql=statement)
    assert forced and alone, (forced, alone)
    assert forced["code"] == alone["code"], (forced, alone)
    assert "FILESYSTEM" in forced["detail"].upper() or "permission" in forced["detail"].lower(), forced
    # Refused where the statement is planned, as sam: the one-node refusal, and no node was asked.
    assert forced["detail"].removeprefix("Permission Error: ") == alone["detail"].removeprefix("Permission Error: "), (forced, alone)
    validated = [r.get("user") for r in b.running.log_records() if r.get("message") == "Bearer Token was validated successfully"]
    assert "sam" not in validated, validated


def test_rows_between_nodes_travel_as_narrow_arrow_decimals(launcher, pki):
    """A node asks its peers for Arrow format 1.5: a DECIMAL(15,2) crosses as an 8-byte
    decimal, not widened to 16 bytes and narrowed again on arrival (which cost as much as
    the rest of the transfer). Clients keep the server's default: a driver with an older
    Arrow may not read the newer layouts."""
    cluster_id, a, b = two_nodes(launcher, pki)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin = a.running.admin()
    probe = "SELECT current_setting('arrow_output_version') AS v"
    # Both node-to-node paths: a fragment's own session, and the kept link of the
    # administrator's cluster-wide calls.
    fragment = admin.rows(sql=f"SELECT v FROM hardcharger_cluster_fragments($q${probe}$q$, 'node-a,node-b') ORDER BY v")
    assert [r["v"] for r in fragment] == ["1.5", "1.5"], fragment
    kept = admin.rows(sql=f"SELECT node_name, v FROM hardcharger_cluster_query($q${probe}$q$) ORDER BY node_name")
    assert [r["v"] for r in kept] == ["1.5", "1.5"], kept
    # A client session on the same node is untouched: the setting is the session's own.
    assert admin.scalar(sql=probe) == "1.0"
    assert b.running.admin().scalar(sql=probe) == "1.0"
    # And the values are the same: decimals, dates, strings and a HUGEINT, through a fragment.
    rows = "SELECT (i * 1.01)::DECIMAL(15,2) AS d, DATE '2020-01-01' + i::INTEGER AS day, 'r' || i AS s, i::HUGEINT * 1000000007 AS h FROM range(50000) t(i)"
    direct = admin.rows(sql=f"SELECT sum(d) s, max(day) m, count(DISTINCT s) n, sum(h) h, typeof(min(d)) t FROM ({rows})")
    through = admin.rows(sql=f"SELECT sum(d) s, max(day) m, count(DISTINCT s) n, sum(h) h, typeof(min(d)) t FROM hardcharger_cluster_fragments($q${rows}$q$, 'node-b')")
    assert through == direct, (through, direct)


def test_a_nodes_links_to_a_peer_are_kept_between_fragments(launcher, pki):
    """A fragment after the first opens no connection: the client a node used for a peer,
    with the connections its session and result streams used, is kept for the next call
    (one handshake per peer and concurrent call, not several per fragment)."""
    cluster_id, a, b = two_nodes(launcher, pki)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin = a.running.admin()
    for i in range(20):
        rows = admin.rows(sql=f"SELECT one FROM hardcharger_cluster_fragments('SELECT {i} AS one', 'node-b')")
        assert rows == [{"one": i}], rows
    opened = [r for r in a.running.log_records() if r.get("message") == "cluster: link opened" and r.get("node") == "node-b"]
    assert 1 <= len(opened) <= 2, opened  # one client, kept; a second at most if a call overlapped a sweep
    # The same for a bulk pull, which reads eight streams at once: eight connections the
    # first time, none after.
    big = "SELECT i, i * 2 AS j FROM range(200000) t(i)"
    first = admin.rows(sql=f"SELECT count(*) AS n FROM hardcharger_cluster_fragments($q${big}$q$, 'node-b')")
    assert first == [{"n": 200000}]
    for _ in range(5):
        assert admin.scalar(sql=f"SELECT count(*) FROM hardcharger_cluster_fragments($q${big}$q$, 'node-b')") == 200000
    opened = [r for r in a.running.log_records() if r.get("message") == "cluster: link opened" and r.get("node") == "node-b"]
    assert len(opened) <= 2, opened


@pytest.mark.parametrize("budget", [None, "1"], ids=["in memory", "spilled batch by batch"])
def test_a_join_of_two_big_sides_across_the_nodes_matches_one_node(launcher, pki, tmp_path, budget):
    """Two big sides joined by their keys, across the nodes: the answer is the single node's,
    with the stages in memory or, with a one-byte stage budget, spilled."""
    data = tmp_path / "data"
    data.mkdir()
    con = duckdb.connect()
    for side, column in (("a", "i"), ("b", "i2")):
        for f in range(4):
            con.execute(f"COPY (SELECT range AS {column}, range % 1000 AS v, 'r' || (range % 50) AS s FROM range({f * 900000}, {(f + 1) * 900000})) "
                        f"TO '{data / f'{side}-{f}.parquet'}' (FORMAT parquet)")
    cluster_id = str(uuid.uuid4())
    port_a, port_b = free_port(), free_port()
    def args(node):  # instrumentation for the live queries view, a file of each node's own
        return ["--enable-instrumentation", "--instrumentation-db-path", str(tmp_path / f"instr-{node}.duckdb")] + \
               (["--cluster-stage-memory-bytes", budget] if budget else [])
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, cluster_port=port_a,
                   peers=[f"https://127.0.0.1:{port_b}"], args=args("a"))
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, cluster_port=port_b,
                   peers=[f"https://127.0.0.1:{port_a}"], args=args("b"))
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    statement = (f"SELECT count(*) AS n, sum(x.v * y.v) AS total, count(DISTINCT x.s || y.s) AS pairs "
                 f"FROM read_parquet('{data}/a-*.parquet') x JOIN read_parquet('{data}/b-*.parquet') y ON x.i = y.i2 "
                 f"WHERE y.v <> 7 AND md5(md5(y.s || y.i2)) <> 'none' AND md5(md5(x.s || x.i)) <> 'none'")
    admin = a.running.admin()
    admin.execute(sql="SET hardcharger.distribution = 'off'")
    alone = admin.rows(sql=statement)
    admin.execute(sql="SET hardcharger.distribution = 'force'; SET hardcharger.race_delay_ms = -1")
    actual, document = run_query(session=admin, sql=statement)
    assert actual.to_pylist() == alone, (actual.to_pylist(), alone)
    assert {f["node"] for f in document["distribution"]["fragments"]} == {"node-a", "node-b"}, document
    # What the statement kept on either node is let go with the result.
    admin.execute(sql="SET hardcharger.distribution = 'auto'")  # (force would refuse the listing itself)
    watcher = b.running.admin()
    for client in (admin, watcher):
        assert eventually(check=lambda: client.scalar(sql="SELECT count(*) FROM hardcharger_cluster_stages()") == 0)


def test_a_scans_rows_reach_the_client_while_the_fragments_still_run(launcher, pki, tmp_path):
    """The fragments' rows stream to the asking node and on to the client as the nodes make
    them: while the statement runs, its record shows rows fetched with its fragments still
    running (they used to be read whole, every node's, before the first row went out)."""
    import json
    import threading
    data = tmp_path / "data"
    data.mkdir()
    con = duckdb.connect()
    # Enough rows that the fragments run for several samples on a fast machine too: at a
    # tenth of this they were done in about 30 ms there, before the first sample could see
    # rows fetched (measured on a quiet 16-core Linux host: first rows at 0.15 s, fragments
    # running until 0.67 s).
    per_file = 6_000_000
    for f in range(4):
        con.execute(f"COPY (SELECT range AS i, 'r' || (range % 50) AS s FROM range({f * per_file}, {(f + 1) * per_file})) "
                    f"TO '{data / f'part-{f}.parquet'}' (FORMAT parquet)")
    cluster_id = str(uuid.uuid4())
    port_a, port_b = free_port(), free_port()

    def args(node):
        return ["--enable-instrumentation", "--instrumentation-db-path", str(tmp_path / f"instr-{node}.duckdb")]

    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, cluster_port=port_a,
                   peers=[f"https://127.0.0.1:{port_b}"], args=args("a"))
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, cluster_port=port_b,
                   peers=[f"https://127.0.0.1:{port_a}"], args=args("b"))
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    # A scan every node streams its share of, slow per row (a hash), wide enough to watch.
    statement = f"SELECT i, s FROM read_parquet('{data}/*.parquet') WHERE md5(s || i) <> 'none'"
    admin = a.running.admin()
    admin.execute(sql="SET hardcharger.distribution = 'force'")
    plan = {r["item"]: r["value"] for r in admin.rows(sql=f"EXPLAIN DISTRIBUTED {statement}")}
    assert plan["eligible"] == "true" and plan["aggregates"] == "0", plan
    outcome = {}

    def run():
        try:
            # Counted as Arrow: this many rows as Python objects would take gigabytes.
            outcome["n"] = admin.query(sql=statement).num_rows
        except Exception as e:  # noqa: BLE001
            outcome["error"] = repr(e)

    watcher = a.running.admin()
    samples = []
    worker = threading.Thread(target=run)
    worker.start()
    while worker.is_alive():
        for r in watcher.rows(sql="SELECT rows_fetched, distribution FROM hardcharger_live_queries() "
                                  "WHERE sql_text LIKE 'SELECT i, s FROM read_parquet%' AND distribution IS NOT NULL"):
            samples.append((r["rows_fetched"] or 0, json.loads(r["distribution"])["state"]))
        time.sleep(0.02)
    worker.join()
    assert "error" not in outcome, outcome
    assert outcome["n"] == 4 * per_file
    streaming = [s for s in samples if s[0] > 0 and s[1] == "running"]
    assert streaming, f"no rows reached the client while the fragments ran ({len(samples)} samples): {samples[:3]} ... {samples[-3:]}"


def test_the_statement_document_carries_the_distribution(launcher, pki, tmp_path):
    """A distributed statement's document (Chargewire §6.2, engine details) carries the
    `distribution` block: where its fragments ran and how they stand, as the Monitor shows
    it; a statement that ran here alone has none."""
    files = make_data(tmp_path)
    cluster_id, a, b = two_nodes(launcher, pki)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin = a.running.admin()
    admin.execute(sql="SET hardcharger.distribution = 'force'")
    document = admin.execute(sql=f"SELECT g, sum(i) AS total FROM read_parquet('{files}') GROUP BY g ORDER BY g")
    assert document["state"] in ("succeeded", "running"), document
    distribution = document.get("distribution")
    assert distribution, document
    assert distribution["plan"] == "fragments" and distribution["nodes"] == 2, distribution
    assert {f["node"] for f in distribution["fragments"]} == {"node-a", "node-b"}, distribution
    assert all("EXPORT_STATE" in f.get("sql", "") for f in distribution["fragments"]), distribution
    for fragment in distribution["fragments"]:
        assert "$hc_file_" in fragment["sql"] and files not in fragment["sql"], fragment
        assert any(p.get("value") == files and p.get("kind") == "file" for p in fragment["parameters"]), fragment
    merges = [q for q in distribution["internal_sql"] if q["kind"] == "merge"]
    assert any("$hc_sql_" in q["sql"] and any(p.get("kind") == "sql" for p in q["parameters"]) for q in merges)
    assert any(q["node"] == "node-a" and q["kind"] == "merge" and
               "hardcharger_cluster_fragments" in q["sql"] for q in distribution["internal_sql"]), distribution
    import json
    # Credential-bearing text must not be copied into the distribution record.
    admin.execute(sql="SET hardcharger.distribution = 'off'")
    sensitive = admin.execute(sql="SELECT * FROM hardcharger_cluster_fragments($q$SELECT 'postgresql://demo:diagnostic-secret@example.invalid/db' AS uri$q$)")
    assert "diagnostic-secret" not in json.dumps(obj=sensitive.get("distribution")), sensitive
    assert sensitive.get("distribution", {}).get("fragments"), sensitive
    # The document read again says the same (and more, once the fragments are done).
    again = admin.status(statement_id=document["statement_id"])
    assert again.get("distribution", {}).get("plan") == "fragments", again
    # A statement that ran on this node alone: no block.
    admin.execute(sql="SET hardcharger.distribution = 'auto'")
    plain = admin.execute(sql="SELECT 1 AS one")
    assert "distribution" not in plain, plain


# ---- Plain scans and top-N (class S and T) ----

def test_ranked_groups_of_joins_with_overlapping_keys_match_one_node(launcher, tmp_path):
    # Adjacent files overlap, so file ownership alone cannot finalize a group.
    # Both sides have repeated keys. A third join multiplies matching rows.
    with duckdb.connect() as db:
        for i in range(8):
            for table, rows, step in (("orders", 135, 3), ("items", 360, 8)):
                db.execute(f"COPY (SELECT CASE WHEN {i}=0 AND j=0 THEN NULL ELSE {40*i} + j//{step} END AS k, "
                           f"{i+1}+j%5 AS amount FROM range({rows}) t(j)) TO '{tmp_path}/{table}-{i}.parquet'")
            db.execute(f"COPY (SELECT j AS k, {i} AS amount FROM range(320) t(j)) TO '{tmp_path}/mixed-{i}.parquet'")
        db.execute(f"COPY (SELECT * FROM (VALUES (1,2),(1,4)) t(tag, weight)) TO '{tmp_path}/dim.parquet'")
    _, a, _ = two_nodes(launcher=launcher, pki=None)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"})
    client = a.running.admin()
    client.execute(sql="SET hardcharger.race_delay_ms=-1; SET hardcharger.ndv_background=false")
    query = (f"SELECT f.k, sum(f.amount * o.amount * d.weight) AS revenue FROM read_parquet('{tmp_path}/items-*.parquet') f "
             f"JOIN read_parquet('{tmp_path}/orders-*.parquet') o ON f.k=o.k "
             f"JOIN read_parquet('{tmp_path}/dim.parquet') d ON d.tag=1 GROUP BY f.k "
             "ORDER BY revenue DESC, f.k ASC LIMIT 6")
    for sql in (query, query.replace("orders-*", "mixed-*"),
                query.replace("JOIN read_parquet", "LEFT JOIN read_parquet", 1),
                query.replace("GROUP BY f.k", "GROUP BY ROLLUP(f.k)"),
                query.replace("f.k, sum", "d.tag, sum").replace("GROUP BY f.k", "GROUP BY d.tag")
                     .replace("f.k ASC", "d.tag ASC")):
        client.execute(sql="SET hardcharger.distribution='off'")
        expected = client.rows(sql=sql)
        client.execute(sql="SET hardcharger.distribution='force'")
        actual, document = run_query(session=client, sql=sql)
        assert actual.to_pylist() == expected, (sql, actual.to_pylist(), expected)
        assert document.get("distribution"), document


def test_partial_group_top_n_keeps_all_winning_states(launcher, tmp_path):
    # Each share contains keys 0, 1 and 8. Only one share has 2 and 3, so a
    # worker returns 8 with incomplete state, while 0 and 1 must merge both.
    with duckdb.connect() as conn:
        for i, keys in enumerate(((0, 1, 2, 3, 8), (0, 1, 8, 9, 10))):
            values = ", ".join(f"({k}, {i}, {i + 1})" for k in keys)
            conn.execute(f"COPY (SELECT * FROM (VALUES {values}, (NULL, NULL, 4), (NULL, 2, 5), "
                         f"(0, NULL, 6)) t(g, h, v)) TO '{tmp_path / f"part{i}.parquet"}'")
    _, a, _ = two_nodes(launcher=launcher, pki=None)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"})
    client = a.running.admin()
    source = f"read_parquet('{tmp_path / 'part*.parquet'}')"
    grouped = f"FROM {source} GROUP BY g"
    query = f"SELECT g, sum(v) AS n {grouped} ORDER BY g ASC NULLS LAST LIMIT 3"

    def plan(sql):
        return {r["item"]: r["value"] for r in client.rows(sql="EXPLAIN DISTRIBUTED " + sql)}

    def verify(sql, reference=None):
        client.execute(sql="SET hardcharger.distribution='off'")
        expected = client.rows(sql=reference or sql)
        client.execute(sql="SET hardcharger.distribution='force'")
        actual = client.rows(sql=sql)
        assert actual == expected, (actual, expected)
        return actual

    assert [(r["g"], r["n"]) for r in verify(query)] == [(0, 15), (1, 3), (2, 1)]
    # Rank by hidden group keys. Rollup produces several rows with real and
    # generated NULLs, including distinct groups where both visible keys are NULL.
    rollup = f"SELECT h, sum(v) AS __g0, grouping(g) AS subtotal FROM {source} GROUP BY ROLLUP(g, h) "
    # (Ties broken in full: which of tied rows a LIMIT keeps is any of them.)
    rank = "ORDER BY grouping(g) DESC, g ASC NULLS FIRST, h ASC NULLS LAST, grouping_id(g,h) ASC"
    verify(rollup + rank + " LIMIT 5")

    shadow = f"SELECT sum(v) AS g, g AS source_key {grouped} ORDER BY g DESC, source_key NULLS LAST LIMIT 3"
    verify(shadow)
    # Defaults on the querying connection need to travel with the nodes' sorts.
    client.execute(sql="SET default_order='DESC'; SET default_null_order='NULLS_FIRST'")
    descending = f"SELECT g AS __g1, count(*) AS n {grouped} ORDER BY __g1 LIMIT 3"
    assert [r["__g1"] for r in verify(descending)] == [None, 10, 9]
    client.execute(sql="RESET default_order; RESET default_null_order")

    for sql in (f"SELECT g, sum(v) AS __g0 {grouped} ORDER BY __g0, g LIMIT 3",
                f"SELECT g, count(DISTINCT v) {grouped} ORDER BY g LIMIT 3",
                f"SELECT g, sum(v) {grouped} HAVING sum(v) > 1 ORDER BY g LIMIT 3",
                f"SELECT g, sum(v), row_number() OVER (ORDER BY g) {grouped} ORDER BY g LIMIT 3",
                f"SELECT g::VARCHAR COLLATE nocase AS c, count(*) FROM {source} GROUP BY c ORDER BY c LIMIT 3",
                query + " OFFSET 1"):
        verify(sql)


def test_the_planner_distributes_scans_and_top_n(launcher, pki, tmp_path):
    files = make_data(tmp_path)
    cluster_id, a, b = two_nodes(launcher, pki)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin = a.running.admin()

    def both(sql):
        admin.execute(sql="SET hardcharger.distribution = 'off'")
        local = admin.rows(sql=sql)
        admin.execute(sql="SET hardcharger.distribution = 'force'")
        distributed = admin.rows(sql=sql)
        return local, distributed

    # A filtered projection: every node streams its share, the union is the answer (as a set).
    local, distributed = both(f"SELECT i, k FROM read_parquet('{files}') WHERE i % 1000 = 8 AND even")
    assert len(local) == 400 and sorted(map(tuple, (r.values() for r in local))) == sorted(map(tuple, (r.values() for r in distributed)))
    plan = {r["item"]: r["value"] for r in admin.rows(sql=f"EXPLAIN DISTRIBUTED SELECT i, k FROM read_parquet('{files}') WHERE even")}
    assert plan["eligible"] == "true" and plan["aggregates"] == "0", plan
    assert "SELECT * FROM hardcharger_cluster_fragments(" in plan["merge_sql"], plan
    # Top-N: ORDER BY and LIMIT pushed to every node and applied again over the union.
    local, distributed = both(f"SELECT i, k FROM read_parquet('{files}') WHERE k = 'k7' ORDER BY i DESC LIMIT 5")
    assert local == distributed and len(local) == 5, (local, distributed)
    plan = {r["item"]: r["value"] for r in admin.rows(sql=f"EXPLAIN DISTRIBUTED SELECT i FROM read_parquet('{files}') ORDER BY i DESC LIMIT 5")}
    assert "limit 5" in plan["fragment_sql"].lower() and "order by" in plan["fragment_sql"].lower(), plan
    # ORDER BY without LIMIT: sorted once, over the union.
    local, distributed = both(f"SELECT i FROM read_parquet('{files}') WHERE i % 50000 < 3 ORDER BY i")
    assert local == distributed and len(local) == 24
    plan = {r["item"]: r["value"] for r in admin.rows(sql=f"EXPLAIN DISTRIBUTED SELECT i FROM read_parquet('{files}') ORDER BY i")}
    assert "order by" not in plan["fragment_sql"].lower() and "order by" in plan["merge_sql"].lower(), plan
    # DISTINCT survives the union.
    local, distributed = both(f"SELECT DISTINCT g FROM read_parquet('{files}') ORDER BY g")
    assert local == distributed == [{"g": n} for n in range(5)]
    # OFFSET, and ORDER BY an expression (ties broken so the answer is one).
    local, distributed = both(f"SELECT i FROM read_parquet('{files}') ORDER BY i LIMIT 5 OFFSET 2")
    assert local == distributed == [{"i": n} for n in range(2, 7)], (local, distributed)
    local, distributed = both(f"SELECT i FROM read_parquet('{files}') ORDER BY i % 3, i LIMIT 5")
    assert local == distributed and len(local) == 5, (local, distributed)


def test_projected_reader_view_keeps_columns_and_files(launcher, tmp_path):
    con = duckdb.connect()
    for part in range(4):
        con.execute(f"COPY (SELECT i AS id, (i % 30)::INTEGER AS event_day FROM range({part*10000}, {(part+1)*10000}) AS r(i)) "
                    f"TO '{tmp_path / f'part-{part}.parquet'}' (FORMAT parquet)")
    _, a, b = two_nodes(launcher=launcher, pki=None)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"})
    admin = a.running.admin()
    reader = f"read_parquet('{tmp_path}/part-*.parquet', binary_as_string=true)"
    admin.execute(sql=f"CREATE VIEW events (event_id, event_date) AS SELECT * REPLACE (make_date(event_day) AS event_day) FROM {reader}")
    query = ("SELECT date_part('day', x.event_date) AS d, sum(x.n) AS total "
             "FROM events AS x(n) GROUP BY d ORDER BY d")
    admin.execute(sql="SET hardcharger.distribution='off'")
    expected = admin.rows(sql=query)
    admin.execute(sql="SET hardcharger.distribution='force'")
    plan = {r["item"]: r["value"] for r in admin.rows(sql="EXPLAIN DISTRIBUTED " + query)}
    assert plan["eligible"] == "true" and plan["files"] == "4", plan
    assert len(expected) == 30 and admin.rows(sql=query) == expected
    nested = "SELECT sum(k) FROM (SELECT event_id AS k FROM events WHERE day(event_date) = 1) AS rows"
    nested_plan = {r["item"]: r["value"] for r in admin.rows(sql="EXPLAIN DISTRIBUTED " + nested)}
    assert nested_plan["eligible"] == "true" and nested_plan["files"] == "4", nested_plan
    distributed = admin.scalar(sql=nested)
    admin.execute(sql="SET hardcharger.distribution='off'")
    assert distributed == admin.scalar(sql=nested)

    admin.execute(sql=f"CREATE VIEW expressions (c) AS SELECT id::INTEGER + 1 FROM {reader}")
    expected = admin.scalar(sql="SELECT sum(c) FROM expressions")
    admin.execute(sql="SET hardcharger.distribution='force'")
    assert admin.scalar(sql="SELECT sum(c) FROM expressions") == expected
    admin.execute(sql="SET hardcharger.distribution='off'")
    admin.execute(sql="CREATE SCHEMA other")
    admin.execute(sql="CREATE MACRO other.make_date(x) AS 777")
    admin.execute(sql=f"CREATE VIEW other.shadowed AS SELECT * REPLACE (make_date(event_day) AS event_day) FROM {reader}")
    admin.execute(sql=f"CREATE VIEW unstable AS SELECT id, random() AS val FROM {reader}")
    admin.execute(sql=f"CREATE SECURE VIEW protected_events AS SELECT id FROM {reader}")
    admin.execute(sql=f"CREATE VIEW node_events AS SELECT hardcharger_cluster_node() AS node FROM {reader}")
    # A view over a shadowed function, a random column, a secure view and one naming the node:
    # what each gives is what it gives on one node.
    for sql in ("SELECT count(*) AS n, min(event_day)::VARCHAR AS first, max(event_day)::VARCHAR AS last FROM other.shadowed",
                "SELECT count(*) AS n, sum(id) AS s FROM protected_events",
                "SELECT count(*) AS n FROM node_events"):
        admin.execute(sql="SET hardcharger.distribution='off'")
        expected = admin.rows(sql=sql)
        admin.execute(sql="SET hardcharger.distribution='force'")
        assert admin.rows(sql=sql) == expected, (sql, expected)
    # The view with a random column keeps its statement on one node: refused under force, as on one node under auto.
    unstable = "SELECT count(*) AS n, count(val) AS vals FROM unstable"
    admin.execute(sql="SET hardcharger.distribution='off'")
    expected = admin.rows(sql=unstable)
    admin.execute(sql="SET hardcharger.distribution='force'")
    assert "the statement calls a volatile function (random), which runs on one node" in admin.error(sql=unstable)["detail"]
    admin.execute(sql="SET hardcharger.distribution='auto'")
    assert admin.rows(sql=unstable) == expected
    admin.execute(sql="SET hardcharger.distribution='off'")

    # Two catalogs have the same schema and view name. Resolve the reference
    # exactly as the caller does before expanding its projection.
    admin.execute(sql="ATTACH ':memory:' AS another")
    admin.execute(sql="CREATE SCHEMA another.other")
    admin.execute(sql=f"CREATE VIEW other.samed AS SELECT id AS c FROM {reader}")
    admin.execute(sql=f"CREATE VIEW another.other.samed AS SELECT -id AS c FROM {reader}")
    admin.execute(sql="USE another.main")
    query = "SELECT sum(c) FROM other.samed"
    expected = admin.scalar(sql=query)
    admin.execute(sql="SET hardcharger.distribution='force'")
    assert expected < 0 and admin.scalar(sql=query) == expected


# ---- Over a DuckLake, pinned to one snapshot ----

def test_file_assignments_follow_each_ducklake_snapshot(launcher, tmp_path):
    attach = f"ATTACH 'ducklake:{tmp_path / 'history.ducklake'}' AS lake"
    writer = launcher.start()
    setup = writer.admin()
    setup.execute(sql=attach)
    setup.execute(sql="CREATE TABLE lake.t (i BIGINT)")
    for value in (1, 2):
        setup.execute(sql=f"INSERT INTO lake.t SELECT {value} FROM range(10000)")
    setup.execute(sql="INSERT INTO lake.t VALUES (9)")  # an inlined row in both snapshots
    old = setup.scalar(sql="SELECT id FROM ducklake_current_snapshot('lake')")
    instant = setup.scalar(sql="SELECT snapshot_time::VARCHAR FROM lake.snapshots() ORDER BY snapshot_id DESC LIMIT 1")
    setup.execute(sql="INSERT INTO lake.t SELECT 3 FROM range(10000)")
    writer.stop()

    _, a, b = two_nodes(launcher=launcher, pki=None)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"})
    for node in (a, b):
        node.running.admin().execute(sql=attach + " (READ_ONLY)")
    client = a.running.admin()
    client.execute(sql="SET hardcharger.distribution='force'")
    # A nonliteral AT expression too.
    # (Two data files and the inlined rows, counted as one more.)
    for at, listed in ((f"VERSION => {old}", "3"), (f"TIMESTAMP => '{instant}'", "3"),
                       (f"VERSION => {old} + 0", "3")):
        source = f"lake.main.t AT ({at})"
        sql = f"SELECT count(*) AS n, sum(i) AS total FROM {source}"
        plan = {r["item"]: r["value"] for r in client.rows(sql="EXPLAIN DISTRIBUTED " + sql)}
        assert plan["files"] == listed, plan
        assert client.rows(sql=sql) == [{"n": 20001, "total": 30009}]
        # The two uses of t in one plan have different file sets.
        sql = (f"WITH past AS (SELECT sum(i) AS s FROM {source}), "
               "present AS (SELECT sum(i) AS s FROM lake.main.t) SELECT past.s AS old_sum, present.s AS current_sum FROM past, present")
        assert client.rows(sql=sql) == [{"old_sum": 30009, "current_sum": 60009}]

    # Same catalog, table and snapshot on both sides of a join: the table's files are listed once.
    join = "SELECT sum(x.i) AS s FROM lake.main.t x JOIN lake.main.t y ON x.i=y.i AND x.i < 2"
    client.execute(sql="CALL enable_logging('QueryLog')")
    plan = {r["item"]: r["value"] for r in client.rows(sql="EXPLAIN DISTRIBUTED " + join)}
    client.execute(sql="CALL disable_logging(); SET hardcharger.distribution='off'")
    assert plan["would_distribute"] == "true", plan
    expected = client.rows(sql=join)
    client.execute(sql="SET hardcharger.distribution='force'")
    actual, document = run_query(session=client, sql=join)
    assert actual.to_pylist() == expected == [{"s": 10000 * 10000}], (actual.to_pylist(), expected)
    assert document.get("distribution"), document
    client.execute(sql="SET hardcharger.distribution='off'")
    logged = [r["message"].lower() for r in client.rows(sql="SELECT message FROM duckdb_logs WHERE type='QueryLog'")]
    assert sum(q.startswith("select coalesce(string_agg(concat_ws(chr(1), file, del,") for q in logged) == 1, logged
    assert sum(q.startswith("select id::varchar from ducklake_current_snapshot(") for q in logged) == 1


def test_unqualified_lake_scan_uses_the_callers_schema(launcher, tmp_path):
    attach = f"ATTACH 'ducklake:{tmp_path / 'metadata.ducklake'}' AS lake"
    writer = launcher.start()
    setup = writer.admin()
    setup.execute(sql=attach)
    setup.execute(sql="CREATE SCHEMA lake.bench; CREATE TABLE lake.main.t (i BIGINT); "
                      "CREATE TABLE lake.bench.t (i BIGINT)")
    setup.execute(sql="INSERT INTO lake.main.t SELECT 0 FROM range(10000)")
    for value in (1, 2):
        setup.execute(sql=f"INSERT INTO lake.bench.t SELECT {value} FROM range(10000)")
    setup.execute(sql="CREATE TABLE lake.bench.smaller AS SELECT i FROM lake.bench.t LIMIT 10000")
    snapshot = setup.scalar(sql="SELECT id FROM ducklake_current_snapshot('lake')")
    setup.execute(sql="DELETE FROM lake.bench.t WHERE i = 2")
    writer.stop()

    _, a, b = two_nodes(launcher=launcher, pki=None)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"})
    for node in (a, b):
        node.running.admin().execute(sql=attach + f" (READ_ONLY, SNAPSHOT_VERSION {snapshot})")
    client = a.running.admin()
    client.execute(sql="USE lake.bench; SET hardcharger.distribution='force'")
    sql = "SELECT sum(i) AS s FROM t"
    plan = {row["item"]: row["value"] for row in client.rows(sql="EXPLAIN DISTRIBUTED " + sql)}
    # Two data files, and the table's inlined rows (counted as one more).
    assert plan["would_distribute"] == "true" and plan["files"] == "3", plan
    actual, document = run_query(session=client, sql=sql)
    assert actual.to_pylist() == [{"s": 30000}] and document.get("distribution"), (actual, document)

    # A join of the two tables of the caller's schema, by their unqualified names.
    join = "SELECT count(*) AS n FROM t JOIN smaller ON t.i = smaller.i"
    actual, document = run_query(session=client, sql=join)
    assert document.get("distribution"), document
    client.execute(sql="SET hardcharger.distribution='off'")
    expected = client.rows(sql=join)
    assert actual.to_pylist() == expected and expected[0]["n"] > 0, (actual.to_pylist(), expected)


def test_ducklake_worker_filters_files_at_the_scan(launcher, tmp_path):
    attach = f"ATTACH 'ducklake:{tmp_path / 'file-shares.ducklake'}' AS lake"
    writer = launcher.start()
    setup = writer.admin()
    setup.execute(sql=attach)
    setup.execute(sql="CREATE TABLE lake.t (i BIGINT)")
    for value in range(12):
        setup.execute(sql=f"INSERT INTO lake.t (i) SELECT {value} FROM range(10000)")
    setup.execute(sql="INSERT INTO lake.t (i) VALUES (100)")  # inlined, held by the first node
    writer.stop()

    _, a, b = two_nodes(launcher=launcher, pki=None)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"})
    for node in (a, b):
        node.running.admin().execute(sql=attach + " (READ_ONLY)")
    admin = a.running.admin()
    admin.execute(sql="SET hardcharger.distribution='force'")
    query = "SELECT sum(i) FROM lake.t"
    plan = {r["item"]: r["value"] for r in admin.rows(sql="EXPLAIN DISTRIBUTED " + query)}
    assert plan["files"] == "13", plan  # twelve files and the inlined rows
    assert admin.scalar(sql=query) == 660100
    # This many names normally become a MARK join probing every scanned row.
    for node in (a, b):
        client = node.running.admin()
        client.execute(sql="SET hardcharger.distribution='off'")
        physical = client.rows(sql="EXPLAIN (FORMAT JSON) " + plan["fragment_sql"])[0]["explain_value"]
        assert "DUCKLAKE_SCAN" in physical and "HASH_JOIN" not in physical, physical


def test_a_ducklake_table_of_one_big_file_is_split_by_row_groups(launcher, tmp_path):
    attach = f"ATTACH 'ducklake:{tmp_path / 'row-shares.ducklake'}' AS lake"
    writer = launcher.start(args=["--init-sql-commands", "SET threads=2"])
    setup = writer.admin()
    setup.execute(sql=attach)
    for table in ("t", "u"):
        setup.execute(sql=f"CREATE TABLE lake.{table} (i BIGINT, g BIGINT)")
        setup.execute(sql=f"INSERT INTO lake.{table} SELECT range, range % 7 FROM range(3000000)")
        setup.execute(sql=f"DELETE FROM lake.{table} WHERE i % 1000 = 5")
        assert setup.scalar(sql=f"SELECT count(*) FROM ducklake_list_files('lake', '{table}')") == 1
    before = setup.scalar(sql="SELECT id FROM ducklake_current_snapshot('lake')")
    setup.execute(sql="INSERT INTO lake.u VALUES (-1, 1), (-2, 2)")  # inlined: rows that are in no file
    writer.stop()

    _, a, b = two_nodes(launcher=launcher, pki=None)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"})
    for node in (a, b):
        node.running.admin().execute(sql=attach + " (READ_ONLY)")
    admin = a.running.admin()

    def both_ways(source):
        query = f"SELECT g, count(*) AS n, sum(i) AS s, min(i) AS lo, max(i) AS hi FROM {source} GROUP BY g ORDER BY g"
        admin.execute(sql="SET hardcharger.distribution='off'")
        alone = admin.rows(sql=query)
        admin.execute(sql="SET hardcharger.distribution='force'")
        plan = {r["item"]: r["value"] for r in admin.rows(sql="EXPLAIN DISTRIBUTED " + query)}
        assert plan["would_distribute"] == "true", plan
        assert alone and admin.rows(sql=query) == alone, source
        return plan

    # One file for two nodes: each reads a range of its rows (less the deleted ones).
    plan = both_ways("lake.t")
    assert "lake.main.t: 1 file shared out by row numbers cut at " in plan["placement"], plan
    assert "file_row_number" in plan["fragment_sql"] and "filename" not in plan["fragment_sql"], plan
    # The file's footer was read for that plan, and is kept under the file's path and size (a
    # lake's data file never changes): the plans after it read none.
    assert "(footers read to plan it: 1, kept from earlier plans: 0)" in plan["placement"], plan
    again = {r["item"]: r["value"] for r in admin.rows(sql="EXPLAIN DISTRIBUTED SELECT g, count(*) AS n FROM lake.t GROUP BY g")}
    assert "(footers read to plan it: 0, kept from earlier plans: 1)" in again["placement"], again
    # A table with rows in no file is shared out whole: its file to one node, those rows to the other.
    plan = both_ways("lake.u")
    assert "row numbers" not in plan["placement"] and "file_row_number" not in plan["fragment_sql"], plan
    # Unless the scan reads none of them: by its own filter, or at a snapshot that has none.
    plan = both_ways("lake.u WHERE i >= 0")
    assert "lake.main.u: 1 file shared out by row numbers cut at " in plan["placement"], plan
    plan = both_ways(f"lake.u AT (VERSION => {before})")
    assert "lake.main.u: 1 file shared out by row numbers cut at " in plan["placement"], plan


def test_correlated_exists_keeps_each_matching_row_once(launcher, tmp_path):
    # Both sources contain duplicate keys across files. Keep every matching outer row
    # once, including two copies of an identical row, and never match NULL with NULL.
    with duckdb.connect() as con:
        for part in range(2):
            con.execute(f"COPY (SELECT * FROM (VALUES "
                        "(1::SMALLINT, 7, 100), (2, 9, 101), (NULL, 7, 102), (-1, 3, 103), (1, 7, 0), (3, NULL, 105)) "
                        f"AS t(a_id, shard, weight)) TO '{tmp_path / f'left-{part}.parquet'}'")
            con.execute(f"COPY (SELECT * FROM (VALUES "
                        "(1::BIGINT, 7, 1, 2), (1, 7, 2, 3), (2, 9, 4, 2), (NULL, 7, 1, 2), (-1, 3, 1, 5), (3, NULL, 1, 3)) "
                        f"AS t(b_id, shard, low, high)) TO '{tmp_path / f'right-{part}.parquet'}'")
    _, a, b = two_nodes(launcher=launcher, pki=None)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"})
    client = a.running.admin()
    client.execute(sql="SET hardcharger.exchange_bloom=true; SET hardcharger.race_delay_ms=-1")
    left = f"read_parquet('{tmp_path / 'left-*.parquet'}') AS l"
    right = f"read_parquet('{tmp_path / 'right-*.parquet'}') AS r"
    match = "b_id = a_id AND l.shard = shard AND r.b_id = l.a_id AND low < high"
    select = f"SELECT count(*) AS n, sum(weight) AS total FROM {left} WHERE weight > 0 AND "
    for projection in ("*", "1"):
        sql = select + f"EXISTS (SELECT {projection} FROM {right} WHERE {match})"
        client.execute(sql="SET hardcharger.distribution='off'")
        expected = client.rows(sql=sql)
        client.execute(sql="SET hardcharger.distribution='force'")
        assert client.rows(sql=sql) == expected == [{"n": 4, "total": 406}]
    # An aggregate or offset changes whether a matching input makes EXISTS true.
    for subquery in (f"SELECT count(*) FROM {right} WHERE {match}",
                     f"SELECT 1 FROM {right} WHERE {match} LIMIT 1 OFFSET 3"):
        sql = select + f"EXISTS ({subquery})"
        client.execute(sql="SET hardcharger.distribution='off'")
        expected = client.rows(sql=sql)
        client.execute(sql="SET hardcharger.distribution='force'")
        assert client.rows(sql=sql) == expected


def test_joined_rows_across_the_nodes_keep_whole_rows_and_struct_fields(launcher, tmp_path):
    with duckdb.connect() as con:
        for part in range(2):  # two files: the facts are shared out over the nodes
            con.execute(f"COPY (SELECT i AS k, struct_pack(nested := struct_pack(v := i + 10)) AS payload, 'extra' AS label, "
                        f"struct_pack(d := i) AS __hc_column_probe FROM range({part * 2}, {part * 2 + 2}) t(i)) "
                        f"TO '{tmp_path / f'fact-{part}.parquet'}'")
        con.execute(f"COPY (SELECT i AS dk, i + 20 AS goal, struct_pack(v := i + 20) AS f "
                    f"FROM range(4) t(i)) TO '{tmp_path / 'dim.parquet'}'")
    _, a, b = two_nodes(launcher=launcher, pki=None)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"})
    client = a.running.admin()
    client.execute(sql="SET hardcharger.race_delay_ms=-1")
    source = (f" FROM read_parquet('{tmp_path / 'fact-*.parquet'}') AS f "
              f"JOIN read_parquet('{tmp_path / 'dim.parquet'}') AS d ON f.k=d.dk ORDER BY f.k")
    # An explicit or implicit struct root must travel between the nodes. A qualifier
    # that is also a real column on another input must keep DuckDB's binding.
    for selection in ("f.k, payload.nested.v AS v, d.f.v AS dv",
                      "f.k, f.payload.nested.v AS v, d AS dim_row",
                      "f.k, __hc_column_probe.d AS field_with_probe_name",
                      "f AS actual_column, d.f AS same_column, f.k"):
        sql = "SELECT " + selection + source
        client.execute(sql="SET hardcharger.distribution='off'")
        local = client.rows(sql=sql)
        client.execute(sql="SET hardcharger.distribution='force'")
        assert client.rows(sql=sql) == local
        assert len(local) == 4
    # With its own table named f, f.v falls back to the field of the physical struct
    # column f when the table has no top-level v. Keep that struct where it is read.
    sql = ("SELECT f.v AS field, other.k "
           f"FROM read_parquet('{tmp_path / 'fact-*.parquet'}') AS other "
           f"JOIN read_parquet('{tmp_path / 'dim.parquet'}') AS f ON other.k=f.dk ORDER BY other.k")
    client.execute(sql="SET hardcharger.distribution='off'")
    local = client.rows(sql=sql)
    client.execute(sql="SET hardcharger.distribution='force'")
    assert client.rows(sql=sql) == local
    assert local[0] == {"field": 20, "k": 0}
    # Here f.v belongs entirely to d's struct. It cannot say where a row goes between the
    # two tables: every row on the left matches every row on the right.
    sql = ("SELECT count(*) AS n "
           f"FROM read_parquet('{tmp_path / 'fact-*.parquet'}') AS f "
           f"JOIN read_parquet('{tmp_path / 'dim.parquet'}') AS d ON f.v=d.goal")
    assert client.scalar(sql=sql) == 16
    # With no column named for this table, its bare alias denotes the complete row.
    sql = ("SELECT input AS fact_row, dim.dk "
           f"FROM read_parquet('{tmp_path / 'fact-*.parquet'}') AS input "
           f"JOIN read_parquet('{tmp_path / 'dim.parquet'}') AS dim ON input.k=dim.dk ORDER BY dim.dk")
    client.execute(sql="SET hardcharger.distribution='off'")
    local = client.rows(sql=sql)
    client.execute(sql="SET hardcharger.distribution='force'")
    assert client.rows(sql=sql) == local
    assert local[0]["fact_row"] == {"k": 0, "payload": {"nested": {"v": 10}}, "label": "extra", "__hc_column_probe": {"d": 0}}


def test_a_correlated_aggregate_over_the_joined_facts_matches_one_node(launcher, tmp_path):
    with duckdb.connect() as con:
        for part in range(3):
            con.execute(f"COPY (SELECT t.* FROM (VALUES (1, 11, 1, 10), (1, 1, 0, 100), (1, 50, 1, 0), "
                        "(2, 1, 1, NULL), (NULL, 2, 1, 100)) AS t(k, price, active, measure), range(12)) "
                        f"TO '{tmp_path / f'fact-{part}.parquet'}'")
        con.execute(f"COPY (SELECT * FROM (VALUES (1::BIGINT, 1), (1, 1), (2, 1), (1, 0), (NULL, 1)) "
                    f"AS t(dk, keep)) TO '{tmp_path / 'dim.parquet'}'")
    _, a, b = two_nodes(launcher=launcher, pki=None)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"})
    client = a.running.admin()
    client.execute(sql="SET hardcharger.exchange_bloom=true; SET hardcharger.race_delay_ms=-1")
    fact = f"read_parquet('{tmp_path / 'fact-*.parquet'}')"
    dim = f"read_parquet('{tmp_path / 'dim.parquet'}')"
    query = (f"SELECT count(*) AS n, sum(f.price) AS total FROM {fact} AS f JOIN {dim} AS d ON f.k=d.dk "
             f"WHERE d.keep=1 AND f.active=1 AND f.price < (SELECT avg(i.measure) FROM {fact} AS i WHERE {{key}})")

    def run(key):
        sql = query.format(key=key)
        client.execute(sql="SET hardcharger.distribution='off'")
        expected = client.rows(sql=sql)
        client.execute(sql="SET hardcharger.distribution='force'")
        assert client.rows(sql=sql) == expected, key
        return expected

    # Dimension duplicates multiply the outer result but do not enter the inner average;
    # the inactive fact row contributes to the average while producing no outer result.
    for key in ("i.k=d.dk", "i.k=f.k", "dk=k"):
        assert run(key=key) == [{"n": 72, "total": 792}]
    for key in ("i.price=d.dk", "i.k<=d.dk", "i.k=i.k"):
        run(key=key)


def test_a_high_cardinality_cte_with_a_correlated_consumer_matches_one_node(launcher, tmp_path):
    attach = f"ATTACH 'ducklake:{tmp_path / 'cte.ducklake'}' AS lake"
    writer = launcher.start()
    setup = writer.admin()
    setup.execute(sql=attach)
    setup.execute(sql="CREATE TABLE lake.fact AS SELECT i AS k, i % 13 AS v FROM range(10000) t(i)")
    setup.execute(sql="INSERT INTO lake.fact (k, v) SELECT i, i % 13 FROM range(10000, 20000) t(i)")
    setup.execute(sql="CREATE TABLE lake.dim AS SELECT i AS k FROM range(10000) t(i)")
    writer.stop()

    _, a, b = two_nodes(launcher=launcher, pki=None)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"})
    for node in (a, b):
        node.running.admin().execute(sql=attach + " (READ_ONLY)")
    session = a.running.admin()
    sql = ("WITH totals AS (SELECT k, sum(v) AS total FROM lake.fact GROUP BY k) "
           "SELECT d.k FROM lake.dim AS d JOIN totals AS t ON d.k = t.k "
           "WHERE t.total > (SELECT avg(t2.total) FROM totals AS t2 WHERE t2.k % 11 = t.k % 11) "
           "ORDER BY d.k LIMIT 5")
    session.execute(sql="SET hardcharger.distribution='off'")
    expected = session.rows(sql=sql)
    session.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=-1")
    assert session.rows(sql=sql) == expected
    session.execute(sql="SET hardcharger.distribution='force'")
    plan = {row["item"]: row["value"] for row in session.rows(sql="EXPLAIN DISTRIBUTED " + sql)}
    assert plan["would_distribute"] == "true"
    assert session.rows(sql=sql) == expected


def test_large_grouped_having_stage_observes_the_worker_memory_budget(launcher, tmp_path):
    from conftest import free_port
    from test_cluster import start_node

    attach = f"ATTACH 'ducklake:{tmp_path / 'grouped.ducklake'}' AS lake"
    writer = launcher.start()
    writer.admin().execute(sql=attach)
    writer.admin().execute(sql="CREATE TABLE lake.t AS SELECT hash(i) AS k FROM range(6000000) r(i)")
    writer.admin().execute(sql="INSERT INTO lake.t (k) SELECT hash(i) FROM range(6000000, 12000000) r(i)")
    writer.stop()

    # Node b has memory to read its file and send the rows (with 32 MiB a server fails a plain read
    # of it by itself), and not for half of the 12M groups, nor to write them to disk.
    cluster = str(uuid.uuid4())
    a_port, b_port = free_port(), free_port()
    nodes = [start_node(launcher, cluster_id=cluster, node_name=name, cluster_port=port,
                        peers=[f"http://127.0.0.1:{peer}"], args=["--memory-limit", memory])
             for name, port, peer, memory in [("a", a_port, b_port, "512MiB"), ("b", b_port, a_port, "80MiB")]]
    assert eventually(check=lambda: alive_names(nodes[0]) == {"a", "b"})
    for node in nodes:
        node.running.admin().execute(sql=attach + " (READ_ONLY)")

    query = ("SELECT count(*) FROM lake.t WHERE k IN "
             "(SELECT k FROM lake.t GROUP BY k HAVING count(*) > 1)")
    admin = nodes[0].running.admin()
    # The grouping's states do not fit node b's memory (its share of 12M groups; b has 70 MiB for
    # its engine, too little to write them to disk): the plan leaves b no groups and no hash table
    # that would not fit it, and the statement gives one node's answer across both.
    admin.execute(sql="SET hardcharger.distribution='off'")
    expected = admin.rows(sql=query)
    admin.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1")
    explain = "EXPLAIN DISTRIBUTED " + query
    plan = {r["item"]: r["value"] for r in admin.rows(sql=explain)}
    assert plan["would_distribute"] == "true" and "on every node" in plan["placement"], plan
    assert "do not fit" not in plan["placement"], plan["placement"]
    assert admin.rows(sql=query) == expected
    small = nodes[1].running.admin()
    # Asked of node b, whose own memory holds none of it: no plan avoids that, and EXPLAIN says so.
    small.execute(sql="SET hardcharger.distribution='force'")
    crowded = {r["item"]: r["value"] for r in small.rows(sql=explain)}
    assert "memory: a hash table or an aggregate's groups in this plan do not fit a node that has too little memory" in crowded["placement"], crowded
    small.execute(sql="SET hardcharger.distribution='auto'")
    assert {r["item"]: r["value"] for r in small.rows(sql=explain)}["race"] == "no"
    small.execute(sql="SET hardcharger.race_delay_ms=0")
    assert "one node first" in {r["item"]: r["value"] for r in small.rows(sql=explain)}["race"]


@pytest.mark.services
@pytest.mark.test_hooks
def test_a_lake_table_is_split_by_file_and_pinned(launcher, pg_store, pki, tmp_path):
    h.assert_test_hooks()
    from services import PG_DATABASE, PG_HOST, PG_PASSWORD, PG_PORT, PG_USER, require
    from conftest import home_env
    from rbac import rbac_env
    from test_cluster import start_node
    require(port=PG_PORT, what="PostgreSQL")
    # Membership and the object log through a store, so node-a's secrets and ATTACH reach
    # node-b; each node its own home for the persistent secrets.
    cluster_id = str(uuid.uuid4())
    store_uri = pg_store.new_database()
    nodes = {}
    for name in ("node-a", "node-b"):
        home = tmp_path / f"home-{name}"
        home.mkdir()
        nodes[name] = start_node(launcher, cluster_id=cluster_id, node_name=name, pki=pki,  # small tables, placed as large ones
                                 env={**rbac_env(store_uri=store_uri), **home_env(home=home), **h.PLAN_AS_LARGE})
    a, b = nodes["node-a"], nodes["node-b"]
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    schema = f"ducklake_{uuid.uuid4().hex[:8]}"
    lake = tmp_path / "lake"
    # One lake, its metadata in PostgreSQL and its files on this machine, attached on both
    # nodes (through the cluster's object log once node-a attaches it; the secrets travel the
    # same way).
    admin_a, admin_b = a.running.admin(), b.running.admin()
    for sql in ["INSTALL ducklake", "INSTALL postgres", "LOAD ducklake", "LOAD postgres",
                f"CREATE PERSISTENT SECRET pg_secret (TYPE postgres, HOST '{PG_HOST}', PORT {PG_PORT}, DATABASE '{PG_DATABASE}', USER '{PG_USER}', PASSWORD '{PG_PASSWORD}')",
                f"CREATE PERSISTENT SECRET lake_secret (TYPE DUCKLAKE, METADATA_PATH '', DATA_PATH '{lake}/', METADATA_SCHEMA '{schema}', METADATA_PARAMETERS MAP {{'TYPE': 'postgres', 'SECRET': 'pg_secret'}})",
                "ATTACH 'ducklake:lake_secret' AS lake"]:
        admin_a.execute(sql=sql)
    assert eventually(check=lambda: admin_b.scalar(sql="SELECT count(*) FROM duckdb_databases() WHERE database_name = 'lake'") == 1, timeout=30), \
        admin_b.rows(sql="SELECT * FROM hardcharger_cluster_objects()")
    admin_a.execute(sql="CREATE TABLE lake.main.t (i BIGINT, g INTEGER, k VARCHAR)")
    for f in range(6):  # six inserts: six files
        admin_a.execute(sql=f"INSERT INTO lake.main.t SELECT range, range % 4, 'k' || (range % 11) FROM range({f * 10000}, {(f + 1) * 10000})")
    statement = "SELECT g, sum(i) AS total, count(*) AS n, max(k) AS top FROM lake.main.t WHERE i % 7 <> 0 GROUP BY g ORDER BY g"
    plan = {r["item"]: r["value"] for r in admin_a.rows(sql=f"EXPLAIN DISTRIBUTED {statement}")}
    assert plan["eligible"] == "true" and plan["source"] == "lake.main.t", plan
    assert "at (version => " in plan["fragment_sql"].lower(), plan  # pinned
    # The plan shares the six files (and the inlined rows) out to both nodes.
    assert plan["files"] == "7" and plan["nodes"] == "node-a, node-b", plan
    admin_a.execute(sql="SET hardcharger.distribution = 'off'")
    local = admin_a.rows(sql=statement)
    admin_a.execute(sql="SET hardcharger.distribution = 'force'")
    distributed = admin_a.rows(sql=statement)
    assert local == distributed, (local, distributed)
    # The pin holds: a row added after the plan was made is not in that snapshot's answer,
    # and is in the next plan's. A one-row insert is one DuckLake inlines into its metadata
    # (no file; its filename is a name no listing shows): a split by file alone lost it, as it
    # once did here, so the first node reads every row that is in no other node's share.
    snapshot = int(plan["fragment_sql"].lower().split("at (version => ")[1].split(")")[0])
    admin_a.execute(sql="SET hardcharger.distribution = 'auto'")  # a VALUES insert is no distributed write
    admin_a.execute(sql="INSERT INTO lake.main.t VALUES (999999999, 0, 'late')")
    admin_a.execute(sql="SET hardcharger.distribution = 'force'")
    admin_a.execute(sql="SET hardcharger.distribution = 'auto'")  # (count(*) alone is answered from the metadata)
    pinned = admin_a.scalar(sql=f"SELECT count(*) FROM lake.main.t AT (VERSION => {snapshot})")
    now = admin_a.scalar(sql="SELECT count(*) FROM lake.main.t")
    assert pinned == 60000 and now == 60001, (pinned, now)
    late = admin_a.rows(sql="SELECT filename FROM lake.main.t WHERE k = 'late'")
    assert late and late[0]["filename"].startswith("ducklake_inlined_data"), late  # no file: inlined
    admin_a.execute(sql="SET hardcharger.distribution = 'force'")
    # The inlined row is in exactly one node's share (the first's), so a distributed sum
    # counts it once; and the plan's shares say so.
    # (Over the whole table: WHERE k = 'late' alone prunes every file, leaving nothing to share out.)
    assert admin_a.scalar(sql="SELECT sum(CASE WHEN k = 'late' THEN i END) FROM lake.main.t") == 999999999
    # (count(*) alone is answered from the lake's metadata: a sum reads the rows.)
    plan = {r["item"]: r["value"] for r in admin_a.rows(sql="EXPLAIN DISTRIBUTED SELECT count(*) AS n, sum(i) AS s FROM lake.main.t")}
    assert plan["nodes"] == "node-a, node-b" and "coalesce" in plan["fragment_sql"].lower(), plan
    counted = admin_a.rows(sql="SELECT count(*) AS n, sum(i) AS s FROM lake.main.t")
    assert counted[0]["n"] == 60001 and int(counted[0]["s"]) == sum(range(60000)) + 999999999, counted

    # A distributed write (phase 2): INSERT INTO a lake table SELECT ... with a SELECT the
    # planner splits into rows. Each node writes its share as one Parquet file into the
    # lake's directory for the table; this node registers them as one snapshot.
    admin_a.execute(sql="SET hardcharger.distribution = 'auto'")  # (force refuses even a metadata query)
    admin_a.execute(sql="CREATE TABLE lake.main.t2 (i BIGINT, g INTEGER, k VARCHAR)")
    before = admin_a.scalar(sql="SELECT max(snapshot_id) FROM ducklake_snapshots('lake')")
    admin_a.execute(sql="SET hardcharger.distribution = 'force'")
    written = admin_a.execute(sql="INSERT INTO lake.main.t2 SELECT i, g, k FROM lake.main.t WHERE i % 2 = 0")
    admin_a.execute(sql="SET hardcharger.distribution = 'auto'")
    assert written.get("result", {}).get("rows_affected") == 30000 or written.get("rows_affected") == 30000, written
    assert admin_a.scalar(sql="SELECT count(*) FROM lake.main.t2") == 30000
    snapshots = admin_a.rows(sql="SELECT snapshot_id, changes FROM ducklake_snapshots('lake') ORDER BY snapshot_id DESC LIMIT 3")
    assert snapshots[0]["snapshot_id"] == before + 1, ("one snapshot for both nodes' files", before, snapshots)
    assert admin_b.scalar(sql="SELECT count(*), sum(i) FROM lake.main.t2") == admin_a.scalar(sql="SELECT count(*), sum(i) FROM lake.main.t2")
    files = admin_a.rows(sql="SELECT data_file FROM ducklake_list_files('lake', 't2') ORDER BY 1")
    assert len(files) == 2 and all("/hardcharger-writes/" in f["data_file"] and "/hc-" in f["data_file"] for f in files), files
    assert any("-node-a.parquet" in f["data_file"] for f in files) and any("-node-b.parquet" in f["data_file"] for f in files), files
    assert any(r.get("message") == "distributed INSERT" and r.get("nodes") == "2" and r.get("rows") == "30000"
               for r in a.running.log_records())
    # Off: an ordinary INSERT, one file written here.
    admin_a.execute(sql="SET hardcharger.distribution = 'off'")
    admin_a.execute(sql="INSERT INTO lake.main.t2 SELECT i, g, k FROM lake.main.t WHERE i % 2 = 1")
    assert admin_a.scalar(sql="SELECT count(*) FROM lake.main.t2") == 60001
    # Writes of other shapes, under force, each into a fresh table: either refused, saying
    # why, or the rows one node writes (a statement one node refuses is refused too).
    for n, sql in enumerate(["INSERT INTO {target} SELECT g, count(*), max(k) FROM lake.main.t GROUP BY g",
                             "INSERT INTO {target} SELECT i, g, k FROM lake.main.t ORDER BY i LIMIT 5",
                             "INSERT INTO {target} (i, g, k) SELECT i, g, k FROM lake.main.t",
                             "INSERT INTO {target} SELECT i, g FROM lake.main.t",
                             "INSERT INTO {target} VALUES (1, 2, 'x')"]):
        admin_a.execute(sql="SET hardcharger.distribution = 'off'")
        for side in ("one", "force"):
            admin_a.execute(sql=f"CREATE TABLE lake.main.shape_{side}_{n} (i BIGINT, g INTEGER, k VARCHAR)")
        try:
            admin_a.execute(sql=sql.format(target=f"lake.main.shape_one_{n}"))
            one_node_error = None
        except Exception as error:  # pylint: disable=broad-except
            one_node_error = str(error)
        admin_a.execute(sql="SET hardcharger.distribution = 'force'")
        try:
            admin_a.execute(sql=sql.format(target=f"lake.main.shape_force_{n}"))
            forced_error = None
        except Exception as error:  # pylint: disable=broad-except
            forced_error = str(error)
        admin_a.execute(sql="SET hardcharger.distribution = 'off'")
        if one_node_error is not None:
            assert forced_error is not None, (sql, one_node_error)
        elif forced_error is not None:
            assert "can't be distributed" in forced_error, (sql, forced_error)
        else:
            written = [admin_a.rows(sql=f"SELECT * FROM lake.main.shape_{side}_{n} ORDER BY ALL") for side in ("one", "force")]
            assert written[0] == written[1] and written[0], (sql, written)
    admin_a.execute(sql="SET hardcharger.distribution = 'auto'")
    admin_a.execute(sql="INSERT INTO lake.main.t2 VALUES (1, 2, 'x')")  # auto: runs as any statement
    # A write whose SELECT needs a stage first (a subquery): the stage runs, the nodes read it.
    admin_a.execute(sql="SET hardcharger.distribution = 'force'")
    written = admin_a.execute(sql="INSERT INTO lake.main.t2 SELECT i, g, k FROM lake.main.t WHERE g IN (SELECT g FROM lake.main.t WHERE i < 2)")
    admin_a.execute(sql="SET hardcharger.distribution = 'auto'")
    expected = admin_a.scalar(sql="SELECT count(*) FROM lake.main.t WHERE g IN (SELECT g FROM lake.main.t WHERE i < 2)")
    assert expected > 0 and (written.get("result", {}).get("rows_affected") == expected or written.get("rows_affected") == expected), (expected, written)
    assert admin_a.scalar(sql="SELECT count(*) FROM lake.main.t2") == 60002 + expected  # 60001, the VALUES row, the staged write
    # The nodes' rows are cast to the target's types: a SELECT giving a narrower integer lands as the column's type.
    admin_a.execute(sql="CREATE TABLE lake.main.t5 (i BIGINT, g BIGINT, k VARCHAR)")
    admin_a.execute(sql="SET hardcharger.distribution = 'force'")
    admin_a.execute(sql="INSERT INTO lake.main.t5 SELECT i, g, k FROM lake.main.t WHERE i % 2 = 0")
    admin_a.execute(sql="SET hardcharger.distribution = 'auto'")
    assert admin_a.scalar(sql="SELECT count(*) FROM lake.main.t5") == 30000
    assert admin_a.rows(sql="SELECT data_type FROM duckdb_columns() WHERE database_name = 'lake' AND table_name = 't5' AND column_name = 'g'") == [{"data_type": "BIGINT"}]
    # CREATE TABLE AS: the table is made empty from the SELECT's shape, then filled as a
    # distributed INSERT; a CTAS with an aggregate runs on one node (auto) or is refused (force).
    admin_a.execute(sql="SET hardcharger.distribution = 'force'")
    made = admin_a.execute(sql="CREATE TABLE lake.main.t3 AS SELECT i, k, g * 2 AS gg FROM lake.main.t WHERE g = 1")
    admin_a.execute(sql="SET hardcharger.distribution = 'auto'")
    assert admin_a.rows(sql="SELECT column_name, data_type FROM duckdb_columns() WHERE database_name = 'lake' AND table_name = 't3' ORDER BY column_index") == \
        [{"column_name": "i", "data_type": "BIGINT"}, {"column_name": "k", "data_type": "VARCHAR"}, {"column_name": "gg", "data_type": "INTEGER"}]
    assert admin_b.scalar(sql="SELECT count(*) FROM lake.main.t3") == admin_a.scalar(sql="SELECT count(*) FROM lake.main.t WHERE g = 1") == 15000
    assert admin_a.scalar(sql="SELECT count(*) FROM ducklake_list_files('lake', 't3')") == 2
    assert any(r.get("message") == "distributed INSERT" and r.get("table") == "lake.main.t3" for r in a.running.log_records())
    admin_a.execute(sql="SET hardcharger.distribution = 'force'")
    admin_a.execute(sql="CREATE TABLE lake.main.t4 AS SELECT g, count(*) AS n FROM lake.main.t GROUP BY g")
    admin_a.execute(sql="SET hardcharger.distribution = 'off'")
    assert admin_a.rows(sql="SELECT * FROM lake.main.t4 ORDER BY g") == \
        admin_a.rows(sql="SELECT g, count(*) AS n FROM lake.main.t GROUP BY g ORDER BY g")
    assert admin_a.scalar(sql="SELECT count(*) FROM lake.main.t4") == 4
    # CREATE OR REPLACE t AS SELECT ... FROM t: whatever DuckDB makes of it on one node, or
    # refused under force (never t read empty once made).
    admin_a.execute(sql="CREATE OR REPLACE TABLE lake.main.t6 AS SELECT i, k, gg FROM lake.main.t3 WHERE i % 2 = 0")
    admin_a.execute(sql="CREATE OR REPLACE TABLE lake.main.t6 AS SELECT i, k, gg FROM lake.main.t6 WHERE i % 4 = 0")
    plain = admin_a.scalar(sql="SELECT count(*) FROM lake.main.t6")
    admin_a.execute(sql="SET hardcharger.distribution = 'auto'")
    admin_a.execute(sql="CREATE OR REPLACE TABLE lake.main.t7 AS SELECT i, k, gg FROM lake.main.t3 WHERE i % 2 = 0")
    admin_a.execute(sql="CREATE OR REPLACE TABLE lake.main.t7 AS SELECT i, k, gg FROM lake.main.t7 WHERE i % 4 = 0")
    assert admin_a.scalar(sql="SELECT count(*) FROM lake.main.t7") == plain, plain
    admin_a.execute(sql="SET hardcharger.distribution = 'off'")
    admin_a.execute(sql="CREATE OR REPLACE TABLE lake.main.t8 AS SELECT i, k, gg FROM lake.main.t3 WHERE i % 2 = 0")
    admin_a.execute(sql="SET hardcharger.distribution = 'force'")
    try:
        admin_a.execute(sql="CREATE OR REPLACE TABLE lake.main.t8 AS SELECT i, k, gg FROM lake.main.t8 WHERE i % 4 = 0")
    except Exception as error:  # pylint: disable=broad-except
        assert "can't be distributed" in str(error), error
    else:
        admin_a.execute(sql="SET hardcharger.distribution = 'off'")
        assert admin_a.scalar(sql="SELECT count(*) FROM lake.main.t8") == plain, plain


# ---- The SQL Monitor sees the fragments ----

def test_the_monitor_shows_a_statements_fragments(launcher, pki, tmp_path):
    import json
    from test_cluster import start_node
    files = make_data(tmp_path)
    cluster_id = str(uuid.uuid4())
    port_a, port_b = free_port(), free_port()
    # Both nodes run in one directory: each its own instrumentation file.
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, cluster_port=port_a,
                   peers=[f"https://127.0.0.1:{port_b}"],
                   args=["--enable-instrumentation", "--instrumentation-db-path", str(tmp_path / "instr-a.duckdb")])
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, cluster_port=port_b,
                   peers=[f"https://127.0.0.1:{port_a}"],
                   args=["--enable-instrumentation", "--instrumentation-db-path", str(tmp_path / "instr-b.duckdb")])
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin = a.running.admin()
    admin.execute(sql="SET hardcharger.distribution = 'force'")
    admin.execute(sql="SET hardcharger.query_tag = '{\"job\":\"user-workload\"}'")
    admin.execute(sql="SET hardcharger.capture_query_profile = 'standard'")
    rows = admin.rows(sql=f"SELECT g, sum(i) AS total FROM read_parquet('{files}') GROUP BY g ORDER BY g")
    assert len(rows) == 5
    # Live: the finished statement's record carries the fragments by node.
    monitor = a.running.admin()
    live = [r for r in monitor.rows(sql="SELECT sql_text, status, distribution, query_tag FROM hardcharger_live_queries()")
            if r["distribution"] is not None]
    assert live, monitor.rows(sql="SELECT sql_text, status, distribution FROM hardcharger_live_queries()")
    record = live[-1]
    assert "GROUP BY g" in record["sql_text"] and record["status"] == "success", record
    assert json.loads(record["query_tag"]) == {"job": "user-workload"}
    distribution = json.loads(record["distribution"])
    assert distribution["plan"] == "fragments" and distribution["nodes"] == 2 and distribution["state"] == "merging"
    fragments = {f["node"]: f for f in distribution["fragments"]}
    assert set(fragments) == {"node-a", "node-b"}, distribution
    assert all(f["state"] == "succeeded" and f["rows"] == 5 and f["duration_ms"] >= 0 for f in fragments.values()), distribution
    assert distribution["started_at"] <= distribution["finished_at"]
    # History: the same, written by the instrumentation writer.
    assert eventually(check=lambda: monitor.scalar(
        sql="SELECT count(*) FROM _hardcharger_instr.main.execution_details WHERE distribution IS NOT NULL AND sql_text LIKE '%GROUP BY g%'") >= 1)
    stored = json.loads(monitor.scalar(
        sql="SELECT distribution::VARCHAR FROM _hardcharger_instr.main.execution_details WHERE distribution IS NOT NULL AND sql_text LIKE '%GROUP BY g%' LIMIT 1"))
    assert stored["nodes"] == 2 and {f["node"] for f in stored["fragments"]} == {"node-a", "node-b"}
    # Generated worker statements and peer polling carry explicit internal tags;
    # the user's coordinator query above keeps its own tags.
    monitor.rows(sql="SELECT * FROM hardcharger_cluster_live_queries()")
    for node in (a, b):
        observer = node.running.admin()
        for sql_match in ("%EXPORT_STATE%", "SET SESSION arrow_output_version%", "SELECT * FROM hardcharger_live_queries()"):
            assert eventually(check=lambda: observer.scalar(
                sql="SELECT count(*) FROM _hardcharger_instr.main.execution_details "
                    "WHERE sql_text LIKE ? AND json_extract_string(query_tag, '$.internal') = 'true'",
                parameters=[sql_match]) > 0)
        # The coordinator and worker have different instrumentation stores. Fetch the tree
        # by the peer statement ID recorded on this exact fragment, as the inspector does.
        peer = node.node_name
        marker = fragments[peer]["statement_id"]
        worker_sql = ("SELECT query_profile::VARCHAR AS profile FROM _hardcharger_instr.main.execution_details "
                      f"WHERE statement_id = '{marker}' AND json_extract_string(query_tag, '$.internal') = 'true'")
        assert eventually(check=lambda: (rows := monitor.rows(
            sql="SELECT * FROM hardcharger_cluster_fragments(?, ?)", parameters=[worker_sql, peer]))
            and rows[0]["profile"] and "READ_PARQUET" in rows[0]["profile"].upper())
    # A statement run here alone has none.
    admin.execute(sql="SET hardcharger.distribution = 'off'")
    admin.rows(sql=f"SELECT count(*) AS n FROM read_parquet('{files}')")
    plain = [r for r in monitor.rows(sql="SELECT sql_text, distribution FROM hardcharger_live_queries()") if "count(*) AS n" in r["sql_text"]]
    assert plain and plain[-1]["distribution"] is None, plain


# ---- A node lost between the plan and the run ----

def test_a_lost_nodes_share_runs_on_another_node(launcher, pki, tmp_path):
    import json
    from test_cluster import start_node
    files = make_data(tmp_path)
    cluster_id = str(uuid.uuid4())
    port_a, port_b = free_port(), free_port()
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, cluster_port=port_a,
                   peers=[f"https://127.0.0.1:{port_b}"],
                   args=["--enable-instrumentation", "--instrumentation-db-path", str(tmp_path / "instr-a.duckdb")])
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, cluster_port=port_b,
                   peers=[f"https://127.0.0.1:{port_a}"],
                   args=["--enable-instrumentation", "--instrumentation-db-path", str(tmp_path / "instr-b.duckdb")])
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin = a.running.admin()
    statement = f"SELECT g, sum(i) AS total, count(*) AS n FROM read_parquet('{files}') GROUP BY g ORDER BY g"
    admin.execute(sql="SET hardcharger.distribution = 'off'")
    expected = admin.rows(sql=statement)
    admin.execute(sql="SET hardcharger.distribution = 'force'")
    # node-b dies; node-a still counts it alive (heard within five heartbeats), plans its
    # share, cannot reach it, and runs that share itself.
    b.running.process.kill()
    b.running.process.wait(timeout=10)
    plan = {r["item"]: r["value"] for r in admin.rows(sql=f"EXPLAIN DISTRIBUTED {statement}")}
    assert plan["nodes"] == "node-a, node-b", plan
    assert admin.rows(sql=statement) == expected
    assert any(r.get("message") == "fragment retried on another node" and r.get("lost") == "node-b" and r.get("on") == "node-a"
               for r in a.running.log_records()), [r for r in a.running.log_records() if "fragment" in r.get("message", "")]
    live = [r for r in a.running.admin().rows(sql="SELECT sql_text, distribution FROM hardcharger_live_queries()")
            if r["distribution"] is not None and "GROUP BY g" in r["sql_text"]]
    distribution = json.loads(live[-1]["distribution"])
    by_node = {f["node"]: f for f in distribution["fragments"]}
    assert by_node["node-b"]["state"] == "succeeded" and by_node["node-b"]["retried_on"] == "node-a", distribution
    assert by_node["node-a"]["state"] == "succeeded" and "retried_on" not in by_node["node-a"], distribution
    retried = by_node["node-b"]
    assert "$hc_file_" in retried["sql"] and "$hc_file_" in retried["retry_original_sql"]
    assert retried["parameters"] == retried["retry_original_parameters"]
    assert any(p.get("value") == files for p in retried["parameters"]), retried


# ---- Broadcast joins (class B): the big side split, the small sides read whole ----

def test_a_join_splits_its_big_side_and_broadcasts_the_rest(launcher, pki, tmp_path):
    files = make_data(tmp_path)  # eight files, k in k0..k96
    con = duckdb.connect()
    dim = tmp_path / "dim.parquet"
    con.execute(f"COPY (SELECT 'k' || range AS k, range % 3 AS region, 'name-' || range AS name FROM range(97)) TO '{dim}' (FORMAT parquet)")
    cluster_id, a, b = two_nodes(launcher, pki)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin = a.running.admin()

    def both(sql):
        admin.execute(sql="SET hardcharger.distribution = 'off'")
        local = admin.rows(sql=sql)
        admin.execute(sql="SET hardcharger.distribution = 'force'")
        return local, admin.rows(sql=sql)

    # An inner join: facts split, the dimension read whole by both nodes.
    sql = (f"SELECT d.region, sum(f.i) AS total, count(*) AS n, count(DISTINCT d.name) IS NULL AS never FROM read_parquet('{files}') AS f "
           f"JOIN read_parquet('{dim}') AS d ON f.k = d.k GROUP BY d.region ORDER BY d.region")
    local, distributed = both(sql)
    assert local == distributed and len(local) == 3, (local, distributed)
    sql = sql.replace(", count(DISTINCT d.name) IS NULL AS never", "")
    plan = {r["item"]: r["value"] for r in admin.rows(sql=f"EXPLAIN DISTRIBUTED {sql}")}
    assert plan["eligible"] == "true" and plan["would_distribute"] == "true", plan
    local, distributed = both(sql)
    assert local == distributed and len(local) == 3, (local, distributed)
    # A left join with the big side on the left: split; on the right: not (its rows must be
    # kept once, not once per node).
    sql = (f"SELECT d.region, count(f.i) AS n FROM read_parquet('{files}') AS f LEFT JOIN read_parquet('{dim}') AS d ON f.k = d.k "
           f"GROUP BY d.region ORDER BY d.region")
    local, distributed = both(sql)
    assert local == distributed
    # With the big side on the right of a LEFT JOIN, the preserved side is the dimension: its
    # rows are kept once each, not once per node.
    sql = f"SELECT count(*) AS n FROM read_parquet('{dim}') AS d LEFT JOIN read_parquet('{files}') AS f ON f.k = d.k"
    local, distributed = both(sql)
    assert local == distributed == [{"n": 400000}]
    # A FULL join keeps rows of both sides, each once (a dimension row no fact matches too).
    sql = (f"SELECT count(*) AS n, count(f.i) AS facts, count(d.k) AS dims FROM read_parquet('{dim}') AS d "
           f"FULL JOIN read_parquet('{files}') AS f ON f.k = d.k AND d.region < 2")
    local, distributed = both(sql)
    assert local == distributed and local[0]["n"] > local[0]["facts"], (local, distributed)
    # A plain scan over a join, and a join with a local table (which no other node has).
    local, distributed = both(f"SELECT f.i, d.name FROM read_parquet('{files}') AS f JOIN read_parquet('{dim}') AS d ON f.k = d.k WHERE f.i % 50000 = 3 ORDER BY f.i")
    assert local == distributed and len(local) == 8
    admin.execute(sql="SET hardcharger.distribution = 'auto'")  # (force refuses a CTAS into a local table too)
    admin.execute(sql="CREATE TABLE here AS SELECT 'k1' AS k, 'local' AS name")
    admin.execute(sql="SET hardcharger.distribution = 'force'")
    local, distributed = both(f"SELECT count(*) AS n, max(f.i) AS top FROM read_parquet('{files}') AS f JOIN here USING (k)")
    admin.execute(sql="SET hardcharger.distribution = 'force'")
    assert local == distributed and local[0]["n"] > 0, (local, distributed)
    # A source with no alias joined to another.
    local, distributed = both(f"SELECT count(*) AS n FROM read_parquet('{files}') JOIN read_parquet('{dim}') AS d USING (k)")
    assert local == distributed == [{"n": 400000}], (local, distributed)


# ---- Exact distinct (phase 2) ----

def test_distinct_aggregates_are_exact_across_the_nodes(launcher, pki, tmp_path):
    files = make_data(tmp_path)
    cluster_id, a, b = two_nodes(launcher, pki)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin = a.running.admin()
    sql = (f"SELECT g, count(DISTINCT k) AS keys, sum(DISTINCT i % 10) AS digits, count(*) AS n, sum(i) AS total, "
           f"approx_count_distinct(k) AS about FROM read_parquet('{files}') WHERE i % 7 <> 2 GROUP BY g "
           f"HAVING count(DISTINCT k) > 90 ORDER BY keys DESC, g")
    admin.execute(sql="SET hardcharger.distribution = 'force'")
    plan = {r["item"]: r["value"] for r in admin.rows(sql=f"EXPLAIN DISTRIBUTED {sql}")}
    assert plan["eligible"] == "true", plan
    admin.execute(sql="SET hardcharger.distribution = 'off'")
    local = admin.rows(sql=sql)
    admin.execute(sql="SET hardcharger.distribution = 'force'")
    assert admin.rows(sql=sql) == local and len(local) == 5 and local[0]["keys"] == 97, local
    # Without a GROUP BY: one group, the distinct values the only grouping of the fragment.
    sql = f"SELECT count(DISTINCT g) AS groups, count(*) AS n FROM read_parquet('{files}')"
    admin.execute(sql="SET hardcharger.distribution = 'off'")
    local = admin.rows(sql=sql)
    admin.execute(sql="SET hardcharger.distribution = 'force'")
    assert admin.rows(sql=sql) == local == [{"groups": 5, "n": 400000}]


# ---- Stages: subqueries, WITH clauses and derived tables run first (phase 3, first form) ----

@pytest.mark.parametrize("custom_spill", [False, True])
def test_subqueries_with_clauses_and_derived_tables_match_one_node(launcher, pki, tmp_path, custom_spill):
    import json
    from test_cluster import start_node
    spill_args = ["--cluster-spill-directory", str(tmp_path / "nvme données")] if custom_spill else []
    files = make_data(tmp_path)  # eight files: i, g (0..4), k (k0..k96), even
    cluster_id = str(uuid.uuid4())
    port_a, port_b = free_port(), free_port()
    # A stage budget of one byte: every stage and exchange share spills to disk and is read
    # back (the TPC-H oracle keeps them in memory).
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, cluster_port=port_a,
                   peers=[f"https://127.0.0.1:{port_b}"],
                   args=["--enable-instrumentation", "--instrumentation-db-path", str(tmp_path / "instr-a.duckdb"),
                         "--cluster-stage-memory-bytes", "1", *spill_args])
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, cluster_port=port_b,
                   peers=[f"https://127.0.0.1:{port_a}"],
                   args=["--enable-instrumentation", "--instrumentation-db-path", str(tmp_path / "instr-b.duckdb"),
                         "--cluster-stage-memory-bytes", "1", *spill_args])
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin = a.running.admin()
    spill_dir = next(r["spill_dir"] for r in a.running.log_records() if r.get("message") == "cluster stages")
    assert os.path.isdir(spill_dir), spill_dir
    if custom_spill:
        # As paths: the server spells them with '/' on Windows too.
        assert pathlib.Path(os.path.dirname(spill_dir)) == tmp_path / "nvme données", spill_dir
    else:
        assert spill_dir.endswith("/stages"), spill_dir

    def both(sql):
        admin.execute(sql="SET hardcharger.distribution = 'off'")
        local = admin.rows(sql=sql)
        admin.execute(sql="SET hardcharger.distribution = 'force'")
        return local, admin.rows(sql=sql)

    def explain(sql):
        admin.execute(sql="SET hardcharger.distribution = 'force'")
        return {r["item"]: r["value"] for r in admin.rows(sql=f"EXPLAIN DISTRIBUTED {sql}")}

    # A fragment runs once per node per stage (its rows are bound and scanned once).
    admin.execute(sql="SET hardcharger.distribution = 'force'")
    table, document = run_query(session=admin, sql=f"SELECT g, sum(i) AS total FROM read_parquet('{files}') GROUP BY g ORDER BY g")
    assert table.num_rows == 5
    ran = [(f["node"], f["stage"]) for f in document["distribution"]["fragments"]]
    assert len(ran) == len(set(ran)) and {node for node, _ in ran} == {"node-a", "node-b"}, ran
    on_b = b.running.admin()

    # An IN subquery over the files.
    sql = (f"SELECT g, count(*) AS n, sum(i) AS total FROM read_parquet('{files}') "
           f"WHERE k IN (SELECT k FROM read_parquet('{files}') WHERE i < 5) GROUP BY g ORDER BY g")
    plan = explain(sql)
    assert plan["eligible"] == "true" and plan["would_distribute"] == "true", plan
    admin.execute(sql="SET hardcharger.capture_query_profile = 'standard'")
    local, distributed = both(sql)
    admin.execute(sql="SET hardcharger.capture_query_profile = 'off'")
    assert local == distributed and len(local) == 5 and 0 < sum(r["n"] for r in local) < 400000, (local, distributed)
    # The Monitor sees the stage's fragments and the statement's own, each under its stage.
    monitor = a.running.admin()
    live = [r for r in monitor.rows(sql="SELECT sql_text, status, distribution FROM hardcharger_live_queries()")
            if r["distribution"] is not None and "i < 5" in r["sql_text"]]
    assert live, monitor.rows(sql="SELECT sql_text, distribution FROM hardcharger_live_queries()")
    distribution = json.loads(live[-1]["distribution"])
    assert distribution["planner"] == "plan" and distribution["nodes"] == 2, distribution
    assert {f["node"] for f in distribution["fragments"]} == {"node-a", "node-b"}, distribution
    assert {f["stage"] for f in distribution["fragments"]} <= {s["stage"] for s in distribution["stages"]}, distribution
    # The stage budget is one byte. Keep the union's duplicate rows until
    # the join filters them, then distribute the outer aggregate.
    sql = (f"WITH matched AS (SELECT u.i FROM (SELECT i FROM read_parquet('{files}') "
           f"UNION ALL SELECT i FROM read_parquet('{files}')) u "
           f"JOIN read_parquet('{files}') d ON d.i = u.i WHERE d.i = 17) "
           f"SELECT count(*) AS n FROM read_parquet('{files}') f JOIN matched m ON f.i = m.i")
    assert both(sql) == ([{"n": 2}], [{"n": 2}])
    # The spilled files are the server's own: no statement reads them, as any user.
    admin.execute(sql="SET hardcharger.distribution = 'auto'")
    problem = admin.error(sql=f"SELECT * FROM glob('{spill_dir}/*')")
    assert "staged rows" in problem["detail"] or "sensitive" in problem["detail"].lower() or "refused" in problem["detail"].lower(), problem
    # The stage's rows are let go with the statement's result, their files too.
    def stages_left(on=admin):
        on.execute(sql="SET hardcharger.distribution = 'auto'")  # (force would refuse the listing itself)
        return on.rows(sql="SELECT id FROM hardcharger_cluster_stages()")
    assert eventually(check=lambda: stages_left() == [])
    assert os.listdir(spill_dir) == [], os.listdir(spill_dir)

    # A scalar subquery in HAVING (the merge reads the stage here) and in the select list.
    sql = (f"SELECT g, sum(i) AS total, (SELECT max(i) FROM read_parquet('{files}')) AS top FROM read_parquet('{files}') "
           f"GROUP BY g HAVING sum(i) > (SELECT avg(i) * 80000 FROM read_parquet('{files}')) ORDER BY g")
    plan = explain(sql)
    assert plan["eligible"] == "true", plan
    local, distributed = both(sql)
    assert local == distributed and 0 < len(local) < 5, (local, distributed)

    # A WITH clause used twice (TPC-H 15's shape).
    sql = (f"WITH per_key AS (SELECT k, sum(i) AS total FROM read_parquet('{files}') GROUP BY k) "
           f"SELECT k, total FROM per_key WHERE total = (SELECT max(total) FROM per_key) ORDER BY k")
    plan = explain(sql)
    assert plan["eligible"] == "true", plan
    local, distributed = both(sql)
    assert local == distributed and len(local) == 1, (local, distributed)

    # A derived table with aggregates under an outer aggregate (TPC-H 13's shape), with
    # column aliases on the derived table.
    sql = (f"SELECT n, count(*) AS keys FROM (SELECT k, count(*) AS c FROM read_parquet('{files}') GROUP BY k) "
           f"AS per_key(key, n) GROUP BY n ORDER BY n")
    plan = explain(sql)
    assert plan["eligible"] == "true", plan
    local, distributed = both(sql)
    assert local == distributed and sum(r["keys"] for r in local) == 97, (local, distributed)

    # A grouped derived table joined with the split source.
    sql = (f"SELECT f.g, count(*) AS n FROM read_parquet('{files}') AS f "
           f"JOIN (SELECT k, count(*) AS c FROM read_parquet('{files}') GROUP BY k HAVING count(*) > 4000) AS big ON f.k = big.k "
           f"GROUP BY f.g ORDER BY f.g")
    plan = explain(sql)
    assert plan["eligible"] == "true", plan
    local, distributed = both(sql)
    assert local == distributed and len(local) == 5, (local, distributed)

    # A correlated subquery over sources every node has.
    sql = (f"SELECT g, count(*) AS n FROM read_parquet('{files}') AS f "
           f"WHERE i > (SELECT avg(o.i) FROM read_parquet('{files}') AS o WHERE o.g = f.g) GROUP BY g ORDER BY g")
    plan = explain(sql)
    assert plan["eligible"] == "true" and plan["would_distribute"] == "true", plan
    local, distributed = both(sql)
    assert local == distributed and len(local) == 5, (local, distributed)
    # Over a table only this node has.
    admin.execute(sql="SET hardcharger.distribution = 'auto'")
    admin.execute(sql="CREATE TABLE thresholds AS SELECT range AS g, range * 70000 AS floor FROM range(5)")
    sql = (f"SELECT g, count(*) AS n FROM read_parquet('{files}') AS f "
           f"WHERE i > (SELECT floor FROM thresholds t WHERE t.g = f.g) GROUP BY g ORDER BY g")
    local, distributed = both(sql)
    assert local == distributed and len(local) == 5, (local, distributed)
    admin.execute(sql="SET hardcharger.distribution = 'auto'")
    assert len(admin.rows(sql=sql)) == 5
    # Nothing is left behind, on either node.
    assert stages_left() == [] and stages_left(on=on_b) == []

    # Found by review (2026-11-04): what a planner got subtly wrong before.
    # Subtotals, real NULLs, and grouping masks survive the partial aggregate exchange.
    rollup = (f"SELECT NULLIF(g, 2) AS bucket, even, grouping(even) AS subtotal, grouping_id(even, NULLIF(g, 2)) AS mask, "
              f"count(*) AS n, avg(i)::DECIMAL(16,4) AS mean FROM read_parquet('{files}') "
              "GROUP BY ROLLUP(NULLIF(g, 2), even) HAVING count(*) > 0 ORDER BY mask, bucket, even")
    plan = explain(rollup)
    assert plan["eligible"] == "true", plan
    local, distributed = both(rollup)
    assert local == distributed and len(local) > 5
    sql = (f"SELECT g, count(*) AS n FROM read_parquet('{files}') WHERE i < 0 "
           "GROUP BY GROUPING SETS ((g), ())")
    assert both(sql) == ([{"g": None, "n": 0}], [{"g": None, "n": 0}])
    admin.execute(sql="SET hardcharger.distribution = 'auto'")
    # ORDER BY a qualified source column, a result column or not.
    admin.execute(sql="CREATE TABLE names AS SELECT 'k' || range AS k, 'name-' || range AS name FROM range(97)")
    admin.execute(sql=f"COPY names TO '{tmp_path / 'names.parquet'}' (FORMAT parquet)")
    names = str(tmp_path / "names.parquet")
    sql = (f"SELECT a.i, d.name FROM read_parquet('{files}') AS a JOIN read_parquet('{names}') AS d ON a.k = d.k "
           f"WHERE a.i % 50000 = 7 ORDER BY a.i LIMIT 5")
    plan = explain(sql)
    assert plan["eligible"] == "true", plan
    local, distributed = both(sql)
    assert local == distributed and len(local) == 5, (local, distributed)
    local, distributed = both(sql.replace("ORDER BY a.i", "ORDER BY d.k, a.i"))
    assert local == distributed and len(local) == 5, (local, distributed)
    # A WITH clause referenced in another case.
    sql = (f"WITH per_key AS (SELECT k, count(*) AS n FROM read_parquet('{files}') GROUP BY k) "
           f"SELECT k, n FROM PER_KEY WHERE n > 4000 ORDER BY k")
    plan = explain(sql)
    assert plan["eligible"] == "true", plan
    local, distributed = both(sql)
    assert local == distributed and len(local) > 0, (local, distributed)
    # A literal that looks like the planner's own quoting.
    sql = f"SELECT g, count(*) AS n FROM read_parquet('{files}') WHERE k <> '$hc_fragment$' AND k <> '$hcf' GROUP BY g ORDER BY g"
    local, distributed = both(sql)
    assert local == distributed and len(local) == 5
    # A correlated subquery over a local table inside a subquery: what it declared is let go
    # with the statement, not an hour later.
    admin.execute(sql="SET hardcharger.distribution = 'auto'")
    sql = (f"SELECT g, count(*) AS n FROM read_parquet('{files}') AS f WHERE i IN "
           f"(SELECT o.i FROM read_parquet('{files}') AS o WHERE o.i > (SELECT floor FROM thresholds t WHERE t.g = o.g)) GROUP BY g ORDER BY g")
    local, distributed = both(sql)
    assert local == distributed and len(local) == 5
    assert eventually(check=lambda: stages_left() == []), stages_left()

    # Two sources joined by equal keys.
    con = duckdb.connect()
    data2 = tmp_path / "data2"
    data2.mkdir()
    for f in range(8):
        con.execute(f"COPY (SELECT range AS i2, range % 11 AS v FROM range({f * 50000}, {(f + 1) * 50000})) "
                    f"TO '{data2 / f'part-{f}.parquet'}' (FORMAT parquet)")
    files2 = str(data2 / "*.parquet")
    sql = (f"SELECT a.g, count(*) AS n, sum(b.v) AS total FROM read_parquet('{files}') AS a "
           f"JOIN read_parquet('{files2}') AS b ON a.i = b.i2 WHERE b.v <> 3 GROUP BY a.g ORDER BY a.g")
    admin.execute(sql="SET hardcharger.exchange_bloom = false; SET hardcharger.ndv_background = false")
    local, distributed = both(sql)
    assert local == distributed and len(local) == 5 and sum(r["n"] for r in local) == 400000 * 10 // 11, (local, distributed)
    # The same with the keys unqualified (as TPC-H writes them), and in the WHERE of a comma join.
    sql = (f"SELECT g, count(*) AS n FROM read_parquet('{files}') AS a, read_parquet('{files2}') AS b "
           f"WHERE i = i2 AND v = 3 GROUP BY g ORDER BY g")
    admin.execute(sql="SET hardcharger.capture_query_profile = 'standard'")
    local, distributed = both(sql)
    assert local == distributed and len(local) == 5, (local, distributed)
    # The Monitor shows the statement's stages and fragments; each node keeps a profile of
    # its fragments, and the history the same fragments once the result is closed.
    live = monitor.rows(sql="SELECT execution_id, distribution FROM hardcharger_live_queries() "
                            "WHERE sql_text = ? AND distribution IS NOT NULL", parameters=[sql])
    assert len(live) == 1
    distribution = json.loads(live[0]["distribution"])
    assert distribution["planner"] == "plan" and distribution["stages"], distribution
    admin.execute(sql="SET hardcharger.capture_query_profile = 'off'")
    ran = {(f["node"], f["stage"], f["statement_id"]) for f in distribution["fragments"]}
    assert {node for node, _, _ in ran} == {"node-a", "node-b"}, distribution
    for node, _, statement_id in ran:
        observer = monitor if node == "node-a" else on_b
        assert eventually(check=lambda: observer.scalar(
            sql="SELECT count(*) FROM _hardcharger_instr.main.execution_details WHERE statement_id = ? "
                "AND query_profile IS NOT NULL", parameters=[statement_id]) == 1), (node, statement_id)

    def stored_fragments():
        rows = monitor.rows(sql="SELECT distribution FROM _hardcharger_instr.main.execution_details "
                                "WHERE execution_id = ?", parameters=[live[0]["execution_id"]])
        if not rows or not rows[0]["distribution"]:
            return set()
        return {(f["node"], f["stage"], f["statement_id"]) for f in json.loads(rows[0]["distribution"])["fragments"]}

    assert eventually(check=lambda: stored_fragments() == ran)
    # What the nodes kept for it is let go with the statement's result.
    assert eventually(check=lambda: stages_left() == [] and stages_left(on=on_b) == [])
    # Window functions partitioned by a column of the split source, and without PARTITION BY or
    # partitioned differently.
    sql = (f"SELECT g, i, row_number() OVER (PARTITION BY g ORDER BY i DESC) AS r, sum(i) OVER (PARTITION BY g) AS s "
           f"FROM read_parquet('{files}') AS a WHERE i % 997 = 0 ORDER BY g, i")
    plan = explain(sql)
    assert plan["eligible"] == "true", plan
    local, distributed = both(sql)
    assert local == distributed and len(local) > 100, (len(local), len(distributed))
    # A NATURAL JOIN names its columns nowhere: a side sent between the nodes keeps every column.
    con.execute(f"COPY (SELECT range AS g, 'group-' || range AS label FROM range(5)) TO '{tmp_path / 'groups.parquet'}' (FORMAT parquet)")
    sql = (f"SELECT b.i, b.g, label, row_number() OVER (PARTITION BY b.g ORDER BY b.i DESC) AS r "
           f"FROM read_parquet('{files}') AS b NATURAL JOIN read_parquet('{tmp_path / 'groups.parquet'}') AS d WHERE b.i % 997 = 0 ORDER BY b.g, b.i")
    local, distributed = both(sql)
    assert local == distributed and len(local) > 100, (len(local), len(distributed))
    # The same NATURAL JOIN without a window, as a broadcast join: the dimension gets no
    # filename column to join on either.
    sql = (f"SELECT b.g, label, count(*) AS n FROM read_parquet('{files}') AS b NATURAL JOIN read_parquet('{tmp_path / 'groups.parquet'}') AS d "
           f"GROUP BY b.g, label ORDER BY b.g")
    local, distributed = both(sql)
    assert local == distributed and len(local) == 5, (local, distributed)
    for sql in [
        f"SELECT i, row_number() OVER (ORDER BY i) AS r FROM read_parquet('{files}') AS a ORDER BY i LIMIT 3",
        f"SELECT i, row_number() OVER (PARTITION BY g ORDER BY i) AS r, rank() OVER (PARTITION BY k ORDER BY i) AS q "
        f"FROM read_parquet('{files}') AS a ORDER BY i LIMIT 3",
    ]:
        local, distributed = both(sql)
        assert local == distributed and len(local) == 3, (sql, local, distributed)
    # Finalize all groups and apply HAVING before evaluating windows or limiting the result.
    sql = (f"SELECT g, k, sum(count(*)) OVER (PARTITION BY g) AS partition_rows, "
           f"rank() OVER (ORDER BY sum(i) DESC) AS r FROM read_parquet('{files}') AS a "
           "GROUP BY g, k HAVING count(*) > 1 ORDER BY r, g, k LIMIT 7")
    local, distributed = both(sql)
    assert len(local) == 7 and local == distributed
    # A small second source.
    small = tmp_path / "small.parquet"
    con.execute(f"COPY (SELECT range AS i2, range % 11 AS v FROM range(1000)) TO '{small}' (FORMAT parquet)")
    local, distributed = both(f"SELECT a.g, count(*) AS n FROM read_parquet('{files}') AS a "
                              f"JOIN read_parquet('{small}') AS b ON a.i = b.i2 GROUP BY a.g ORDER BY a.g")
    assert local == distributed and sum(r["n"] for r in local) == 1000, (local, distributed)


# ---- A node lost between the keep and the join ----

def test_a_lost_nodes_fragment_is_run_as_that_node_only_when_keyed_by_name(launcher, pki, tmp_path):
    """When a node is gone, another runs its fragment as that node: a fragment that names its
    rows by node name gives that node's rows; one keyed by rank cannot be run elsewhere (the
    live nodes' ranks changed): an error, never rows counted twice."""
    files = make_data(tmp_path)  # eight files
    cluster_id, a, b = two_nodes(launcher, pki)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin = a.running.admin()
    paths = sorted(str(p) for p in (tmp_path / "data").glob("*.parquet"))
    bs = ", ".join(f"'{p}'" for p in paths[1::2])
    by_name = (f"SELECT sum(n) AS total FROM hardcharger_cluster_fragments($f$SELECT count(*) AS n FROM read_parquet('{files}', filename = true) "
               f"WHERE CASE HARDCHARGER_CLUSTER_NODE() WHEN 'node-a' THEN COALESCE(filename NOT IN ({bs}), TRUE) WHEN 'node-b' THEN filename IN ({bs}) ELSE FALSE END$f$, 'node-a,node-b')")
    by_rank = (f"SELECT count(*) FROM hardcharger_cluster_fragments($f$SELECT count(*) AS n FROM read_parquet('{files}', filename = true) "
               f"WHERE hash(filename) % HARDCHARGER_CLUSTER_SIZE() = HARDCHARGER_CLUSTER_RANK()$f$, 'node-a,node-b')")
    assert admin.rows(sql=by_name) == [{"total": 400000}]
    # node-b dies.
    b.running.process.kill()
    assert eventually(check=lambda: alive_names(a) == {"node-a"}, timeout=30), a.members()
    admin.execute(sql="SET hardcharger.distribution = 'auto'")
    problem = admin.error(sql=by_rank)
    assert "cannot be run elsewhere" in problem["detail"], problem
    assert admin.rows(sql=by_name) == [{"total": 400000}]


class CuttingProxy:
    """A TCP proxy in front of a node's cluster port that, once one connection has carried
    `cut_after` bytes back from the node (a result in the middle of its transfer), drops
    every connection and stops listening: the node is gone, in the middle of its rows."""

    def __init__(self, target_port: int, cut_after: int):
        import socket
        import threading
        self.target_port, self.cut_after = target_port, cut_after
        self.cut = threading.Event()
        self.listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen(64)
        self.port = self.listener.getsockname()[1]
        self.sockets, self.lock = [], threading.Lock()
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        import socket
        import threading
        while not self.cut.is_set():
            try:
                client, _ = self.listener.accept()
            except OSError:
                return
            if self.cut.is_set():  # taken after the cut: the node is gone
                client.close()
                return
            try:
                upstream = socket.create_connection(("127.0.0.1", self.target_port))
            except OSError:  # the node is not up yet
                client.close()
                continue
            with self.lock:
                self.sockets += [client, upstream]
            threading.Thread(target=self._pipe, args=(client, upstream, False), daemon=True).start()
            threading.Thread(target=self._pipe, args=(upstream, client, True), daemon=True).start()

    def _pipe(self, source, sink, from_node):
        carried = 0
        try:
            while True:
                data = source.recv(65536)
                if not data:
                    break
                sink.sendall(data)
                carried += len(data)
                if from_node and carried > self.cut_after and not self.cut.is_set():
                    self.drop()
                    return
        except OSError:
            pass

    def drop(self):
        import socket
        self.cut.set()
        # Closing a listener does not wake a thread blocked in accept() on Linux (it does on
        # macOS): that thread would take the next connection and pipe it to the node, so
        # the "gone" node still answered. shutdown() wakes it everywhere.
        try:
            self.listener.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.listener.close()
        with self.lock:
            for sock in self.sockets:
                try:
                    sock.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                sock.close()


def test_a_node_lost_in_the_middle_of_its_rows_is_replaced(launcher, pki, tmp_path):
    """A node lost while its rows are on the way (the connection cut after its first batch, in
    the middle of its second): the rows read from it so far are dropped (its first batch is
    held back until the second comes), its share runs again on a live node as that node, and the answer is the
    one-node answer: nothing counted twice or lost."""
    files = make_data(tmp_path)  # eight files of 50,000 rows
    cluster_id = str(uuid.uuid4())
    port_a, port_b = free_port(), free_port()
    # node-b's 200,000 rows go as two batches (result_batch_rows 122,880): the first arrives
    # within ~2.1 MB, the second ends at ~4.4 MB. Cut between them: the first is held, not counted.
    proxy = CuttingProxy(target_port=port_b, cut_after=3_200_000)
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, cluster_port=port_a,
                   peers=[f"https://127.0.0.1:{proxy.port}"])
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, cluster_port=port_b,
                   peers=[f"https://127.0.0.1:{port_a}"], args=["--cluster-advertise-url", f"https://127.0.0.1:{proxy.port}"])
    try:
        assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
        admin = a.running.admin()
        admin.execute(sql="SET hardcharger.distribution = 'off'")
        expected = admin.rows(sql=f"SELECT count(*) AS n, sum(i) AS total, sum(length(md5(i::VARCHAR))) AS pad "
                                  f"FROM read_parquet('{files}')")
        paths = sorted(str(p) for p in (tmp_path / "data").glob("*.parquet"))
        bs = ", ".join(f"'{p}'" for p in paths[1::2])
        fragment = (f"SELECT i, md5(i::VARCHAR) AS pad FROM read_parquet('{files}', filename = true) "
                    f"WHERE CASE HARDCHARGER_CLUSTER_NODE() WHEN 'node-a' THEN COALESCE(filename NOT IN ({bs}), TRUE) "
                    f"WHEN 'node-b' THEN filename IN ({bs}) ELSE FALSE END")
        rows = admin.rows(sql=f"SELECT count(*) AS n, sum(i) AS total, sum(length(pad)) AS pad "
                              f"FROM hardcharger_cluster_fragments($f${fragment}$f$, 'node-a,node-b')")
        assert proxy.cut.is_set()
        assert rows == expected, (rows, expected)
        lost = [r for r in a.running.log_records() if r.get("message") == "fragment stream lost in the middle, its share read again"]
        assert lost and lost[0].get("lost") == "node-b" and lost[0].get("on") == "node-a", lost
        assert int(lost[0]["dropped_rows"]) > 0, lost  # rows had arrived from node-b: dropped, not counted
    finally:
        proxy.drop()


# ---- Three nodes ----

def test_stages_exchanges_and_windows_on_three_nodes(launcher, pki, tmp_path):
    """Everything above runs on two nodes; how rows are sent between the nodes changes with
    the node count, so once more on three."""
    files = make_data(tmp_path)
    con = duckdb.connect()
    data2 = tmp_path / "data2"
    data2.mkdir()
    for f in range(8):
        con.execute(f"COPY (SELECT range AS i2, range % 11 AS v FROM range({f * 50000}, {(f + 1) * 50000})) "
                    f"TO '{data2 / f'part-{f}.parquet'}' (FORMAT parquet)")
    files2 = str(data2 / "*.parquet")
    cluster_id = str(uuid.uuid4())
    ports = {name: free_port() for name in ("node-a", "node-b", "node-c")}
    nodes = {}
    for name, port in ports.items():
        peers = [f"https://127.0.0.1:{p}" for n, p in ports.items() if n != name]
        nodes[name] = start_node(launcher, cluster_id=cluster_id, node_name=name, pki=pki, cluster_port=port, peers=peers)
    a = nodes["node-a"]
    assert eventually(check=lambda: alive_names(a) == set(ports), timeout=30), a.members()
    admin = a.running.admin()
    admin.execute(sql="SET hardcharger.exchange_bloom = false; SET hardcharger.race_delay_ms = -1; "
                      "SET hardcharger.ndv_background = false")

    def both(sql):
        admin.execute(sql="SET hardcharger.distribution = 'off'")
        local = admin.rows(sql=sql)
        admin.execute(sql="SET hardcharger.distribution = 'force'")
        return local, admin.rows(sql=sql)

    def explain(sql):
        admin.execute(sql="SET hardcharger.distribution = 'force'")
        return {r["item"]: r["value"] for r in admin.rows(sql=f"EXPLAIN DISTRIBUTED {sql}")}

    # A join of two sources by equal keys, every node taking part.
    sql = (f"SELECT a.g, count(*) AS n, sum(b.v) AS total FROM read_parquet('{files}') AS a "
           f"JOIN read_parquet('{files2}') AS b ON a.i = b.i2 WHERE b.v <> 3 GROUP BY a.g ORDER BY a.g")
    plan = explain(sql)
    assert plan["nodes"] == "node-a, node-b, node-c", plan
    local, distributed = both(sql)
    assert local == distributed and len(local) == 5, (local, distributed)
    _, document = run_query(session=admin, sql=sql)
    assert {f["node"] for f in document["distribution"]["fragments"]} == set(ports), document
    # A subquery, and a window.
    sql = (f"SELECT g, count(*) AS n FROM read_parquet('{files}') "
           f"WHERE k IN (SELECT k FROM read_parquet('{files}') WHERE i < 5) GROUP BY g ORDER BY g")
    plan = explain(sql)
    assert plan["nodes"] == "node-a, node-b, node-c", plan
    local, distributed = both(sql)
    assert local == distributed and len(local) == 5
    sql = (f"SELECT g, i, row_number() OVER (PARTITION BY g ORDER BY i DESC) AS r FROM read_parquet('{files}') AS a "
           f"WHERE i % 997 = 0 ORDER BY g, i")
    local, distributed = both(sql)
    assert local == distributed and len(local) > 100
    # A plain aggregate, shared out to three.
    plan = explain(f"SELECT g, sum(i) AS total FROM read_parquet('{files}') GROUP BY g ORDER BY g")
    assert plan["nodes"] == "node-a, node-b, node-c" and plan["files"] == "8", plan
    local, distributed = both(f"SELECT g, sum(i) AS total FROM read_parquet('{files}') GROUP BY g ORDER BY g")
    assert local == distributed
    # Nothing left behind anywhere.
    admin.execute(sql="SET hardcharger.distribution = 'auto'")
    for name, node in nodes.items():
        assert eventually(check=lambda n=node: n.running.admin().rows(sql="SELECT id FROM hardcharger_cluster_stages()") == []), name


def three_nodes_for_clients(launcher, pki, args=()):
    """Three nodes, each with a client URL: a scan's shares can be read straight from them."""
    cluster_id = str(uuid.uuid4())
    ports = {name: free_port() for name in ("node-a", "node-b", "node-c")}
    nodes = {}
    for name, port in ports.items():
        peers = [f"https://127.0.0.1:{p}" for other, p in ports.items() if other != name]
        nodes[name] = start_node(launcher, cluster_id=cluster_id, node_name=name, pki=pki, cluster_port=port, peers=peers,
                                 client_url=True, args=list(args))
    assert eventually(check=lambda: alive_names(nodes["node-a"]) == set(ports)), nodes["node-a"].members()
    assert eventually(check=lambda: all(m["client_url"] for m in nodes["node-a"].members())), nodes["node-a"].members()
    return nodes


def read_partition(location: str, session_id: str, statement_id: str, partition: int, token: str):
    """A partition read where its document says it is, with the coordinator's ids and the same token."""
    import io
    import httpx
    import pyarrow as pa
    url = f"{location}/v1/sessions/{session_id}/statements/{statement_id}/result"
    response = httpx.get(url=url, params={"partition": str(partition)}, headers={"Authorization": f"Bearer {token}"},
                         timeout=60)
    assert response.status_code == 200, (url, response.status_code, response.text)
    with pa.ipc.open_stream(io.BytesIO(response.content)) as reader:
        return reader.read_all()


def test_a_scans_shares_go_straight_to_a_client_that_asks(launcher, pki, tmp_path):
    """Pass-through (Chargewire §6.2, result_locations): a plain scan's result is the union of
    the nodes' shares, so a client that says it reads partitions where they are gets its own
    node's share as partition 0 and the other nodes' shares as partitions held on those
    nodes, under the coordinator's session and statement ids, readable with its own token.
    The rows are the one-node answer; a client that does not ask gets everything from the
    coordinator as before; the shares are let go when the client is done."""
    import httpx
    files = make_data(tmp_path, files=6, rows=20000)
    nodes = three_nodes_for_clients(launcher, pki)
    a = nodes["node-a"]
    statement = f"SELECT i, g, k FROM read_parquet('{files}') WHERE even"
    alone = a.running.admin()
    alone.execute(sql="SET hardcharger.distribution = 'off'")
    expected = sorted(r["i"] for r in alone.rows(sql=statement))
    assert len(expected) == 60000
    # The plan says the shares can pass through; what the asking node finishes cannot.
    admin = a.running.admin()
    admin.execute(sql="SET hardcharger.distribution = 'force'")
    plan = {r["item"]: r["value"] for r in admin.rows(sql=f"EXPLAIN DISTRIBUTED {statement}")}
    assert plan["eligible"] == "true" and plan["pass_through"] == "true", plan
    sorted_plan = {r["item"]: r["value"] for r in admin.rows(sql=f"EXPLAIN DISTRIBUTED {statement} ORDER BY i LIMIT 5")}
    assert sorted_plan["pass_through"] == "false: the asking node finishes the result", sorted_plan
    counted = {r["item"]: r["value"] for r in admin.rows(sql=f"EXPLAIN DISTRIBUTED SELECT g, count(*) FROM read_parquet('{files}') GROUP BY g")}
    assert counted["pass_through"] == "false: the asking node finishes the result", counted

    # A client that asks: the document names where each partition is.
    doc = admin.execute(sql=statement, headers={"Chargewire-Result-Locations": "remote"})
    partitions = doc["result"]["partitions"]
    assert len(partitions) == 3, doc
    assert partitions[0]["location"] is None
    locations = sorted(p["location"] for p in partitions[1:])
    assert locations == sorted(n.client_url for n in nodes.values() if n is not a), (locations, doc)
    assert doc.get("distribution", {}).get("plan") == "pass_through", doc
    held = {f["node"]: f for f in doc["distribution"]["fragments"]}
    assert held["node-a"]["partition"] == 0 and held["node-b"]["state"] in ("held", "running", "succeeded") and held["node-c"]["statement_id"]
    token = a.running.token()
    rows = []
    own = read_partition(location=a.running.base_url + "/chargewire", session_id=admin.id, statement_id=doc["statement_id"],
                         partition=0, token=token)
    rows += own.column("i").to_pylist()
    for p in partitions[1:]:
        share = read_partition(location=p["location"], session_id=admin.id, statement_id=doc["statement_id"],
                               partition=p["index"], token=token)
        assert share.num_rows > 0, p  # every node had files
        rows += share.column("i").to_pylist()
    assert sorted(rows) == expected
    assert eventually(check=lambda: all(f["state"] == "succeeded" for f in
        admin.status(statement_id=doc["statement_id"])["distribution"]["fragments"])), admin.status(statement_id=doc["statement_id"])
    # A partition another node holds is not read at the coordinator.
    refused = httpx.get(url=f"{a.running.base_url}/chargewire/v1/sessions/{admin.id}/statements/{doc['statement_id']}/result",
                        params={"partition": "1"}, headers={"Authorization": f"Bearer {token}"}, timeout=30)
    assert refused.status_code == 400 and "is held by" in refused.text, refused.text
    # Another user, with the same ids, finds nothing at the node that holds it.
    other = a.running.as_role(role="admin", subject="someone-else").client.token
    strange = httpx.get(url=f"{partitions[1]['location']}/v1/sessions/{admin.id}/statements/{doc['statement_id']}/result",
                        params={"partition": "1"}, headers={"Authorization": f"Bearer {other}"}, timeout=30)
    assert strange.status_code == 404, strange.text
    # Nor does the same user with a narrower token (catalog_access rules): not the identity it ran as.
    import datetime
    import jwt
    from test_cluster import SECRET_KEY
    now = datetime.datetime.now(tz=datetime.UTC)
    narrower = jwt.encode(payload={"iss": "hardcharger", "sub": a.running.username, "role": "admin", "iat": now,
                                   "exp": now + datetime.timedelta(minutes=10),
                                   "catalog_access": [{"catalog": "memory", "access": "read"}]},
                          key=SECRET_KEY, algorithm="HS256")
    limited = httpx.get(url=f"{partitions[1]['location']}/v1/sessions/{admin.id}/statements/{doc['statement_id']}/result",
                        params={"partition": "1"}, headers={"Authorization": f"Bearer {narrower}"}, timeout=30)
    assert limited.status_code == 404, limited.text

    # A client that does not ask gets the whole result from the coordinator, as before.
    plain = admin.execute(sql=statement)
    assert len(plain["result"]["partitions"]) == 1 and plain["result"]["partitions"][0]["location"] is None, plain
    assert sorted(r["i"] for r in admin.rows(sql=statement)) == expected
    # The command-line client follows the locations and shows every row.
    import subprocess
    from conftest import CLIENT_BINARY
    shown = subprocess.run(
        args=[str(CLIENT_BINARY), "--no-tls", "--host", "127.0.0.1", "--port", str(a.running.port), "--username", a.running.username,
              "--follow-locations", "-q", "--csv", "--bail", "-c", "SET hardcharger.distribution = 'force'; " + statement],
        env={**os.environ, "HARDCHARGER_PASSWORD": a.running.password}, capture_output=True, text=True, timeout=120)
    assert shown.returncode == 0, shown.stderr
    listed = sorted(int(line.split(",")[0]) for line in shown.stdout.splitlines() if line.split(",")[0].isdigit())
    assert listed == expected
    # Done with the result: the shares the nodes held go, and their ids with them.
    admin.client.http.delete(url=f"{admin.url}/statements/{doc['statement_id']}", headers=admin.headers())
    admin.client.http.delete(url=admin.url, headers=admin.headers())

    def gone():
        answer = httpx.get(url=f"{partitions[1]['location']}/v1/sessions/{admin.id}/statements/{doc['statement_id']}/result",
                           params={"partition": "1"}, headers={"Authorization": f"Bearer {token}"}, timeout=30)
        return answer.status_code == 404
    assert eventually(check=gone), "the held share outlived the client's session"


def test_pass_through_needs_every_nodes_client_url(launcher, pki, tmp_path):
    """A node without cluster_client_url can't serve its share to a client: the statement
    gathers on the asking node as usual, with the same rows, and says why in its log."""
    files = make_data(tmp_path, files=4, rows=10000)
    cluster_id = str(uuid.uuid4())
    port_a, port_b = free_port(), free_port()
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, cluster_port=port_a,
                   peers=[f"https://127.0.0.1:{port_b}"], client_url=True)
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, cluster_port=port_b,
                   peers=[f"https://127.0.0.1:{port_a}"])
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin = a.running.admin()
    admin.execute(sql="SET hardcharger.distribution = 'force'")
    statement = f"SELECT i FROM read_parquet('{files}')"
    doc = admin.execute(sql=statement, headers={"Chargewire-Result-Locations": "remote"})
    assert len(doc["result"]["partitions"]) == 1 and doc["result"]["partitions"][0]["rows"] == 40000, doc
    assert doc.get("distribution", {}).get("plan") == "staged", doc
    assert eventually(check=lambda: "pass-through declined" in a.running.log_path.read_text()), "no log line"
    assert "node-b has no cluster_client_url" in a.running.log_path.read_text()
    b.stop()


def lake_on_two_nodes(launcher, pg_store, pki, tmp_path):
    """Two nodes sharing one DuckLake (metadata in PostgreSQL, files on this machine),
    attached on both through the cluster's object log; the admin sessions of each."""
    from services import PG_DATABASE, PG_HOST, PG_PASSWORD, PG_PORT, PG_USER, require
    from conftest import home_env
    from rbac import rbac_env
    require(port=PG_PORT, what="PostgreSQL")
    cluster_id = str(uuid.uuid4())
    store_uri = pg_store.new_database()
    nodes = {}
    for name in ("node-a", "node-b"):
        home = tmp_path / f"home-{name}"
        home.mkdir()
        nodes[name] = start_node(launcher, cluster_id=cluster_id, node_name=name, pki=pki,  # small tables, placed as large ones
                                 env={**rbac_env(store_uri=store_uri), **home_env(home=home), **h.PLAN_AS_LARGE})
    a, b = nodes["node-a"], nodes["node-b"]
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    schema = f"ducklake_{uuid.uuid4().hex[:8]}"
    lake = tmp_path / "lake"
    admin_a, admin_b = a.running.admin(), b.running.admin()
    for sql in ["INSTALL ducklake", "INSTALL postgres", "LOAD ducklake", "LOAD postgres",
                f"CREATE PERSISTENT SECRET pg_secret (TYPE postgres, HOST '{PG_HOST}', PORT {PG_PORT}, DATABASE '{PG_DATABASE}', USER '{PG_USER}', PASSWORD '{PG_PASSWORD}')",
                f"CREATE PERSISTENT SECRET lake_secret (TYPE DUCKLAKE, METADATA_PATH '', DATA_PATH '{lake}/', METADATA_SCHEMA '{schema}', METADATA_PARAMETERS MAP {{'TYPE': 'postgres', 'SECRET': 'pg_secret'}})",
                "ATTACH 'ducklake:lake_secret' AS lake"]:
        admin_a.execute(sql=sql)
    assert eventually(check=lambda: admin_b.scalar(sql="SELECT count(*) FROM duckdb_databases() WHERE database_name = 'lake'") == 1, timeout=30), \
        admin_b.rows(sql="SELECT * FROM hardcharger_cluster_objects()")
    return a, b, admin_a, admin_b


@pytest.mark.services  # the DuckLake's PostgreSQL (services.py)
def test_lake_writes_use_the_callers_session_variables(launcher, pg_store, pki, tmp_path):
    _, _, client, _ = lake_on_two_nodes(launcher=launcher, pg_store=pg_store, pki=pki, tmp_path=tmp_path)
    files = make_data(tmp_path=tmp_path, files=4, rows=10)
    client.execute(sql="CREATE TABLE lake.main.kept (i BIGINT)")
    client.execute(sql="SET VARIABLE cutoff=7")
    select = f"SELECT i FROM read_parquet('{files}') WHERE i < getvariable('cutoff')"
    insert = f"INSERT INTO lake.main.kept {select}"
    create = f"CREATE TABLE lake.main.copied AS {select}"
    delete = "DELETE FROM lake.main.kept WHERE i < getvariable('cutoff')"
    client.execute(sql="SET hardcharger.distribution='force'")
    for sql in (insert, create, delete):
        assert "session variables" in client.error(sql=sql)["detail"]
    client.execute(sql="SET hardcharger.distribution='auto'")
    for sql in (insert, create):
        assert not client.execute(sql=sql).get("distribution")
    assert client.scalar(sql="SELECT count(*) FROM lake.main.copied") == 7
    assert client.scalar(sql="SELECT count(*) FROM lake.main.kept") == 7
    assert not client.execute(sql=delete).get("distribution")
    assert client.scalar(sql="SELECT count(*) FROM lake.main.kept") == 0


@pytest.mark.services  # the DuckLake's PostgreSQL (services.py)
def test_a_delete_and_an_update_of_a_lake_table_run_across_the_nodes(launcher, pg_store, pki, tmp_path):
    """Distributed DELETE and UPDATE: the WHERE (and an UPDATE's new values) are evaluated
    on every node over its share of the table's files, as `SELECT rowid [, values]` at the
    statement's snapshot; the rows come to the asking node as a stage, and it deletes or
    updates them by row id in one statement: one snapshot, DuckLake writing the delete
    files itself. The table ends up as a single node's run leaves its twin."""
    a, b, admin_a, admin_b = lake_on_two_nodes(launcher, pg_store, pki, tmp_path)
    admin_a.execute(sql="CREATE TABLE lake.main.t (i BIGINT, g INTEGER, k VARCHAR)")
    for f in range(6):  # six inserts: six files, three per node
        admin_a.execute(sql=f"INSERT INTO lake.main.t SELECT range, range % 4, 'k' || (range % 11) FROM range({f * 10000}, {(f + 1) * 10000})")
    admin_a.execute(sql="CREATE TABLE lake.main.twin AS SELECT * FROM lake.main.t")
    rows_affected = lambda doc: doc.get("result", {}).get("rows_affected", doc.get("rows_affected"))  # noqa: E731
    fingerprint = "SELECT count(*) AS n, sum(i) AS si, sum(g) AS sg, sum(length(k)) AS sk, count(*) FILTER (WHERE k LIKE '%!') AS marked FROM lake.main.{}"

    # (force refuses even a metadata query, so the snapshot counts are read under auto)
    snapshot = lambda: admin_a.scalar(sql="SELECT max(snapshot_id) FROM ducklake_snapshots('lake')")  # noqa: E731
    before = snapshot()
    admin_a.execute(sql="SET hardcharger.distribution = 'force'")
    plan = {r["item"]: r["value"] for r in admin_a.rows(sql="EXPLAIN DISTRIBUTED DELETE FROM lake.main.t WHERE i % 3 = 0")}
    assert plan["eligible"] == "true" and plan["kind"] == "DELETE" and plan["nodes"] == "node-a, node-b", plan
    assert "rowid IN (SELECT __hc_rowid FROM hardcharger_cluster_stage(" in plan["statement_sql"], plan
    assert "at (version => " in plan["fragment_sql"].lower() and "__hc_rowid" in plan["fragment_sql"], plan
    assert plan["stages"] == "1" and "the rows to delete" in plan["stage_1"], plan
    deleted = admin_a.execute(sql="DELETE FROM lake.main.t WHERE i % 3 = 0")
    assert rows_affected(deleted) == 20000, deleted
    admin_a.execute(sql="SET hardcharger.distribution = 'auto'")
    assert snapshot() == before + 1, "one snapshot"
    admin_a.execute(sql="SET hardcharger.distribution = 'force'")
    assert any(r.get("message") == "distributed DELETE" and r.get("nodes") == "2" and r.get("rows") == "20000"
               for r in a.running.log_records()), [r for r in a.running.log_records() if "distributed" in str(r.get("message"))]
    assert deleted.get("distribution", {}).get("fragments"), deleted
    assert {f["node"] for f in deleted["distribution"]["fragments"]} == {"node-a", "node-b"}, deleted["distribution"]

    # An UPDATE, with an alias, the new values computed on the nodes.
    plan = {r["item"]: r["value"] for r in admin_a.rows(sql="EXPLAIN DISTRIBUTED UPDATE lake.main.t AS tt SET k = tt.k || '!', g = tt.g + 100 WHERE tt.i % 5 = 0")}
    assert plan["eligible"] == "true" and plan["kind"] == "UPDATE", plan
    assert "__hc_set_1" in plan["rows_sql"] and "__hc_set_2" in plan["rows_sql"], plan
    assert plan["statement_sql"].startswith('UPDATE lake.main.t AS tt SET "k" = __hc_rows.__hc_set_1, "g" = __hc_rows.__hc_set_2 FROM'), plan
    updated = admin_a.execute(sql="UPDATE lake.main.t AS tt SET k = tt.k || '!', g = tt.g + 100 WHERE tt.i % 5 = 0")
    assert rows_affected(updated) == 8000, updated  # i % 5 = 0 and not i % 3 = 0, of 60000
    admin_a.execute(sql="SET hardcharger.distribution = 'auto'")
    assert snapshot() == before + 2, "one snapshot"
    assert any(r.get("message") == "distributed UPDATE" and r.get("rows") == "8000" for r in a.running.log_records())

    # The twin, changed by one node, matches, seen from either node.
    admin_a.execute(sql="SET hardcharger.distribution = 'off'")
    admin_a.execute(sql="DELETE FROM lake.main.twin WHERE i % 3 = 0")
    admin_a.execute(sql="UPDATE lake.main.twin AS tt SET k = tt.k || '!', g = tt.g + 100 WHERE tt.i % 5 = 0")
    assert admin_a.rows(sql=fingerprint.format("t")) == admin_a.rows(sql=fingerprint.format("twin"))
    assert admin_b.rows(sql=fingerprint.format("t")) == admin_a.rows(sql=fingerprint.format("twin"))
    assert admin_a.rows(sql=fingerprint.format("t"))[0]["marked"] == 8000
    assert admin_a.scalar(sql="SELECT count(*) FROM (SELECT * FROM lake.main.t EXCEPT SELECT * FROM lake.main.twin)") == 0

    # A WHERE that needs a stage first (a subquery over the lake): the stage runs, the nodes read it.
    admin_a.execute(sql="SET hardcharger.distribution = 'force'")
    staged = admin_a.execute(sql="DELETE FROM lake.main.t WHERE g IN (SELECT g FROM lake.main.t WHERE i < 2)")
    admin_a.execute(sql="SET hardcharger.distribution = 'off'")
    admin_a.execute(sql="DELETE FROM lake.main.twin WHERE g IN (SELECT g FROM lake.main.twin WHERE i < 2)")
    assert rows_affected(staged) > 0 and admin_a.rows(sql=fingerprint.format("t")) == admin_a.rows(sql=fingerprint.format("twin")), staged

    # What a distributed change won't take, under force, saying why.
    admin_a.execute(sql="CREATE TABLE local_t AS SELECT range AS i FROM range(10)")
    admin_a.execute(sql="SET hardcharger.distribution = 'force'")
    for sql, why in [("DELETE FROM lake.main.t USING lake.main.twin WHERE t.i = twin.i", "DELETE ... USING"),
                     ("UPDATE lake.main.t SET g = 1 FROM lake.main.twin WHERE t.i = twin.i", "UPDATE ... FROM"),
                     ("DELETE FROM lake.main.t WHERE i = 1 RETURNING i", "RETURNING"),
                     ("DELETE FROM lake.main.t", "no WHERE"),
                     ("UPDATE lake.main.t SET g = 1", "no WHERE"),
                     ("UPDATE lake.main.t SET g = DEFAULT WHERE i = 1", "DEFAULT"),
                     ("UPDATE lake.main.t SET (g, k) = (1, 'x') WHERE i = 1", "column = expression"),
                     ("DELETE FROM local_t WHERE i = 1", "not a DuckLake table")]:
        problem = admin_a.error(sql=sql)
        assert "can't be distributed" in problem["detail"] and why in problem["detail"], (sql, problem)
    # Under auto those run as any statement would.
    admin_a.execute(sql="SET hardcharger.distribution = 'auto'")
    assert rows_affected(admin_a.execute(sql="DELETE FROM local_t WHERE i = 1")) == 1
    assert rows_affected(admin_a.execute(sql="UPDATE lake.main.twin SET g = 0")) == admin_a.scalar(sql="SELECT count(*) FROM lake.main.twin")
    b.stop()


@pytest.mark.services  # the DuckLake's PostgreSQL (services.py)
def test_a_merge_into_a_lake_table_runs_across_the_nodes(launcher, pg_store, pki, tmp_path):
    """Distributed MERGE: the matched pairs (target row id, source row) are found across
    the nodes, each joining its share of the target's files with the source; the MERGE then
    runs on the asking node as written, over the pairs joined back by row id, with the
    source rows that matched nothing brought along (no row id) for its INSERT clause, so
    every WHEN clause keeps its meaning. One transaction, one snapshot; the twin a single
    node merges the same way ends up equal."""
    a, b, admin_a, admin_b = lake_on_two_nodes(launcher, pg_store, pki, tmp_path)
    admin_a.execute(sql="CREATE TABLE lake.main.t (i BIGINT, g INTEGER, k VARCHAR)")
    for f in range(6):
        admin_a.execute(sql=f"INSERT INTO lake.main.t SELECT range, range % 4, 'k' || (range % 11) FROM range({f * 10000}, {(f + 1) * 10000})")
    admin_a.execute(sql="CREATE TABLE lake.main.twin AS SELECT * FROM lake.main.t")
    # The source: changes to every 7th row, deletions of every 50th, and 500 new rows.
    admin_a.execute(sql="CREATE TABLE lake.main.changes AS "
                        "SELECT i, (i % 4) + 1000 AS g, 'changed' AS k, i % 50 = 0 AS gone FROM range(0, 60000) r(i) WHERE i % 7 = 0 "
                        "UNION ALL SELECT 70000 + range AS i, 1 AS g, 'new' AS k, false AS gone FROM range(500)")
    rows_affected = lambda doc: doc.get("result", {}).get("rows_affected", doc.get("rows_affected"))  # noqa: E731
    fingerprint = "SELECT count(*) AS n, sum(i) AS si, sum(g) AS sg, sum(length(k)) AS sk, count(*) FILTER (WHERE k = 'new') AS added, count(*) FILTER (WHERE k = 'changed') AS changed FROM lake.main.{}"
    # (DuckLake takes one UPDATE or DELETE action per MERGE, with INSERT and DO NOTHING
    # beside it; the deletions are a second MERGE.)
    merge = ("MERGE INTO lake.main.{} AS t USING lake.main.changes AS c ON t.i = c.i "
             "WHEN MATCHED AND c.gone THEN DO NOTHING "
             "WHEN MATCHED THEN UPDATE SET g = c.g, k = c.k || '/' || t.k "
             "WHEN NOT MATCHED THEN INSERT VALUES (c.i, c.g, c.k)")
    purge = "MERGE INTO lake.main.{} AS t USING lake.main.changes AS c ON t.i = c.i WHEN MATCHED AND c.gone THEN DELETE"
    snapshot = lambda: admin_a.scalar(sql="SELECT max(snapshot_id) FROM ducklake_snapshots('lake')")  # noqa: E731
    before = snapshot()
    admin_a.execute(sql="SET hardcharger.distribution = 'force'")
    plan = {r["item"]: r["value"] for r in admin_a.rows(sql="EXPLAIN DISTRIBUTED " + merge.format("t"))}
    assert plan["eligible"] == "true" and plan["kind"] == "MERGE", plan
    assert plan["rows_sql"] == ('SELECT t.rowid AS __hc_rowid, c."i" AS "i", c."g" AS "g", c."k" AS "k", c."gone" AS "gone" '
                                'FROM lake.main.t AS t JOIN lake.main.changes AS c ON t.i = c.i'), plan
    assert "ON t.rowid = c.__hc_rowid WHEN MATCHED AND c.gone THEN DO NOTHING" in plan["statement_sql"], plan
    assert "EXCEPT ALL" in plan["statement_sql"], plan  # the INSERT clause needs the unmatched source rows
    assert any("the matched rows" in value for item, value in plan.items() if item.startswith("stage_") and value), plan
    merged = admin_a.execute(sql=merge.format("t"))
    admin_a.execute(sql="SET hardcharger.distribution = 'auto'")
    assert snapshot() == before + 1, "one snapshot"
    assert any(r.get("message") == "distributed MERGE" and r.get("nodes") == "2" for r in a.running.log_records())
    admin_a.execute(sql="SET hardcharger.distribution = 'force'")
    purged = admin_a.execute(sql=purge.format("t"))
    admin_a.execute(sql="SET hardcharger.distribution = 'off'")
    twin = admin_a.execute(sql=merge.format("twin"))
    purged_twin = admin_a.execute(sql=purge.format("twin"))
    assert rows_affected(merged) == rows_affected(twin), (merged, twin)
    assert rows_affected(purged) == rows_affected(purged_twin) and rows_affected(purged) > 0, (purged, purged_twin)
    assert admin_a.rows(sql=fingerprint.format("t")) == admin_a.rows(sql=fingerprint.format("twin"))
    assert admin_b.rows(sql=fingerprint.format("t")) == admin_a.rows(sql=fingerprint.format("twin"))
    got = admin_a.rows(sql=fingerprint.format("t"))[0]
    gone = admin_a.scalar(sql="SELECT count(*) FROM lake.main.changes WHERE gone AND i < 60000")
    assert got["added"] == 500 and got["changed"] == 0 and gone > 0 and got["n"] == 60000 + 500 - gone, (got, gone)
    assert admin_a.scalar(sql="SELECT count(*) FROM (SELECT * FROM lake.main.t EXCEPT SELECT * FROM lake.main.twin)") == 0
    assert admin_a.scalar(sql="SELECT count(*) FROM lake.main.t WHERE k LIKE 'changed/%'") == admin_a.scalar(sql="SELECT count(*) FROM lake.main.twin WHERE k LIKE 'changed/%'")
    # A MERGE with no INSERT clause reads the source once, on the nodes; one with NOT
    # MATCHED BY SOURCE acts on the target rows in no pair.
    admin_a.execute(sql="SET hardcharger.distribution = 'force'")
    plan = {r["item"]: r["value"] for r in admin_a.rows(sql="EXPLAIN DISTRIBUTED MERGE INTO lake.main.t USING lake.main.changes ON t.i = changes.i WHEN MATCHED THEN UPDATE SET g = 0")}
    assert plan["eligible"] == "true" and "EXCEPT ALL" not in plan["statement_sql"] and "ON t.rowid = changes.__hc_rowid" in plan["statement_sql"], plan
    pruned = admin_a.execute(sql="MERGE INTO lake.main.t AS t USING (SELECT i FROM lake.main.changes WHERE k = 'new') AS keep ON t.i = keep.i "
                                 "WHEN NOT MATCHED BY SOURCE AND t.i < 100 THEN DELETE")
    admin_a.execute(sql="SET hardcharger.distribution = 'off'")
    pruned_twin = admin_a.execute(sql="MERGE INTO lake.main.twin AS t USING (SELECT i FROM lake.main.changes WHERE k = 'new') AS keep ON t.i = keep.i "
                                      "WHEN NOT MATCHED BY SOURCE AND t.i < 100 THEN DELETE")
    assert rows_affected(pruned) == rows_affected(pruned_twin) and rows_affected(pruned) > 0, (pruned, pruned_twin)
    assert admin_a.rows(sql=fingerprint.format("t")) == admin_a.rows(sql=fingerprint.format("twin"))
    # What a distributed MERGE won't take, under force, saying why.
    admin_a.execute(sql="SET hardcharger.distribution = 'force'")
    for sql, why in [("MERGE INTO lake.main.t USING lake.main.changes USING (i) WHEN MATCHED THEN DELETE", "USING (columns)"),
                     ("MERGE INTO lake.main.t AS t USING (SELECT 1 AS i) ON t.i = 1 WHEN MATCHED THEN DELETE", "needs a name"),
                     ("MERGE INTO lake.main.t AS t USING lake.main.changes AS c ON t.i = c.i WHEN MATCHED THEN DELETE RETURNING t.i", "RETURNING")]:
        problem = admin_a.error(sql=sql)
        assert "can't be distributed" in problem["detail"] and why in problem["detail"], (sql, problem)
    b.stop()


def test_clustered_key_ranges_for_correlated_exists(launcher, tmp_path):
    attach = f"ATTACH 'ducklake:{tmp_path / 'ranges.ducklake'}' AS lake"
    writer = launcher.start()
    setup = writer.admin()
    setup.execute(sql=attach)
    setup.execute(sql="CREATE TABLE lake.events (k BIGINT, partner INTEGER, late BOOLEAN, scattered BIGINT)")
    for part in range(8):
        setup.execute(sql=f"INSERT INTO lake.events (k, partner, late, scattered) "
                          f"SELECT {part * 5000} + i//4, i%4, i%4=0, i%127 FROM range(20000) t(i)")
    old = setup.scalar(sql="SELECT id FROM ducklake_current_snapshot('lake')")
    # Inline rows below/above all sampled file extrema, including duplicates and NULL.
    setup.execute(sql="INSERT INTO lake.events (k, partner, late, scattered) VALUES "
                      "(-99,0,true,0),(-99,0,true,0),(-99,2,false,0),"
                      "(9000000000,0,true,0),(9000000000,1,false,0),(NULL,0,true,0)")
    writer.stop()

    _, a, b = two_nodes(launcher=launcher, pki=None)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"})
    for peer in (a, b):
        peer.running.admin().execute(sql=attach + " (READ_ONLY)")
    client = a.running.admin()
    sql = ("SELECT count(*) AS n FROM lake.events AS f WHERE f.late AND "
           "EXISTS (SELECT * FROM lake.events AS i WHERE i.k=f.k AND i.partner<>f.partner) AND "
           "NOT EXISTS (SELECT * FROM lake.events AS j WHERE j.k=f.k AND j.partner<>f.partner AND j.late)")

    def verify(statement, ranges):
        client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1; "
                           "SET hardcharger.ndv_background=false")
        plan = {r["item"]: r["value"] for r in client.rows(sql="EXPLAIN DISTRIBUTED " + statement)}
        if ranges is not None:
            assert ("can be read in key ranges" in plan["placement"]) is ranges, plan
        result = client.rows(sql=statement)
        client.execute(sql="SET hardcharger.distribution='off'")
        assert result == client.rows(sql=statement)
        return result

    assert verify(sql, ranges=True) == [{"n": 40003}]
    # (Whether these read in key ranges is the planner's choice; the answer is one node's.)
    assert verify(sql.replace("AND EXISTS", "AND NOT EXISTS"), ranges=None) == [{"n": 1}]
    verify(sql.replace(".k=", ".scattered=").replace("=f.k", "=f.scattered"), ranges=False)
    verify(sql.replace("j.k=f.k", "j.k+1=f.k"), ranges=None)
    verify(sql.replace("lake.events AS j", f"lake.events AS j AT (VERSION => {old})"), ranges=None)
    # A user other than an administrator gets the same answer.
    limited = a.running.as_role(role="user", subject="range-reader")
    limited.execute(sql="SET hardcharger.race_delay_ms=-1")
    assert limited.rows(sql=sql) == [{"n": 40003}]


def test_clustered_key_ranges_through_a_grouped_side(launcher, tmp_path):
    """Two tables clustered on k, one grouped by k and joined to the other on it (TPC-H Q18's
    shape: orders whose lineitems' sum passes a bound): both are read in the same key ranges, and
    each node joins its range of one with the groups of its range of the other. (The grouped side
    was not seen as k's: no ranges, and every node read and grouped all of it.) The keys span more
    than 2^32, as TPC-H's order keys do at scale factor 1000: narrower ones DuckDB compresses
    for the aggregate, and such a key is not followed through the compression."""
    attach = f"ATTACH 'ducklake:{tmp_path / 'grouped.ducklake'}' AS lake"
    writer = launcher.start()
    setup = writer.admin()
    setup.execute(sql=attach)
    setup.execute(sql="CREATE TABLE lake.orders (k BIGINT, cust INTEGER); CREATE TABLE lake.items (k BIGINT, qty INTEGER)")
    for part in range(8):
        setup.execute(sql=f"INSERT INTO lake.orders (k, cust) SELECT {part}::BIGINT * 1000000000 + i, i % 97 FROM range(5000) t(i)")
        setup.execute(sql=f"INSERT INTO lake.items (k, qty) SELECT {part}::BIGINT * 1000000000 + i // 4, (i * 7) % 13 FROM range(20000) t(i)")
    setup.execute(sql="INSERT INTO lake.items (k, qty) VALUES (NULL, 50), (-5, 60), (-5, 1)")
    writer.stop()

    _, a, b = two_nodes(launcher=launcher, pki=None)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"})
    for peer in (a, b):
        peer.running.admin().execute(sql=attach + " (READ_ONLY)")
    client = a.running.admin()
    sql = ("SELECT o.cust, count(*) AS n, sum(g.total) AS total FROM lake.orders AS o "
           "JOIN (SELECT k, sum(qty) AS total FROM lake.items GROUP BY k HAVING sum(qty) > 30) AS g ON g.k = o.k "
           "GROUP BY o.cust ORDER BY o.cust")
    client.execute(sql="SET hardcharger.distribution='off'")
    expected = client.rows(sql=sql)
    assert len(expected) == 97, expected
    client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1; "
                       "SET hardcharger.ndv_background=false")
    plan = {r["item"]: r["value"] for r in client.rows(sql="EXPLAIN DISTRIBUTED " + sql)}
    assert "2 of 2 sources can be read in key ranges" in plan["placement"], plan["placement"]
    # Both tables are read by range on the nodes (neither whole on every node).
    assert plan["fragment_sql"].count(">= 4000000000") == 2, plan["fragment_sql"]
    assert client.rows(sql=sql) == expected


def test_scalar_subqueries_over_one_filtered_table_match_one_node(launcher, tmp_path):
    attach = f"ATTACH 'ducklake:{tmp_path / 'scalars.ducklake'}' AS lake"
    writer = launcher.start()
    setup = writer.admin()
    setup.execute(sql=attach)
    setup.execute(sql="CREATE TABLE lake.sales (k BIGINT, price DECIMAL(12,2)); CREATE TABLE lake.dim (id INTEGER)")
    for part in range(4):
        setup.execute(sql=f"INSERT INTO lake.sales (k, price) SELECT i%5, CASE WHEN i%7<>0 THEN {part}+i%100 END "
                          "FROM range(10000) t(i)")
    old = setup.scalar(sql="SELECT id FROM ducklake_current_snapshot('lake')")
    setup.execute(sql="INSERT INTO lake.sales (k,price) VALUES (NULL,NULL),(1,3.25); INSERT INTO lake.dim (id) VALUES (1),(1),(2)")
    writer.stop()
    _, a, b = two_nodes(launcher=launcher, pki=None)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"})
    for n in (a, b):
        n.running.admin().execute(sql=attach + " (READ_ONLY)")
    client = a.running.admin()

    def check(sql):
        client.execute(sql="SET hardcharger.distribution='off'")
        expected = client.rows(sql=sql)
        client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1")
        actual, document = run_query(session=client, sql=sql)
        assert actual.to_pylist() == expected, (sql, actual.to_pylist(), expected)
        assert document.get("distribution"), (sql, document)
        return expected

    sql = ("SELECT CASE WHEN (SELECT count(*) FROM lake.sales WHERE k=1)>0 THEN "
           "(SELECT avg(price) FROM lake.sales WHERE k=1) ELSE (SELECT avg(price) FROM lake.sales WHERE k=2) END AS a, "
           "(SELECT count(price) FROM lake.sales WHERE k IS NULL) AS null_count, "
           "(SELECT max(price) FROM lake.sales WHERE k<0) AS empty_avg")
    assert check(sql)[0]["null_count"] == 0
    derived = ("SELECT * FROM (SELECT count(*) AS matches FROM lake.sales, lake.dim WHERE k=id AND k=1) AS x, "
               "(SELECT sum(price) AS empty_sum FROM lake.sales, lake.dim WHERE k=id AND k=99) AS y")
    assert check(derived) == [{"matches": 16002, "empty_sum": None}]
    check(derived.replace("k=99", "k=99 AND random()<2"))
    check(derived.replace("sum(price) AS", "sum(DISTINCT price) AS"))
    check(derived.replace("sum(price) AS empty_sum FROM lake.sales",
                          f"sum(price) AS empty_sum FROM lake.sales AT (VERSION => {old})"))
    # A user-defined scalar sharing a built-in aggregate name can return many rows.
    client.execute(sql="SET hardcharger.distribution='off'; CREATE TEMP MACRO max(x) AS 42")
    assert client.scalar(sql="SELECT count(*) FROM (SELECT max(k) FROM range(3) t(k))") == 3
    shadowed = ("SELECT (SELECT max(price) FROM lake.sales WHERE k=1) AS a, "
                "(SELECT count(*) FROM lake.sales WHERE k=2) AS b")
    def outcome():
        try:
            return client.rows(sql=shadowed)
        except Exception as error:  # pylint: disable=broad-except
            return str(error).split('"request_id"')[0]

    expected = outcome()
    # A temporary object (the macro) is this session's alone: force refuses, saying so, and
    # auto gives the one node's outcome.
    client.execute(sql="SET hardcharger.distribution='force'")
    assert "temporary objects" in client.error(sql=shadowed)["detail"]
    client.execute(sql="SET hardcharger.distribution='auto'")
    assert outcome() == expected, expected
