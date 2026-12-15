"""Writes by store users (not administrators) through the plan-based planner.

INSERT ... SELECT, CREATE TABLE AS, CREATE OR REPLACE, UPDATE, DELETE, MERGE and COPY (SELECT) TO by a
user of the access-control store are checked as that user on the whole statement, their SELECT part
(the rows to write, or the rows to change) is planned across the nodes as that user, and every stage
runs on the nodes as that user. The result is one node's: the same table, the same refusal for a
missing grant. A write whose reading would apply a row or masking policy (or read a view with its
owner's rights) stays on one node, where the policy applies once. The ACID properties of the
administrator's distributed writes hold for the store user's: no lost update, a CTAS commits as one
snapshot.

A store user holds no right to the lake's storage: each node writes its share of an INSERT or CREATE
TABLE AS to the one file a claim the coordinator signed names (in the token of the node's session), and
the coordinator registers the files with the server's rights once each is there with the rows and
columns its node wrote. A claim that does not verify, names another node, has expired or was used
already opens no session; a claimed session writes nothing but its one file.

Three nodes share one DuckLake (metadata in the test PostgreSQL, files on this machine). Needs the
docker-compose PostgreSQL (`services`)."""

import hashlib
import hmac
import json
import pathlib
import secrets
import time

import pytest

import cluster_harness as h
from chargewire_client import ChargewireError, Client, Session
from conftest import TIMEOUT_SCALE
from rbac import SECRET_KEY, mint
from test_cluster import eventually
from test_cluster_writes_acid import COPY_SRC, CREATE_T, SRC_FILES, SRC_ROWS, Lake, open_lake, rows_affected, write_directory

pytestmark = [pytest.mark.services]


class UserLake(Lake):
    """The shared lake, with sessions of store users on the coordinator."""

    def user(self, name: str, node: int = 0):
        return self.cluster.nodes[node].running.client(token=mint(user=name)).new_session()

    def copy_in_files_as(self, session, table: str, source: str, extra: str = "") -> None:
        """lake.main.<table> as `source` written by six INSERTs (six files, two per node), as `session`."""
        self.mode(session, "off")
        session.execute(sql=f"CREATE TABLE lake.main.{table} AS SELECT *{extra} FROM lake.main.{source} LIMIT 0")
        for part in range(6):
            session.execute(sql=f"INSERT INTO lake.main.{table} SELECT *{extra} FROM lake.main.{source} WHERE i % 6 = {part}")


@pytest.fixture(scope="module")
def lake(module_launcher, pg_store, tmp_path_factory):
    tmp = tmp_path_factory.mktemp("userwrites")
    # Small tables: placed as large ones would be, so that a query and a write's source move rows between the nodes.
    cluster = open_lake(module_launcher, pg_store, tmp, extra_env=h.PLAN_AS_LARGE)
    admin = cluster.coordinator.running.admin()
    admin.execute(sql="SET hardcharger.distribution = 'off'")
    admin.execute(sql="CREATE TABLE lake.main.src (i BIGINT, g INTEGER, k VARCHAR)")
    for f in range(SRC_FILES):
        admin.execute(sql=f"INSERT INTO lake.main.src SELECT range, range % 7, 'k' || (range % 13) "
                          f"FROM range({f * SRC_ROWS}, {(f + 1) * SRC_ROWS})")
    admin.execute(sql="CREATE TABLE lake.main.dim AS SELECT range::INTEGER AS g, 'label' || range AS label FROM range(7)")
    admin.execute(sql="CREATE TABLE lake.main.changes AS SELECT i, g + 100 AS g, 'changed' AS k FROM lake.main.src WHERE i % 11 = 0 "
                      "UNION ALL SELECT 1000000 + range AS i, 1 AS g, 'new' AS k FROM range(500)")
    admin.execute(sql="CREATE TABLE lake.main.big (i BIGINT, g INTEGER, k VARCHAR)")
    for f in range(6):
        admin.execute(sql=f"INSERT INTO lake.main.big SELECT range, range % 7, 'k' || (range % 13) "
                          f"FROM range({f * 400_000}, {(f + 1) * 400_000})")
    # vault: what eve reads under a row policy and a mask (pat reads it under the mask only).
    admin.execute(sql="CREATE TABLE lake.main.vault (i BIGINT, g INTEGER, k VARCHAR)")
    for f in range(SRC_FILES):
        admin.execute(sql=f"INSERT INTO lake.main.vault SELECT range, range % 7, 'k' || (range % 13) "
                          f"FROM range({f * SRC_ROWS}, {(f + 1) * SRC_ROWS})")
    admin.execute(sql="CREATE TABLE lake.main.taken (i BIGINT, g INTEGER, k VARCHAR)")
    admin.execute(sql="INSERT INTO lake.main.taken SELECT i, g, k FROM lake.main.src WHERE i < 1000")
    out = tmp / "out"
    out.mkdir()
    for sql in ["CREATE ROLE writers", "CREATE ROLE watched", "CREATE ROLE readers", "CREATE USER pat", "CREATE USER sam", "CREATE USER eve",
                "GRANT writers TO USER pat", "GRANT writers TO USER eve", "GRANT watched TO USER eve",
                # pat and eve make and change their own tables in lake.main, and read the sources.
                "GRANT CREATE TABLE, SELECT, INSERT, UPDATE, DELETE ON SCHEMA lake.main TO writers",
                f"GRANT WRITE FILESYSTEM ON LOCATION '{out}/' TO writers",
                # sam reads src and nothing else: no right to make, change or copy out anything.
                "GRANT SELECT ON lake.main.src TO readers", "GRANT readers TO USER sam",
                "CREATE ROW POLICY watched_rows ON lake.main.vault TO watched USING (g <> 5)",
                # Not idempotent: applied twice, it would show i + 2000000.
                "CREATE MASKING POLICY shift AS (v BIGINT) RETURNS BIGINT -> v + 1000000",
                "ALTER TABLE lake.main.vault MODIFY COLUMN i SET MASKING POLICY shift"]:
        admin.execute(sql=sql)
    lake = UserLake(cluster, tmp)
    # SELECT on src can arrive before the last row and masking policies.
    # A policy change interrupts in-flight statements, even on another table.
    # Finish propagating the fixture before issuing the first distributed COPY.
    version_sql = "SELECT rbac_loaded_data_version FROM hardcharger_server_info()"
    setup_version = admin.scalar(sql=version_sql)
    for node in range(len(cluster.nodes)):
        replica = lake.session(node=node)
        lake.mode(session=replica, mode="off")
        assert eventually(check=lambda replica=replica: replica.scalar(sql=version_sql) >= setup_version,
                          timeout=60), f"setup policies at version {setup_version} never reached node {node}"
        for user in ("pat", "eve", "sam"):
            last = []

            def ready(user=user, node=node) -> bool:
                try:
                    lake.user(user, node).rows(sql="SELECT count(*) FROM lake.main.src")
                    return True
                except Exception as error:  # noqa: BLE001
                    last[:] = [str(error)[:300]]
                    return False

            assert eventually(check=ready, timeout=60), f"{user}'s grants never reached node {node}: {last}"
    yield lake
    cluster.stop()


def distributed_nodes(doc: dict) -> set:
    """Every node a fragment of the statement's distribution record ran on."""
    found = set()

    def walk(value):
        if isinstance(value, dict):
            if isinstance(value.get("node"), str) and ("state" in value or "sql" in value):
                found.add(value["node"])
            for v in value.values():
                walk(v)
        elif isinstance(value, list):
            for v in value:
                walk(v)

    walk(doc.get("distribution") or {})
    return found


def write_claim(path, node: str, user: str = "pat", expires_in: int = 300, claim_id: str | None = None,
                key: str = SECRET_KEY) -> dict:
    """A distributed write's claim on `path` for `node`, signed as a coordinator signs it (the cluster's key).
    The statement and the table's key are those `path` names (hc-<statement>-<node>.parquet in the table's
    write directory), as in a coordinator's claim."""
    spelled = str(path)  # as given: pathlib would tidy a path's spelling
    path = pathlib.Path(path)
    suffix = f"-{node}.parquet"
    statement = path.name[3:-len(suffix)] if path.name.startswith("hc-") and path.name.endswith(suffix) else "q_test"
    payload = json.dumps({"id": claim_id or secrets.token_hex(16), "path": spelled, "node": node, "statement": statement,
                          "lake": "lake", "table": path.parent.name, "expires": int(time.time()) + expires_in},
                         separators=(",", ":"))
    mac = hmac.new(key=key.encode(), msg=f"hc-write-claim\n{user}\n{payload}".encode(), digestmod=hashlib.sha256).hexdigest()
    return {"p": payload, "mac": mac}


def claimed_session(node, claim: dict, user: str = "pat"):
    """A session on `node`'s cluster port (where the nodes open them) opened with a token that carries `claim`:
    (the session, None) or (None, the refusal). The same token is refused on the client port."""
    token = mint(user=user, hardcharger_write_claim=claim, cluster_id=node.cluster_id)
    refused = node.running.client(token=token).open_session()
    assert refused.status_code == 401 and "taken on the cluster port only" in refused.text, refused.text
    client = Client(base_url=node.cluster_url, token=token)
    response = client.open_session()
    if response.status_code == 201:
        return Session(client=client, session_id=response.json()["session_id"]), None
    return None, response.text


def node_files(doc: dict) -> dict:
    """The files the statement's nodes wrote: node name -> file."""
    found = {}

    def walk(value):
        if isinstance(value, dict):
            if isinstance(value.get("node"), str) and isinstance(value.get("file"), str):
                found[value["node"]] = value["file"]
            for v in value.values():
                walk(v)
        elif isinstance(value, list):
            for v in value:
                walk(v)

    walk(doc.get("distribution") or {})
    return found


# kind: (setup statements, the write)
WRITES = {
    "ctas_scan": ([], "CREATE TABLE lake.main.{t} AS SELECT i, g, k FROM lake.main.src WHERE i % 3 = 0"),
    "ctas_join_aggregate": ([], "CREATE TABLE lake.main.{t} AS SELECT s.g, d.label, count(*) AS n, sum(s.i) AS total "
                                "FROM lake.main.src s JOIN lake.main.dim d ON s.g = d.g GROUP BY ALL"),
    "create_or_replace": ([COPY_SRC], "CREATE OR REPLACE TABLE lake.main.{t} AS SELECT i, g * 2 AS g, k FROM lake.main.src WHERE g = 1"),
    "insert_select": ([CREATE_T], "INSERT INTO lake.main.{t} SELECT i, g, k FROM lake.main.src WHERE i % 2 = 0"),
    "insert_select_join_aggregate": ([CREATE_T], "INSERT INTO lake.main.{t} SELECT s.g::BIGINT, count(*)::INTEGER, max(d.label) "
                                                 "FROM lake.main.src s JOIN lake.main.dim d ON s.g = d.g GROUP BY s.g"),
    "insert_by_name": ([CREATE_T], "INSERT INTO lake.main.{t} BY NAME SELECT k, i, g FROM lake.main.src WHERE i % 2 = 0"),
    "insert_column_list": ([CREATE_T], "INSERT INTO lake.main.{t} (k, i) SELECT k, i FROM lake.main.src WHERE i % 5 = 0"),
    "delete": ([COPY_SRC], "DELETE FROM lake.main.{t} WHERE i % 5 = 0"),
    "update": ([COPY_SRC], "UPDATE lake.main.{t} SET k = k || '!', g = g + 10 WHERE i % 7 = 0"),
    "merge": ([COPY_SRC], "MERGE INTO lake.main.{t} AS t USING lake.main.changes AS c ON t.i = c.i "
                          "WHEN MATCHED THEN UPDATE SET g = c.g, k = c.k || '/' || t.k "
                          "WHEN NOT MATCHED THEN INSERT VALUES (c.i, c.g, c.k)"),
}


def setup_as(lake, session, setup, t):
    lake.mode(session, "off")
    for sql in setup:
        if sql == COPY_SRC:
            lake.copy_in_files_as(session, t, "src")
        else:
            session.execute(sql=sql.format(t=t))


@pytest.mark.parametrize("kind", WRITES)
def test_a_store_users_write_runs_distributed_and_equals_one_node(lake, kind):
    """A store user's write under force: planned across the nodes (its stages on at least two),
    and the table it leaves equals the one the same user's write leaves on one node."""
    setup, write = WRITES[kind]
    pat = lake.user("pat")
    cluster_t, one_t = lake.name(kind + "_c"), lake.name(kind + "_o")
    for t in (cluster_t, one_t):
        setup_as(lake, pat, setup, t)
    lake.mode(pat, "off")
    one = pat.execute(sql=write.format(t=one_t))
    lake.mode(pat, "force")
    doc = pat.execute(sql=write.format(t=cluster_t))
    assert doc.get("distribution"), doc
    assert len(distributed_nodes(doc)) >= 2, doc["distribution"]
    assert rows_affected(doc) == rows_affected(one), (doc, one)
    cluster_fp, one_fp = lake.fingerprint(cluster_t), lake.fingerprint(one_t)
    assert cluster_fp == one_fp, (cluster_fp, one_fp)
    assert cluster_fp["rows"] > 0
    if kind in ("ctas_scan", "create_or_replace", "insert_select", "insert_by_name", "insert_column_list"):
        # The rows were written by the nodes, each its own file, now the table's (a final
        # aggregate's rows exist only on the coordinator, which writes them).
        files = node_files(doc)
        assert len(files) >= 2, doc["distribution"]
        admin = lake.session()
        lake.mode(admin, "off")
        table_files = {r["data_file"] for r in admin.rows(sql=f"SELECT data_file FROM ducklake_list_files('lake', '{cluster_t}')")}
        assert set(files.values()) <= table_files, (files, table_files)
    # The stages ran on the other nodes as pat, never as the administrator.
    validated = [r.get("user") for node in lake.cluster.nodes[1:] for r in node.running.log_records()
                 if r.get("message") == "Bearer Token was validated successfully"]
    assert "pat" in validated


def test_a_store_users_copy_runs_distributed_and_equals_one_node(lake):
    pat = lake.user("pat")
    query = "SELECT s.g, d.label, count(*) AS n, sum(s.i) AS total FROM lake.main.src s JOIN lake.main.dim d ON s.g = d.g GROUP BY ALL ORDER BY total DESC"
    paths = {mode: lake.tmp / "out" / f"copy-{mode}-{lake.name('p')}.parquet" for mode in ("off", "force")}
    docs = {}
    for mode, path in paths.items():
        lake.mode(pat, mode)
        docs[mode] = pat.execute(sql=f"COPY ({query}) TO '{path}' (FORMAT parquet)")
    assert docs["force"].get("distribution"), docs["force"]
    admin = lake.session()
    lake.mode(admin, "off")
    sums = [h.checksums(h.run(admin, f"SELECT * FROM read_parquet('{p}')")[0]) for p in paths.values()]
    assert sums[0] == sums[1] and sums[0]["rows"] == 7, sums


# What sam may not do, each with the refusal one node gives it.
REFUSED = [
    "INSERT INTO lake.main.taken SELECT i, g, k FROM lake.main.src WHERE i % 2 = 0",
    "INSERT INTO lake.main.taken BY NAME SELECT k, i, g FROM lake.main.src",
    "CREATE TABLE lake.main.sams AS SELECT i, g, k FROM lake.main.src WHERE i % 3 = 0",
    "CREATE OR REPLACE TABLE lake.main.taken AS SELECT i, g, k FROM lake.main.src",
    "UPDATE lake.main.taken SET g = g + 1 WHERE i % 7 = 0",
    "DELETE FROM lake.main.taken WHERE i % 5 = 0",
    "MERGE INTO lake.main.taken AS t USING lake.main.src AS c ON t.i = c.i WHEN MATCHED THEN UPDATE SET g = c.g",
    "INSERT INTO lake.main.taken SELECT s.i, d.g, s.k FROM lake.main.dim AS d JOIN lake.main.src AS s ON s.g = d.g",  # reads what sam may not
]


@pytest.mark.test_hooks
def test_a_store_users_query_and_write_move_rows_between_the_nodes_and_equal_one_node(lake):
    """Property: a store user's statement whose plan sends rows between the nodes (the join's small side and the
    groups hashed) runs as that user and equals the administrator's on one node, a query and a CREATE TABLE AS
    alike; the exchange's reader is open to the user's stage sessions only."""
    h.assert_test_hooks()
    query = ("SELECT s.g, d.label, count(*) AS n, CAST(sum(s.i) AS BIGINT) AS total "
             "FROM lake.main.src s JOIN lake.main.dim d ON s.g = d.g GROUP BY ALL")
    admin = lake.cluster.coordinator.running.admin()
    admin.execute(sql="SET hardcharger.distribution = 'off'")
    expected = sorted(tuple(r.values()) for r in admin.rows(sql=query))
    pat = lake.user("pat")
    pat.execute(sql="SET hardcharger.distribution = 'force'")
    assert "hardcharger_exchange_scan(" in json.dumps(h.explain(pat, query)), "the plan sends no rows between the nodes"
    assert sorted(tuple(r.values()) for r in pat.rows(sql=query)) == expected and len(expected) == 7
    t = "xq_" + secrets.token_hex(3)
    pat.execute(sql=f"CREATE TABLE lake.main.{t} AS {query}")
    assert sorted(tuple(r.values()) for r in admin.rows(sql=f"SELECT * FROM lake.main.{t}")) == expected
    # Outside a stage session the reader refuses the user.
    with pytest.raises(ChargewireError, match="internal to the cluster's exchange"):
        lake.user("pat").rows(sql="SELECT * FROM hardcharger_exchange_scan('xp-0123456789abcdef', 1)")


def test_a_store_user_without_a_grant_gets_the_one_node_refusal(lake):
    sam = lake.user("sam")
    copy = f"COPY (SELECT i, g FROM lake.main.src WHERE i % 3 = 0) TO '{lake.tmp / 'out' / 'sams.parquet'}' (FORMAT parquet)"
    before = lake.fingerprint("taken")
    for sql in [*REFUSED, copy]:
        lake.mode(sam, "off")
        alone = sam.error(sql=sql)
        assert alone.get("code") == "permission_denied", (sql, alone)
        for mode in ("force", "auto", "cluster"):
            lake.mode(sam, mode)
            distributed = sam.error(sql=sql)
            same = ("code", "detail", "sqlstate", "status")
            assert {k: distributed.get(k) for k in same} == {k: alone.get(k) for k in same}, (mode, sql, distributed, alone)
    assert lake.fingerprint("taken") == before


def test_a_policy_holders_write_stays_on_one_node_and_applies_the_policy_once(lake):
    """eve reads vault under a row policy and a mask: her writes from it run on one node (under
    force: refused with a reason that names nothing), and the rows they write carry the mask once
    and the row policy's filter, as one node's do."""
    eve = lake.user("eve")
    writes = {
        "insert": ([CREATE_T], "INSERT INTO lake.main.{t} SELECT i, g, k FROM lake.main.vault WHERE i % 3 = 0"),
        "ctas": ([], "CREATE TABLE lake.main.{t} AS SELECT i, g, k FROM lake.main.vault WHERE i % 3 = 0"),
        "update_from_vault": ([COPY_SRC], "UPDATE lake.main.{t} SET g = (SELECT max(v.i) FROM lake.main.vault v WHERE v.g = 1) "
                                          "WHERE i % 7 = 0"),
    }
    for kind, (setup, write) in writes.items():
        auto_t, one_t, force_t = lake.name(kind + "_a"), lake.name(kind + "_o"), lake.name(kind + "_f")
        for t in (auto_t, one_t, force_t):
            setup_as(lake, eve, setup, t)
        lake.mode(eve, "off")
        eve.execute(sql=write.format(t=one_t))
        lake.mode(eve, "auto")
        doc = eve.execute(sql=write.format(t=auto_t))
        assert not doc.get("distribution"), (kind, doc.get("distribution"))
        assert lake.fingerprint(auto_t) == lake.fingerprint(one_t), kind
        lake.mode(eve, "force")
        problem = eve.error(sql=write.format(t=force_t))
        assert "row or masking policies apply" in problem["detail"], (kind, problem)
        for hidden in ("watched_rows", "shift", "1000000", "g <> 5", "vault"):
            assert hidden not in problem["detail"], (kind, hidden, problem)
        if kind != "update_from_vault":
            admin = lake.session()
            lake.mode(admin, "off")
            lo, hi, fives = admin.rows(sql=f"SELECT min(i) AS lo, max(i) AS hi, count(*) FILTER (WHERE g = 5) AS fives "
                                           f"FROM lake.main.{auto_t}")[0].values()
            assert 1_000_000 <= lo and hi < 2_000_000, (kind, lo, hi)  # masked once, not twice
            assert fives == 0, kind  # the row policy's filter
    # The same user's write from a table no policy governs is distributed.
    t = lake.name("eve_plain")
    lake.mode(eve, "force")
    doc = eve.execute(sql=f"CREATE TABLE lake.main.{t} AS SELECT i, g, k FROM lake.main.src WHERE i % 3 = 0")
    assert doc.get("distribution"), doc


def test_a_policy_holders_write_to_a_table_with_policies_gets_the_one_node_refusal(lake):
    eve = lake.user("eve")
    for sql in ["DELETE FROM lake.main.vault WHERE i % 5 = 0", "UPDATE lake.main.vault SET g = 0 WHERE i % 5 = 0",
                "INSERT INTO lake.main.vault SELECT i, g, k FROM lake.main.src WHERE i % 5 = 0"]:
        lake.mode(eve, "off")
        alone = eve.error(sql=sql)
        for mode in ("force", "auto"):
            lake.mode(eve, mode)
            distributed = eve.error(sql=sql)
            same = ("code", "detail", "sqlstate", "status")
            assert {k: distributed.get(k) for k in same} == {k: alone.get(k) for k in same}, (mode, sql, distributed, alone)


# ---------------------------------------------------------------- ACID, as a store user

def test_a_store_users_ctas_commits_as_one_snapshot(lake):
    pat = lake.user("pat")
    for replace in (False, True):
        t = lake.name("snap")
        if replace:
            lake.copy_in_files_as(pat, t, "src")
        before = lake.snapshot()
        lake.mode(pat, "force")
        doc = pat.execute(sql=f"CREATE {'OR REPLACE ' if replace else ''}TABLE lake.main.{t} AS SELECT i, g, k FROM lake.main.src WHERE g = 3")
        assert doc.get("distribution"), doc
        after = lake.snapshot()
        admin = lake.session()
        lake.mode(admin, "off")
        final = admin.scalar(sql=f"SELECT count(*) FROM lake.main.{t}")
        old = SRC_FILES * SRC_ROWS if replace else None
        seen = {}
        for version in range(before + 1, after + 1):
            try:
                seen[version] = admin.scalar(sql=f"SELECT count(*) FROM lake.main.{t} AT (VERSION => {version})")
            except ChargewireError:
                seen[version] = None
        assert all(n in (old, final) for n in seen.values()), (replace, before, after, seen)


def test_no_lost_update_by_a_store_users_distributed_update(lake):
    """pat's UPDATE finds 100 rows slowly across the nodes while the administrator adds 100 to the
    same rows and commits: both succeed only if every row ends at 101; else one fails with a
    conflict and the rows show the other's change."""
    pat, other = lake.user("pat"), lake.session()
    t = lake.name("lost")
    lake.copy_in_files_as(pat, t, "big", extra=", 0::BIGINT AS v")
    lake.mode(pat, "force")
    marker = "2006"
    response = pat.submit(sql=f"UPDATE lake.main.{t} SET v = v + 1 WHERE (i < 100) = (length(repeat(k, {marker})) > 0)",
                          headers={"Prefer": "respond-async"})
    assert response.status_code in (200, 201, 202), response.text
    statement = response.json()["statement_id"]

    def on_workers() -> bool:
        for node in lake.cluster.nodes[1:]:
            s = node.running.admin()
            if s.scalar(sql="SELECT count(*) FROM hardcharger_active_connections() WHERE state = 'running' AND contains(statement, ?)",
                        parameters=[marker]):
                return True
        return False

    eventually(check=lambda: on_workers() or pat.status(statement_id=statement)["state"] != "running", timeout=30)
    if pat.status(statement_id=statement)["state"] != "running":
        pytest.fail(f"the distributed UPDATE ended before the other writer ran: {pat.status(statement_id=statement)}")
    lake.mode(other, "off")
    try:
        outcome_other = rows_affected(other.execute(sql=f"UPDATE lake.main.{t} SET v = v + 100 WHERE i < 100"))
    except ChargewireError as e:
        outcome_other = f"error: {e}"[:300]
    still_running = pat.status(statement_id=statement)["state"] not in ("succeeded", "failed", "cancelled")
    final = pat.wait_done(statement_id=statement, timeout=120 * TIMEOUT_SCALE)
    assert still_running, "the other writer finished after the distributed UPDATE: rerun"
    values = other.rows(sql=f"SELECT v, count(*) AS n FROM lake.main.{t} WHERE i < 100 GROUP BY v ORDER BY v")
    outcomes = {"other": outcome_other, "distributed": final["state"] if final["state"] == "succeeded" else str(final.get("error"))[:300]}
    if outcomes["distributed"] == "succeeded" and not str(outcome_other).startswith("error"):
        assert values == [{"v": 101, "n": 100}], (outcomes, values)
    else:
        assert "onflict" in str(outcomes), outcomes
        assert values in ([{"v": 1, "n": 100}], [{"v": 100, "n": 100}]), (outcomes, values)


@pytest.mark.parametrize("name", ["../../../placed-by-name", "a/../../../../placed-by-name", "..\\..\\placed-by-name", "."])
def test_the_nodes_files_are_placed_under_the_lakes_data_path_whatever_the_table_is_called(lake, name):
    """A store user's distributed CREATE TABLE AS and INSERT into a table whose name holds path
    separators and dots: every node's file is under the lake's data path, in the directory the server
    names for the table, and nothing is made where the name would point."""
    pat = lake.user("pat")
    lake.mode(pat, "force")
    quoted = '"' + name.replace('"', '""') + '"'
    lake_dir = (lake.tmp / "lake").resolve()
    before = {p for p in lake.tmp.rglob("*") if not p.resolve().is_relative_to(lake_dir)}
    docs = [pat.execute(sql=f"CREATE TABLE lake.main.{quoted} AS SELECT i, g, k FROM lake.main.src WHERE i % 3 = 0"),
            pat.execute(sql=f"INSERT INTO lake.main.{quoted} SELECT i, g, k FROM lake.main.src WHERE i % 3 = 1")]
    try:
        for doc in docs:
            files = node_files(doc)
            assert len(files) >= 2, doc.get("distribution")
            for file in files.values():
                assert pathlib.Path(file).resolve().is_relative_to(lake_dir), (name, file)
                assert pathlib.Path(file).parent == write_directory(lake.tmp, name), (name, file)
        after = {p for p in lake.tmp.rglob("*") if not p.resolve().is_relative_to(lake_dir)}
        assert after == before, sorted(str(p) for p in after - before)
        admin = lake.session()
        lake.mode(admin, "off")
        table_files = [r["data_file"] for r in admin.rows(sql=f"SELECT data_file FROM ducklake_list_files('lake', {lake_literal(name)})")]
        assert table_files and all(pathlib.Path(f).resolve().is_relative_to(lake_dir) for f in table_files), table_files
        assert admin.scalar(sql=f"SELECT count(*) FROM lake.main.{quoted}") == \
            admin.scalar(sql="SELECT count(*) FROM lake.main.src WHERE i % 3 IN (0, 1)")
    finally:
        lake.mode(pat, "off")
        pat.execute(sql=f"DROP TABLE IF EXISTS lake.main.{quoted}")


def lake_literal(text: str) -> str:
    return "'" + text.replace("'", "''") + "'"


# ---------------------------------------------------------------- write claims

def claim_target(lake, stem: str) -> tuple[str, pathlib.Path]:
    """A table of pat's, with no rows yet, and its directory in the lake."""
    pat = lake.user("pat")
    lake.mode(pat, "off")
    t = lake.name(stem)
    pat.execute(sql=f"CREATE TABLE lake.main.{t} AS SELECT i, g, k FROM lake.main.src LIMIT 0")
    directory = write_directory(lake.tmp, t)
    directory.mkdir(parents=True, exist_ok=True)
    return t, directory


def test_a_claimed_session_writes_its_one_file_and_nothing_else(lake):
    """A node's session opened with a write claim writes the one Parquet file the claim names, as the
    claim's user (what it reads is checked as theirs). Any other file in the lake, the claimed one in
    another form, and registering files are refused as they are to the user without a claim."""
    t, directory = claim_target(lake, "claimed")
    claimed = directory / f"hc-q_{secrets.token_hex(8)}-node-b.parquet"
    session, refusal = claimed_session(lake.cluster.nodes[1], write_claim(path=claimed, node="node-b"))
    assert session is not None, refusal
    session.execute(sql="SET hardcharger.distribution = 'off'")
    session.execute(sql=f"COPY (SELECT i, g, k FROM lake.main.src WHERE i < 100) TO '{claimed}' (FORMAT parquet)")
    assert claimed.exists()
    admin = lake.session()
    lake.mode(admin, "off")
    assert admin.scalar(sql=f"SELECT count(*) FROM read_parquet('{claimed}')") == 100
    other = directory / f"hc-q_{secrets.token_hex(8)}-node-b.parquet"
    elsewhere = lake.tmp / f"hc-q_{secrets.token_hex(8)}-node-b.parquet"
    refused = {
        "another file in the table": f"COPY (SELECT 1 AS i) TO '{other}' (FORMAT parquet)",
        "a file outside the lake": f"COPY (SELECT 1 AS i) TO '{elsewhere}' (FORMAT parquet)",
        "the claimed path as CSV": f"COPY (SELECT 1 AS i) TO '{claimed}' (FORMAT csv)",
        "the claimed path as a directory": f"COPY (SELECT i, g FROM lake.main.src) TO '{claimed}' (FORMAT parquet, PARTITION_BY (g))",
        "the claimed path split by size": f"COPY (SELECT i FROM lake.main.src) TO '{claimed}' (FORMAT parquet, FILE_SIZE_BYTES 1000)",
        "registering a file": f"CALL ducklake_add_data_files('lake', '{t}', ['{claimed}'], schema => 'main')",
        "reading what pat may not": f"COPY (SELECT content FROM read_text('{lake.tmp / 'out'}/../secret.txt')) TO '{claimed}' (FORMAT parquet)",
    }
    for what, sql in refused.items():
        error = session.error(sql=sql)
        assert error.get("code") == "permission_denied", (what, error)
    assert not other.exists() and not elsewhere.exists()
    assert admin.scalar(sql=f"SELECT count(*) FROM read_parquet('{claimed}')") == 100  # the refused COPYs wrote nothing
    assert admin.scalar(sql=f"SELECT count(*) FROM lake.main.{t}") == 0  # and nothing was registered
    # Without the claim, the same user can't write the claimed file.
    pat = lake.cluster.nodes[1].running.client(token=mint(user="pat")).new_session()
    pat.execute(sql="SET hardcharger.distribution = 'off'")
    error = pat.error(sql=f"COPY (SELECT 1 AS i) TO '{claimed}' (FORMAT parquet)")
    assert error.get("code") == "permission_denied" and "DuckLake" in error.get("detail", ""), error


def test_a_write_claim_that_does_not_hold_opens_no_session(lake):
    """A claim a coordinator did not sign (forged), changed after signing (another path), shown by
    another user, on another node, after it expired, naming a file no distributed write makes, or
    shown a second time opens no session; a fresh signed claim does."""
    _, directory = claim_target(lake, "unclaimed")
    node = lake.cluster.nodes[1]

    def path():
        return directory / f"hc-q_{secrets.token_hex(8)}-node-b.parquet"

    good = write_claim(path=path(), node="node-b")
    altered = dict(good, p=good["p"].replace("hc-q_", "hc-q_0"))
    cases = {
        "forged": ({"p": write_claim(path=path(), node="node-b")["p"], "mac": "00" * 32}, "pat", "its claim does not verify"),
        "altered": (altered, "pat", "its claim does not verify"),
        "another user's": (write_claim(path=path(), node="node-b", user="pat"), "sam", "its claim does not verify"),
        "another key's": (write_claim(path=path(), node="node-b", key="not-the-cluster-key-0123456789abcdef"), "pat",
                          "its claim does not verify"),
        "another node's": (write_claim(path=path(), node="node-c"), "pat", "its claim is for node node-c"),
        "expired": (write_claim(path=path(), node="node-b", expires_in=-1), "pat", "its claim has expired"),
        "not a write's file": (write_claim(path=directory / "data.parquet", node="node-b"), "pat",
                               "its claim names no distributed write's file"),
        # Signed, but for a file anywhere else than the one the node makes of the claim's statement and table.
        "outside the lake": (write_claim(path=lake.tmp / directory.name / f"hc-q_{secrets.token_hex(8)}-node-b.parquet", node="node-b"),
                             "pat", "its claim names no distributed write's file"),
        "up from the lake": (write_claim(path=directory / ".." / ".." / ".." / directory.name / f"hc-q_{secrets.token_hex(8)}-node-b.parquet",
                                         node="node-b"), "pat", "its claim names no distributed write's file"),
        "another spelling": (write_claim(path=str(directory) + "//" + f"hc-q_{secrets.token_hex(8)}-node-b.parquet", node="node-b"),
                             "pat", "its claim names no distributed write's file"),
        "another node's name in the file": (write_claim(path=directory / f"hc-q_{secrets.token_hex(8)}-node-c.parquet", node="node-b"),
                                            "pat", "its claim names no distributed write's file"),
    }
    for what, (claim, user, reason) in cases.items():
        session, refusal = claimed_session(node, claim, user=user)
        assert session is None, what
        assert f"this distributed write session is refused: {reason}" in refusal, (what, refusal)
    # Replayed: the claim opens one session; shown again (a later statement, another session), none.
    session, refusal = claimed_session(node, good)
    assert session is not None, refusal
    session.close()
    again, refusal = claimed_session(node, good)
    assert again is None
    assert "this distributed write session is refused: its claim was used already" in refusal, refusal
    assert not list(directory.glob("hc-q_*.parquet"))
