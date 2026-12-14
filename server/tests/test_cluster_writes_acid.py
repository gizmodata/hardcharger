"""The planner's correctness harness, write side: every distributed write kind compared with
one node, and the ACID properties of design §10 (docs/design/plan-based-distributed-planner.md),
each test naming the property it checks.

Three nodes share one DuckLake (metadata in the test PostgreSQL, files on this machine),
attached on every node through the cluster's object log. The module shares one cluster;
every test works on its own tables. Needs the docker-compose PostgreSQL (`services`).

Run:  .venv/bin/python -m pytest -n 4 test_cluster_writes_acid.py

A test that exposes a gap is a strict xfail naming the gap, so it fails (XPASS) once the gap
is closed, and the mark must then go.
"""

import hashlib
import pathlib
import time
import uuid

import psycopg
import pytest
from psycopg import sql as pg_sql

import cluster_harness as h
from chargewire_client import ChargewireError
from conftest import TIMEOUT_SCALE, home_env
from services import pg_conninfo
from test_cluster import eventually

pytestmark = [pytest.mark.services]

SRC_FILES, SRC_ROWS = 6, 50_000
BIG_FILES, BIG_ROWS = 6, 1_000_000


def rows_affected(doc):
    return doc.get("result", {}).get("rows_affected", doc.get("rows_affected"))


class Lake:
    def __init__(self, cluster, tmp):
        self.cluster = cluster
        self.tmp = tmp
        self.admin = cluster.coordinator.running.admin()

    def session(self, node: int = 0):
        return self.cluster.nodes[node].running.admin()

    def mode(self, session, mode: str):
        session.execute(sql=f"SET hardcharger.distribution = '{mode}'")

    def snapshot(self) -> int:
        s = self.session()
        self.mode(s, "off")
        return s.scalar(sql="SELECT max(snapshot_id) FROM ducklake_snapshots('lake')")

    def fingerprint(self, table: str) -> dict:
        s = self.session()
        self.mode(s, "off")
        if not s.scalar(sql=f"SELECT count(*) FROM duckdb_tables() WHERE database_name = 'lake' AND table_name = '{table}'"):
            return {"exists": False}
        table_rows, _, _ = h.run(s, f"SELECT * FROM lake.main.{table}")
        sums = h.checksums(table_rows)
        return {"exists": True, "rows": sums["rows"], "sha256": sums["sha256"]}  # a table has no order

    def copy_in_files(self, table: str, source: str, extra: str = "") -> None:
        """lake.main.<table> as `source` written by six INSERTs (six files, two per node)."""
        s = self.session()
        self.mode(s, "off")
        s.execute(sql=f"CREATE TABLE lake.main.{table} AS SELECT *{extra} FROM lake.main.{source} LIMIT 0")
        for part in range(6):
            s.execute(sql=f"INSERT INTO lake.main.{table} SELECT *{extra} FROM lake.main.{source} WHERE i % 6 = {part}")

    def files(self, table: str) -> list:
        directory = write_directory(self.tmp, table)
        return sorted(p.name for p in directory.glob("*.parquet")) if directory.exists() else []

    def setup(self, sql: str, t: str) -> None:
        if sql == COPY_SRC:
            self.copy_in_files(t, "src")
        else:
            s = self.session()
            self.mode(s, "off")
            s.execute(sql=sql.format(t=t))

    def name(self, stem: str) -> str:
        return f"{stem}_{uuid.uuid4().hex[:6]}"


def write_directory(tmp, table: str, schema: str = "main") -> pathlib.Path:
    """Where the nodes of a distributed write into `schema`.`table` of the lake in `tmp`/lake put their
    files: a directory named from a hash of the names, never from the names themselves."""
    key = hashlib.sha256(f"{schema}\n{table}".encode()).hexdigest()[:32]
    return tmp / "lake" / "hardcharger-writes" / key


def open_lake(launcher, pg_store, tmp, extra_env=None, count=3, metadata_schema=None, store_uri=None, memory="1GiB"):
    """`count` nodes (three by default) sharing a new DuckLake `lake` (metadata in the test
    PostgreSQL, files in `tmp`/lake), attached on every node (with `extra_env` in each node's
    environment); returns the cluster."""
    from rbac import rbac_env
    from services import PG_DATABASE, PG_HOST, PG_PASSWORD, PG_PORT, PG_USER, require
    require(port=PG_PORT, what="PostgreSQL")
    store_uri = store_uri or pg_store.new_database()

    def env_for(name):
        home = tmp / f"home-{name}"
        home.mkdir()
        return {**rbac_env(store_uri=store_uri), **home_env(home=home), **(extra_env or {})}

    cluster = h.start_cluster(launcher=launcher, count=count, threads=2, memory=memory, env_for=env_for)
    admin = cluster.coordinator.running.admin()
    schema = metadata_schema or f"ducklake_{uuid.uuid4().hex[:8]}"
    for sql in ["INSTALL ducklake", "INSTALL postgres", "LOAD ducklake", "LOAD postgres",
                f"CREATE PERSISTENT SECRET pg_secret (TYPE postgres, HOST '{PG_HOST}', PORT {PG_PORT}, DATABASE '{PG_DATABASE}', USER '{PG_USER}', PASSWORD '{PG_PASSWORD}')",
                f"CREATE PERSISTENT SECRET lake_secret (TYPE DUCKLAKE, METADATA_PATH '', DATA_PATH '{tmp / 'lake'}/', METADATA_SCHEMA '{schema}', METADATA_PARAMETERS MAP {{'TYPE': 'postgres', 'SECRET': 'pg_secret'}})",
                "ATTACH 'ducklake:lake_secret' AS lake"]:
        admin.execute(sql=sql)
    for node in cluster.nodes[1:]:
        s = node.running.admin()
        assert eventually(check=lambda: s.scalar(sql="SELECT count(*) FROM duckdb_databases() WHERE database_name = 'lake'") == 1,
                          timeout=60), s.rows(sql="SELECT * FROM hardcharger_cluster_objects()")
    return cluster


@pytest.fixture(scope="module")
def lake_metadata_schema():
    return f"ducklake_{uuid.uuid4().hex[:8]}"


@pytest.fixture(scope="module")
def lake(module_launcher, pg_store, tmp_path_factory, lake_metadata_schema):
    tmp = tmp_path_factory.mktemp("acid")
    # 300,000 rows: placed as many more would be, so that a write's source can move rows between the nodes.
    cluster = open_lake(launcher=module_launcher, pg_store=pg_store, tmp=tmp, extra_env=h.PLAN_AS_LARGE,
                        metadata_schema=lake_metadata_schema)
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
    for f in range(BIG_FILES):
        admin.execute(sql=f"INSERT INTO lake.main.big SELECT range, range % 7, 'k' || (range % 13) "
                          f"FROM range({f * BIG_ROWS}, {(f + 1) * BIG_ROWS})")
    yield Lake(cluster, tmp)
    cluster.stop()


# ---------------------------------------------------------------- write kinds vs one node

CREATE_T = "CREATE TABLE lake.main.{t} (i BIGINT, g INTEGER, k VARCHAR)"
COPY_SRC = "copy src in six files"  # Lake.copy_in_files: a one-node CTAS would make one file, split to one node
# kind: (setup statements, the write, checked to be split over the nodes under force?)
WRITES = {
    "ctas_scan": ([], "CREATE TABLE lake.main.{t} AS SELECT i, g, k FROM lake.main.src WHERE i % 3 = 0", True),
    "ctas_join_aggregate": ([], "CREATE TABLE lake.main.{t} AS SELECT s.g, d.label, count(*) AS n, sum(s.i) AS total "
                                "FROM lake.main.src s JOIN lake.main.dim d ON s.g = d.g GROUP BY ALL", False),
    "create_or_replace": ([COPY_SRC], "CREATE OR REPLACE TABLE lake.main.{t} AS SELECT i, g * 2 AS g, k FROM lake.main.src WHERE g = 1", True),
    "insert_select": ([CREATE_T], "INSERT INTO lake.main.{t} SELECT i, g, k FROM lake.main.src WHERE i % 2 = 0", True),
    "insert_select_join_aggregate": ([CREATE_T], "INSERT INTO lake.main.{t} SELECT s.g::BIGINT, count(*)::INTEGER, max(d.label) "
                                                 "FROM lake.main.src s JOIN lake.main.dim d ON s.g = d.g GROUP BY s.g", False),
    "insert_by_name": ([CREATE_T], "INSERT INTO lake.main.{t} BY NAME SELECT k, i, g FROM lake.main.src WHERE i % 2 = 0", False),
    "delete": ([COPY_SRC], "DELETE FROM lake.main.{t} WHERE i % 5 = 0", True),
    "update": ([COPY_SRC], "UPDATE lake.main.{t} SET k = k || '!', g = g + 10 WHERE i % 7 = 0", True),
    "merge_from_distributed_source": ([COPY_SRC], "MERGE INTO lake.main.{t} AS t USING lake.main.changes AS c ON t.i = c.i "
                                                  "WHEN MATCHED THEN UPDATE SET g = c.g, k = c.k || '/' || t.k "
                                                  "WHEN NOT MATCHED THEN INSERT VALUES (c.i, c.g, c.k)", True),
}


@pytest.mark.parametrize("kind", WRITES)
def test_write_equals_one_node(lake, kind):
    """Property: correctness of each write kind (the result table equals one node's).
    The write runs under force where the test checks it is split over the nodes, else under auto
    (test_write_runs_distributed_under_force checks the others distribute)."""
    setup, write, split = WRITES[kind]
    s = lake.session()
    cluster_t, one_t = lake.name(kind + "_c"), lake.name(kind + "_o")
    lake.mode(s, "off")
    for t in (cluster_t, one_t):
        for sql in setup:
            lake.setup(sql, t)
    s.execute(sql=write.format(t=one_t))
    lake.mode(s, "force" if split else "auto")
    doc = s.execute(sql=write.format(t=cluster_t))
    if split:
        assert doc.get("distribution"), doc
        nodes = {f.get("node") for f in doc["distribution"].get("fragments", [])}
        assert len(nodes) >= 2, doc["distribution"]  # really split across the nodes
    cluster_fp, one_fp = lake.fingerprint(cluster_t), lake.fingerprint(one_t)
    assert cluster_fp == one_fp, (cluster_fp, one_fp)
    assert cluster_fp["rows"] > 0


@pytest.mark.parametrize("kind", [k for k, v in WRITES.items() if not v[2]])
def test_write_runs_distributed_under_force(lake, kind):
    """Property: the write's SELECT is distributed (design §9: no write stops distributing,
    and these start)."""
    setup, write, _ = WRITES[kind]
    s = lake.session()
    t = lake.name(kind + "_f")
    lake.mode(s, "off")
    for sql in setup:
        lake.setup(sql, t)
    lake.mode(s, "force")
    doc = s.execute(sql=write.format(t=t))
    assert doc.get("distribution"), doc


@pytest.mark.test_hooks
@pytest.mark.parametrize("kind", ["ctas", "insert"])
def test_a_writes_source_moves_rows_between_the_nodes_and_equals_one_node(lake, kind):
    """Property: correctness of a write whose source sends rows between the nodes (the small side of the join and
    the groups are hashed to the nodes), each node writing the rows its stage reads from the exchange."""
    h.assert_test_hooks()
    select = ("SELECT s.g, d.label, count(*) AS n, CAST(sum(s.i) AS BIGINT) AS total "
              "FROM lake.main.src s JOIN lake.main.dim d ON s.g = d.g GROUP BY ALL")
    s = lake.session()
    cluster_t, one_t = lake.name(kind + "_xc"), lake.name(kind + "_xo")
    lake.mode(s, "off")
    if kind == "ctas":
        write = lambda t: f"CREATE TABLE lake.main.{t} AS {select}"  # noqa: E731
    else:
        write = lambda t: f"INSERT INTO lake.main.{t} {select}"  # noqa: E731
        for t in (cluster_t, one_t):
            s.execute(sql=f"CREATE TABLE lake.main.{t} (g INTEGER, label VARCHAR, n BIGINT, total BIGINT)")
    s.execute(sql=write(one_t))
    lake.mode(s, "force")
    placement = h.explain(s, select)["placement"]
    assert "-> hash" in placement, placement
    doc = s.execute(sql=write(cluster_t))
    distribution = doc.get("distribution") or {}
    # Stages that feed an exchange ran before the nodes wrote (their statements carry the feed's alias).
    feeds = [e for e in distribution.get("internal_sql") or [] if e.get("kind") == "stage" and "__hc_feed_" in e.get("sql", "")]
    assert feeds, distribution.get("internal_sql")
    # Each node wrote the rows it read from the exchange.
    written = [name for name in lake.files(cluster_t) if name.startswith("hc-")]
    assert sorted(name.rsplit("-", 1)[1] for name in written) == ["a.parquet", "b.parquet", "c.parquet"], written
    cluster_fp, one_fp = lake.fingerprint(cluster_t), lake.fingerprint(one_t)
    assert cluster_fp == one_fp and cluster_fp["rows"] == 7, (cluster_fp, one_fp)


@pytest.mark.parametrize("ordered", [False, True], ids=["unordered", "order_by"])
def test_copy_select_to_equals_one_node(lake, ordered):
    """Property: correctness of COPY (SELECT ...) TO (the file holds one node's rows; in one
    node's order when the SELECT has an ORDER BY, in any order when it has none)."""
    s = lake.session()
    query = ("SELECT s.g, d.label, count(*) AS n, sum(s.i) AS total FROM lake.main.src s "
             "JOIN lake.main.dim d ON s.g = d.g GROUP BY ALL" + (" ORDER BY total DESC" if ordered else ""))
    paths = {mode: lake.tmp / f"copy-{mode}-{uuid.uuid4().hex[:6]}.parquet" for mode in ("off", "auto", "force")}
    for mode, path in paths.items():
        lake.mode(s, mode)
        s.execute(sql=f"COPY ({query}) TO '{path}' (FORMAT parquet)")
    lake.mode(s, "off")
    sums = [h.checksums(h.run(s, f"SELECT * FROM read_parquet('{p}')")[0]) for p in paths.values()]
    if not ordered:  # no ORDER BY: the file's row order is not the statement's to keep
        sums = [{k: v for k, v in one.items() if k != "ordered_sha256"} for one in sums]
    assert sums[0] == sums[1] == sums[2] and sums[0]["rows"] == 7, sums
    types = [s.rows(sql=f"SELECT name, type FROM parquet_schema('{p}')") for p in paths.values()]
    assert types[0] == types[1] == types[2], types  # the same column types as one node writes


def test_copy_select_to_runs_distributed_under_force(lake):
    """Property: COPY (SELECT ...) TO gets a distributed source."""
    s = lake.session()
    lake.mode(s, "force")
    doc = s.execute(sql=f"COPY (SELECT i, g FROM lake.main.src WHERE i % 3 = 0) TO '{lake.tmp / 'forced.parquet'}' (FORMAT parquet)")
    assert doc.get("distribution"), doc


# ---------------------------------------------------------------- atomicity

# A failure in one worker only: node-c raises, as any node's fragment could; one node (node-a)
# never does, so the same statement succeeds with distribution off.
INJECT = "if(hardcharger_cluster_node() = 'node-c', error('injected worker failure'), {})"


@pytest.mark.parametrize("replace", [False, True], ids=["ctas", "create_or_replace"])
def test_worker_failure_mid_ctas_leaves_target_unchanged(lake, replace):
    """Property: atomicity. One worker (node-c) fails while the nodes write a CTAS; the
    target is as before (absent, or the old table for OR REPLACE), no snapshot is added and
    no written file is left in the table's directory."""
    s = lake.session()
    t = lake.name("fail_ctas")
    if replace:
        lake.setup(COPY_SRC, t)
    before, snapshot, files = lake.fingerprint(t), lake.snapshot(), lake.files(t)
    lake.mode(s, "force")
    problem = s.error(sql=f"CREATE {'OR REPLACE ' if replace else ''}TABLE lake.main.{t} AS "
                          f"SELECT {INJECT.format('i')} AS i, g, k FROM lake.main.src")
    assert "injected worker failure" in str(problem), problem  # the injection fired, on a worker
    assert lake.fingerprint(t) == before
    assert lake.snapshot() == snapshot
    assert lake.files(t) == files


@pytest.mark.test_hooks
def test_worker_failure_mid_merge_leaves_target_unchanged(lake):
    """Property: atomicity. One worker fails while the nodes find a MERGE's matched rows;
    the target is unchanged and no snapshot is added."""
    h.assert_test_hooks()
    s = lake.session()
    t = lake.name("fail_merge")
    lake.setup(COPY_SRC, t)
    before, snapshot = lake.fingerprint(t), lake.snapshot()
    lake.mode(s, "force")
    # In the ON clause: evaluated where the target's share is joined, on every node.
    merge = (f"MERGE INTO lake.main.{t} AS t USING lake.main.changes AS c "
             f"ON t.i = c.i AND {INJECT.format('true')} WHEN MATCHED THEN UPDATE SET g = c.g WHEN NOT MATCHED THEN INSERT VALUES (c.i, c.g, c.k)")
    plan = h.explain(s, merge)
    try:
        problem = s.error(sql=merge)
    except ChargewireError as e:
        raise AssertionError(f"the injected failure did not fire: {e}; plan {plan}") from None
    assert "injected worker failure" in str(problem), problem
    assert lake.fingerprint(t) == before
    assert lake.snapshot() == snapshot


def slow(column: str = "k") -> str:
    """A predicate that is always true and costs a few seconds over `big` on three nodes."""
    return f"length(repeat({column}, 2000)) > 0"


def running_on_workers(lake, marker: str) -> bool:
    for node in lake.cluster.nodes[1:]:
        s = node.running.admin()
        if s.scalar(sql="SELECT count(*) FROM hardcharger_active_connections() WHERE state = 'running' "
                        "AND contains(statement, ?)", parameters=[marker]):
            return True
    return False


def submit(session, sql):
    response = session.submit(sql=sql, headers={"Prefer": "respond-async"})
    assert response.status_code in (200, 201, 202), response.text
    return response.json()["statement_id"]


def test_client_cancel_mid_write_leaves_nothing_visible(lake):
    """Property: atomicity under cancel. A client cancels a distributed INSERT ... SELECT while
    the nodes write; the target keeps its rows and no snapshot is added."""
    s = lake.session()
    t = lake.name("cancel_insert")
    lake.mode(s, "off")
    s.execute(sql=CREATE_T.format(t=t))
    before, snapshot = lake.fingerprint(t), lake.snapshot()
    lake.mode(s, "force")
    marker = "2001"
    statement = submit(s, f"INSERT INTO lake.main.{t} SELECT i, g, k FROM lake.main.big WHERE length(repeat(k, {marker})) > 0")
    assert eventually(check=lambda: running_on_workers(lake, marker), timeout=30), "the write never reached the workers"
    response = s.http.post(url=f"{s.url}/statements/{statement}/cancel", headers=s.headers())
    assert response.status_code == 202, response.text
    final = s.wait_done(statement_id=statement, timeout=60 * TIMEOUT_SCALE)
    assert final["state"] == "cancelled", final
    assert eventually(check=lambda: not running_on_workers(lake, marker), timeout=30), "workers kept writing"
    assert lake.fingerprint(t) == before
    assert lake.snapshot() == snapshot


def test_coordinator_death_mid_write_leaves_nothing_visible(launcher, pg_store, tmp_path):
    """Property: atomicity under the coordinator's death. The coordinator is killed while the
    nodes write a distributed INSERT: the table, seen from a surviving node, keeps its rows,
    no snapshot is added, and every file the nodes wrote is unregistered, listed by DuckLake's
    own cleanup (ducklake_delete_orphaned_files), which removes it. Its own cluster: the
    coordinator does not come back."""
    cluster = open_lake(launcher, pg_store, tmp_path)
    survivor = Lake(cluster, tmp_path)
    s = survivor.session()
    survivor.mode(s, "off")
    s.execute(sql="CREATE TABLE lake.main.big (i BIGINT, g INTEGER, k VARCHAR)")
    for f in range(BIG_FILES):
        s.execute(sql=f"INSERT INTO lake.main.big SELECT range, range % 7, 'k' || (range % 13) "
                      f"FROM range({f * BIG_ROWS // 2}, {(f + 1) * BIG_ROWS // 2})")
    s.execute(sql="CREATE TABLE lake.main.target (i BIGINT, g INTEGER, k VARCHAR)")
    s.execute(sql="INSERT INTO lake.main.target VALUES (1, 1, 'kept')")
    other = survivor.session(1)
    survivor.mode(other, "off")
    before = other.rows(sql="SELECT * FROM lake.main.target")
    snapshot = other.scalar(sql="SELECT max(snapshot_id) FROM ducklake_snapshots('lake')")
    files = survivor.files("target")
    survivor.mode(s, "force")
    marker = "2005"
    submit(s, f"INSERT INTO lake.main.target SELECT i, g, k FROM lake.main.big WHERE length(repeat(k, {marker})) > 0")
    assert eventually(check=lambda: running_on_workers(survivor, marker), timeout=30), "the write never reached the workers"
    cluster.coordinator.running.process.kill()
    cluster.coordinator.running.process.wait(timeout=30)
    assert eventually(check=lambda: not running_on_workers(survivor, marker), timeout=120), "the nodes kept writing"
    assert other.rows(sql="SELECT * FROM lake.main.target") == before
    assert other.scalar(sql="SELECT max(snapshot_id) FROM ducklake_snapshots('lake')") == snapshot
    left = set(survivor.files("target")) - set(files)
    orphans = {pathlib.Path(r["path"]).name
               for r in other.rows(sql="CALL ducklake_delete_orphaned_files('lake', dry_run => true, cleanup_all => true)")}
    assert left <= orphans, (left, orphans)
    other.execute(sql="CALL ducklake_delete_orphaned_files('lake', cleanup_all => true)")
    assert survivor.files("target") == files
    assert other.rows(sql="SELECT * FROM lake.main.target") == before


def test_client_cancel_mid_write_leaves_no_files(lake):
    """Property: atomicity, storage side. After a cancelled distributed INSERT no written
    hc-*.parquet file is left in the table's directory (design §10, orphan files)."""
    s = lake.session()
    t = lake.name("cancel_files")
    lake.mode(s, "off")
    s.execute(sql=CREATE_T.format(t=t))
    files = lake.files(t)
    lake.mode(s, "force")
    marker = "2002"
    statement = submit(s, f"INSERT INTO lake.main.{t} SELECT i, g, k FROM lake.main.big WHERE length(repeat(k, {marker})) > 0")
    assert eventually(check=lambda: running_on_workers(lake, marker), timeout=30)
    s.http.post(url=f"{s.url}/statements/{statement}/cancel", headers=s.headers())
    s.wait_done(statement_id=statement, timeout=60 * TIMEOUT_SCALE)
    assert eventually(check=lambda: not running_on_workers(lake, marker), timeout=30)
    time.sleep(1)
    assert lake.files(t) == files


@pytest.mark.parametrize("replace", [False, True], ids=["ctas", "create_or_replace"])
def test_ctas_commits_as_one_snapshot(lake, replace):
    """Property: atomicity of CTAS (gap 2, demonstrated 2026-12-07 on 1870896c7: the empty table
    and the file registration committed as two snapshots). Every snapshot a distributed CTAS
    adds shows the table either as before or complete: never created but empty, and for OR
    REPLACE never the old table replaced by an empty one."""
    s = lake.session()
    t = lake.name("ctas_snap")
    if replace:
        lake.setup(COPY_SRC, t)
    before = lake.snapshot()
    lake.mode(s, "force")
    doc = s.execute(sql=f"CREATE {'OR REPLACE ' if replace else ''}TABLE lake.main.{t} AS SELECT i, g, k FROM lake.main.src WHERE g = 3")
    assert doc.get("distribution"), doc
    after = lake.snapshot()
    lake.mode(s, "off")
    final = s.scalar(sql=f"SELECT count(*) FROM lake.main.{t}")
    old = SRC_FILES * SRC_ROWS if replace else None
    seen = {}
    for version in range(before + 1, after + 1):
        try:
            seen[version] = s.scalar(sql=f"SELECT count(*) FROM lake.main.{t} AT (VERSION => {version})")
        except ChargewireError:
            seen[version] = None  # not there yet
    assert all(n in (old, final) for n in seen.values()), \
        f"snapshots {before + 1}..{after}: rows {seen}; only {old} (before) or {final} (after) may be seen"


# ---------------------------------------------------------------- isolation

def test_concurrent_writer_during_distributed_read_keeps_snapshot(lake):
    """Property: isolation (snapshot reads). A writer commits into the table while a
    distributed read of it runs; the read answers as of its start."""
    s, writer = lake.session(), lake.session()
    t = lake.name("snap_read")
    lake.copy_in_files(t, "big")
    lake.mode(s, "off")
    query = f"SELECT g, count(*) AS n, sum(i) AS total FROM lake.main.{t} WHERE length(repeat(k, 2003)) > 0 GROUP BY g ORDER BY g"
    expected = s.rows(sql=query)
    lake.mode(s, "force")
    statement = submit(s, query)
    assert eventually(check=lambda: running_on_workers(lake, "2003"), timeout=30)
    lake.mode(writer, "off")
    writer.execute(sql=f"INSERT INTO lake.main.{t} SELECT range, range % 7, 'late' FROM range(1000)")
    assert s.status(statement_id=statement)["state"] not in ("succeeded", "failed", "cancelled"), "read ended too soon"
    final = s.wait_done(statement_id=statement, timeout=120 * TIMEOUT_SCALE)
    assert final["state"] == "succeeded", final
    actual = h.read_table(content=s.result(statement_id=statement).content).to_pylist()
    assert actual == expected


def test_read_your_own_writes_in_an_explicit_transaction(lake):
    """Property: isolation (read-your-own-writes). Inside BEGIN ... a read sees the
    transaction's own uncommitted insert (wherever it runs); after ROLLBACK it is gone."""
    s = lake.session()
    t = lake.name("ryow")
    lake.setup(COPY_SRC, t)
    lake.mode(s, "auto")
    s.execute(sql="BEGIN")
    s.execute(sql=f"INSERT INTO lake.main.{t} SELECT range, 0, 'mine' FROM range(123)")
    assert s.scalar(sql=f"SELECT count(*) FROM lake.main.{t} WHERE k = 'mine'") == 123
    assert s.scalar(sql=f"SELECT count(*) FROM lake.main.{t}") == SRC_FILES * SRC_ROWS + 123
    s.execute(sql="ROLLBACK")
    assert s.scalar(sql=f"SELECT count(*) FROM lake.main.{t} WHERE k = 'mine'") == 0


def test_repeatable_read_across_statements_in_a_transaction(lake):
    """Property: isolation (repeatable read). Two reads in one transaction give the same
    answer though another session commits rows in between."""
    s, writer = lake.session(), lake.session()
    t = lake.name("rr")
    lake.setup(COPY_SRC, t)
    lake.mode(s, "auto")
    s.execute(sql="BEGIN")
    first = s.rows(sql=f"SELECT g, count(*) AS n FROM lake.main.{t} GROUP BY g ORDER BY g")
    lake.mode(writer, "off")
    writer.execute(sql=f"INSERT INTO lake.main.{t} SELECT range, range % 7, 'other' FROM range(500)")
    second = s.rows(sql=f"SELECT g, count(*) AS n FROM lake.main.{t} GROUP BY g ORDER BY g")
    s.execute(sql="COMMIT")
    assert first == second


class WindowMissed(RuntimeError):
    """The concurrent writer did not commit inside the distributed write's row finding."""


LOST_UPDATE = "UPDATE lake.main.{t} SET v = v + 1 WHERE (i < 100) = (length(repeat(k, {marker})) > 0)"


def _lost_update_round(lake, *, write: str = LOST_UPDATE, setup=None):
    """A distributed write of 100 rows whose row finding is slow (by default UPDATE v = v + 1);
    while the workers find the rows, a second writer adds 100 to the same rows and commits
    on one node. Returns (outcomes, final values)."""
    s, other = lake.session(), lake.session()
    t = lake.name("lost")
    lake.copy_in_files(t, "big", extra=", 0::BIGINT AS v")
    if setup:
        lake.mode(s, "off")
        s.execute(sql=setup.format(t=t))
    lake.mode(s, "force")
    marker = "2004"
    statement = submit(s, write.format(t=t, marker=marker))
    # A missed window raises WindowMissed, not AssertionError: the test could not check the
    # property, which is not the property failing.
    eventually(check=lambda: running_on_workers(lake, marker) or s.status(statement_id=statement)["state"] != "running",
               timeout=30)
    if s.status(statement_id=statement)["state"] != "running":
        raise WindowMissed(f"the distributed UPDATE ended before the other writer ran: {s.status(statement_id=statement)}")
    outcomes = {}
    try:
        lake.mode(session=other, mode="off")
        outcomes["other"] = rows_affected(doc=other.execute(sql=f"UPDATE lake.main.{t} SET v = v + 100 WHERE i < 100"))
    except ChargewireError as e:
        outcomes["other"] = f"error: {e}"
    still_running = s.status(statement_id=statement)["state"] not in ("succeeded", "failed", "cancelled")
    final = s.wait_done(statement_id=statement, timeout=120 * TIMEOUT_SCALE)
    outcomes["distributed"] = "succeeded" if final["state"] == "succeeded" else f"{final['state']}: {final.get('error')}"
    lake.mode(s, "off")
    values = s.rows(sql=f"SELECT v, count(*) AS n FROM lake.main.{t} WHERE i < 100 GROUP BY v ORDER BY v")
    if not still_running:
        raise WindowMissed(f"the other writer finished after the distributed UPDATE: {outcomes}")
    return outcomes, values


# Gap 1, demonstrated 2026-12-07 on 1870896c7 (lost update): rows were found at snapshot S and
# the row-id write committed later with no check that S was still current; both writers
# succeeded and the rows ended at 1, not 101. The write now commits in the transaction its rows
# were found in (pinned to S), so DuckLake's conflict check covers the other writer.
def test_no_lost_update_against_a_concurrent_one_node_writer(lake):
    """Property: isolation (no lost update). Both writers succeed only if every row ends at
    101; otherwise one of them fails with a conflict and the rows show the other's change."""
    outcomes, values = _lost_update_round(lake=lake)
    both = outcomes["distributed"] == "succeeded" and not str(outcomes["other"]).startswith("error")
    if both:
        assert values == [{"v": 101, "n": 100}], (outcomes, values)
    else:
        assert "onflict" in str(outcomes), outcomes
        assert values in ([{"v": 1, "n": 100}], [{"v": 100, "n": 100}]), (outcomes, values)


def test_two_concurrent_distributed_updates_conflict_or_serialize(lake, lake_metadata_schema):
    """Both distributed transactions pin a snapshot before either can publish an update."""
    table = lake.name(stem="lost")
    lake.copy_in_files(table=table, source="big", extra=", 0::BIGINT AS v")
    first, second = lake.session(node=0), lake.session(node=1)
    sessions = {1: first, 100: second}
    statements = {}
    snapshot = "ducklake_snapshot"
    second_server = lake.cluster.nodes[1].running
    try:
        for client in sessions.values():
            lake.mode(session=client, mode="force")
        # SHARE permits both transactions to read the snapshot. PostgreSQL releases the
        # lock when this connection's transaction ends, including on an assertion failure.
        with psycopg.connect(conninfo=pg_conninfo()) as gate:
            gate.execute(query=pg_sql.SQL(obj="LOCK TABLE {snapshot} IN SHARE MODE").format(
                snapshot=pg_sql.Identifier(lake_metadata_schema, snapshot)))

            def snapshot_locks():
                rows = gate.execute(query="SELECT pid, mode, granted FROM pg_locks "
                                          "WHERE relation = %s::regclass AND database = "
                                          "(SELECT oid FROM pg_database WHERE datname = current_database())",
                                    params=(f"{lake_metadata_schema}.{snapshot}",)).fetchall()
                readers = {pid for pid, mode, granted in rows if granted and mode == "AccessShareLock"}
                writers = {pid for pid, mode, granted in rows if not granted and mode == "RowExclusiveLock"}
                return readers, writers

            statements[1] = submit(session=first, sql=LOST_UPDATE.format(t=table, marker=2004))
            assert eventually(check=lambda: bool(snapshot_locks()[1]), timeout=120), first.status(statement_id=statements[1])
            first_readers, first_writers = snapshot_locks()
            assert len(first_writers) == 1 and first_writers <= first_readers

            # Only the second writer uses this node as coordinator during the gate.
            start = len(second_server.log_records())
            statements[100] = submit(session=second, sql=f"UPDATE lake.main.{table} SET v = v + 100 WHERE i < 100")

            def both_pinned():
                readers, writers = snapshot_locks()
                if not (readers - first_readers):
                    return False
                # With room for both, the other backend also reaches commit. Otherwise it
                # pins its snapshot, then waits for the first writer's admission grant.
                return len(writers) == 2 or any(record.get("message") == "distributed statement waiting for worker capacity"
                                                for record in second_server.log_records()[start:])

            assert eventually(check=both_pinned, timeout=120), {
                value: client.status(statement_id=statements[value]) for value, client in sessions.items()}
        documents = {value: sessions[value].wait_done(statement_id=statement, timeout=120 * TIMEOUT_SCALE)
                     for value, statement in statements.items()}
        committed = []
        for value, document in documents.items():
            fragments = document.get("distribution", {}).get("fragments", [])
            assert len({part["node"] for part in fragments if part.get("node")}) >= 2, document
            if document["state"] == "succeeded":
                committed.append(value)
            else:
                assert document["state"] == "failed", documents
                assert "conflict" in document["error"]["detail"].lower(), documents
        assert committed, documents
        reader = sessions[1]
        lake.mode(session=reader, mode="off")
        values = reader.rows(sql=f"SELECT v, count(*) AS n FROM lake.main.{table} WHERE i < 100 GROUP BY v ORDER BY v")
        assert values == [{"v": sum(committed), "n": 100}], (documents, values)
    finally:
        for client in sessions.values():
            client.close()


def test_no_lost_update_by_a_distributed_delete(lake):
    """Property: isolation (no lost update), DELETE. The DELETE finds rows with v = 0 while
    another writer sets them to 100 and commits. Both succeed only as UPDATE-then-DELETE
    would: the DELETE then matches nothing and the rows stay at 100. Otherwise one fails with
    a conflict and the rows are either gone or at 100."""
    outcomes, values = _lost_update_round(
        lake=lake,
        write="DELETE FROM lake.main.{t} WHERE v = 0 AND (i < 100) = (length(repeat(k, {marker})) > 0)")
    both = outcomes["distributed"] == "succeeded" and not str(outcomes["other"]).startswith("error")
    if both:
        assert values == [{"v": 100, "n": 100}], (outcomes, values)
    else:
        assert "onflict" in str(outcomes), outcomes
        assert values in ([], [{"v": 100, "n": 100}]), (outcomes, values)


def test_no_lost_update_by_a_distributed_merge(lake):
    """Property: isolation (no lost update), MERGE. A MERGE sets v = 1 on the rows it matches
    with v = 0 while another writer adds 100 to them and commits. Both succeed only as some
    order of the two would leave them: 100 (the MERGE after, matching nothing) or 101 (the
    MERGE first); otherwise one fails with a conflict and the rows show the other's change.
    (Rows found at the old snapshot and set to 1 afterwards are the lost update.)"""
    outcomes, values = _lost_update_round(
        lake=lake,
        setup="CREATE TABLE lake.main.{t}_keys AS SELECT range AS i FROM range(100)",
        # (t.i * 2: no join filter from the 100 keys reaches the scan, which reads every row slowly)
        write="MERGE INTO lake.main.{t} AS t USING lake.main.{t}_keys AS c "
              "ON t.i * 2 = c.i * 2 AND t.v = 0 AND length(repeat(t.k, {marker})) > 0 WHEN MATCHED THEN UPDATE SET v = 1")
    both = outcomes["distributed"] == "succeeded" and not str(outcomes["other"]).startswith("error")
    if both:
        assert values in ([{"v": 100, "n": 100}], [{"v": 101, "n": 100}]), (outcomes, values)
    else:
        assert "onflict" in str(outcomes), outcomes
        assert values in ([{"v": 1, "n": 100}], [{"v": 100, "n": 100}]), (outcomes, values)


# ---------------------------------------------------------------- consistency

def test_not_null_violation_on_a_distributed_insert_fails_like_one_node(lake):
    """Property: consistency. An INSERT ... SELECT that puts a NULL into a NOT NULL column
    fails on the cluster as on one node, and the table keeps its rows."""
    s = lake.session()
    t = lake.name("notnull")
    lake.mode(s, "off")
    s.execute(sql=f"CREATE TABLE lake.main.{t} (i BIGINT NOT NULL, g INTEGER, k VARCHAR)")
    write = f"INSERT INTO lake.main.{t} SELECT CASE WHEN i % 1000 = 0 THEN NULL ELSE i END, g, k FROM lake.main.src"
    one_node = s.error(sql=write)
    assert "NOT NULL" in str(one_node), one_node
    before = lake.fingerprint(t)
    lake.mode(s, "force")
    try:
        doc = s.execute(sql=write)
        cluster = {"succeeded": rows_affected(doc), "distribution": bool(doc.get("distribution"))}
    except ChargewireError as e:
        cluster = {"error": str(e)}
    after = lake.fingerprint(t)
    lake.mode(s, "off")
    nulls = s.scalar(sql=f"SELECT count(*) FROM lake.main.{t} WHERE i IS NULL")
    assert "error" in cluster and "NOT NULL" in cluster["error"], (cluster, nulls)
    assert after == before


def test_a_write_whose_rows_call_a_volatile_function_runs_on_one_node(lake):
    """Property: consistency. A CREATE TABLE AS or INSERT whose rows call uuid(), and an UPDATE whose rows
    call random(), are written by one node, as one node writes them. Under force they are refused, naming
    the function, and write nothing. (nextval() can't be called in a write to a lake: its sequence is
    another database, and a transaction writes to one.)"""
    s = lake.session()
    rows = s.scalar(sql="SELECT count(*) FROM lake.main.src")
    t = lake.name("volatile")
    writes = [(f"CREATE TABLE lake.main.{t} AS SELECT uuid() AS id, i, g FROM lake.main.src", "uuid"),
              (f"INSERT INTO lake.main.{t} SELECT uuid(), i, g FROM lake.main.src WHERE i % 2 = 0", "uuid"),
              (f"UPDATE lake.main.{t} SET g = g + 100 WHERE random() < 2", "random")]
    for write, function in writes:
        lake.mode(s, "force")
        before = lake.fingerprint(t)
        error = s.error(sql=write)
        assert f"calls a volatile function ({function})" in error["detail"], (write, error)
        assert lake.fingerprint(t) == before, write
        lake.mode(s, "auto")
        doc = s.execute(sql=write)
        assert not doc.get("distribution"), (write, doc.get("distribution"))
    lake.mode(s, "off")
    expected = rows + rows // 2 + rows % 2
    assert s.rows(sql=f"SELECT count(*) AS n, count(DISTINCT id) AS d, min(g) AS g FROM lake.main.{t}") == \
        [{"n": expected, "d": expected, "g": 100}]


# ---------------------------------------------------------------- names

MIXED_CASE_WRITES = {
    "insert": ("CREATE TABLE {q} (i BIGINT, g INTEGER, k VARCHAR)", "INSERT INTO {n} SELECT i, g, k FROM lake.main.src WHERE i % 2 = 0"),
    "ctas": (None, "CREATE TABLE {n} AS SELECT i, g, k FROM lake.main.src WHERE i % 3 = 0"),
    "delete": (COPY_SRC, "DELETE FROM {n} WHERE i % 5 = 0"),
    "update": (COPY_SRC, "UPDATE {n} SET k = k || '!' WHERE i % 7 = 0"),
}


@pytest.mark.parametrize("quoted", [False, True], ids=["unquoted", "quoted"])
@pytest.mark.parametrize("kind", MIXED_CASE_WRITES)
def test_a_write_into_a_mixed_case_name_distributes_and_equals_one_node(lake, kind, quoted):
    """Property: correctness of a write whose target's schema and table names have capitals (the catalog keeps
    them as created, and DuckDB matches names without regard to case): it is split over the nodes under force,
    and the table equals one node's."""
    setup, write = MIXED_CASE_WRITES[kind]
    s = lake.session()
    lake.mode(s, "off")
    schema = "Mixed_" + uuid.uuid4().hex[:6]
    s.execute(sql=f'CREATE SCHEMA lake."{schema}"')
    tables = {"cluster": "TabC_" + uuid.uuid4().hex[:6], "one": "TabO_" + uuid.uuid4().hex[:6]}
    quoted_name = {w: f'lake."{schema}"."{t}"' for w, t in tables.items()}
    # As the statement names it: capitals as created, or (unquoted) as DuckDB folds them.
    named = {w: quoted_name[w] if quoted else f"lake.{schema}.{t}" for w, t in tables.items()}
    for which in tables:
        if setup == COPY_SRC:
            s.execute(sql=f"CREATE TABLE {quoted_name[which]} AS SELECT * FROM lake.main.src LIMIT 0")
            for part in range(6):
                s.execute(sql=f"INSERT INTO {quoted_name[which]} SELECT * FROM lake.main.src WHERE i % 6 = {part}")
        elif setup:
            s.execute(sql=setup.format(q=quoted_name[which]))
    s.execute(sql=write.format(n=named["one"]))
    lake.mode(s, "force")
    doc = s.execute(sql=write.format(n=named["cluster"]))
    assert doc.get("distribution"), doc
    nodes = {f.get("node") for f in doc["distribution"].get("fragments", [])}
    assert len(nodes) >= 2, doc["distribution"]
    lake.mode(s, "off")
    # The table keeps its capitals (DuckDB keeps a name's case as written, quoted or not).
    assert s.scalar(sql=f"SELECT table_name FROM duckdb_tables() WHERE database_name = 'lake' AND schema_name = '{schema}' "
                        f"AND lower(table_name) = lower('{tables['cluster']}')") == tables["cluster"]
    fingerprints = {}
    for which in tables:
        table_rows, _, _ = h.run(s, f"SELECT * FROM {quoted_name[which]}")
        sums = h.checksums(table_rows)
        fingerprints[which] = {"rows": sums["rows"], "sha256": sums["sha256"]}  # a table has no order
    assert fingerprints["cluster"] == fingerprints["one"] and fingerprints["one"]["rows"] > 0, fingerprints


@pytest.mark.parametrize("reference", ['lake.main."{t}"', "lake.main.{T}"], ids=["quoted", "other_case"])
def test_a_create_or_replace_reading_its_own_table_is_kept_on_one_node_however_named(lake, reference):
    """Property: a CREATE OR REPLACE whose SELECT reads the table being replaced is not split over the nodes, by
    whatever spelling of the name the SELECT reads it (the planner keeps such a statement on one node)."""
    s = lake.session()
    t = lake.name("selfref")
    lake.mode(s, "off")
    s.execute(sql=f"CREATE TABLE lake.main.{t} AS SELECT * FROM lake.main.src")
    lake.mode(s, "force")
    source = reference.format(t=t, T=t.upper())
    error = s.error(sql=f"CREATE OR REPLACE TABLE lake.main.{t} AS SELECT i, g, k FROM {source} WHERE i % 2 = 0")
    assert "can't be distributed" in str(error) and f"names {t}" in str(error), error


# ---------------------------------------------------------------- the choice under auto

@pytest.mark.parametrize("kind", ["ctas", "insert"])
def test_auto_distributes_a_large_write_and_keeps_a_tiny_one_on_one_node(lake, kind):
    """Property: under auto a write is placed by cost as a write, its rows written where they end (not gathered as
    a query's result would be): a large one is split over the nodes, each writing its own rows, and a tiny one runs
    on one node. EXPLAIN DISTRIBUTED shows the write's plan and that choice. Both tables equal one node's."""
    s = lake.session()
    lake.mode(s, "off")
    tiny = lake.name("tiny_src")
    s.execute(sql=f"CREATE TABLE lake.main.{tiny} (i BIGINT, g INTEGER, k VARCHAR)")
    for part in range(3):  # three files: a source the nodes could share, too small to be worth it
        s.execute(sql=f"INSERT INTO lake.main.{tiny} SELECT range, range % 7, 'k' || range FROM range({part * 5}, {part * 5 + 5})")
    for size, source in (("large", "lake.main.big"), ("tiny", f"lake.main.{tiny}")):
        cluster_t, one_t = lake.name(f"{kind}_{size}_c"), lake.name(f"{kind}_{size}_o")
        select = f"SELECT i, g, k FROM {source} WHERE i % 2 = 0"
        if kind == "ctas":
            write = lambda t: f"CREATE TABLE lake.main.{t} AS {select}"  # noqa: E731
        else:
            write = lambda t: f"INSERT INTO lake.main.{t} {select}"  # noqa: E731
            for t in (cluster_t, one_t):
                s.execute(sql=f"CREATE TABLE lake.main.{t} (i BIGINT, g INTEGER, k VARCHAR)")
        lake.mode(s, "off")
        s.execute(sql=write(one_t))
        lake.mode(s, "auto")
        explained = h.explain(s, write(cluster_t))
        doc = s.execute(sql=write(cluster_t))
        nodes = {f.get("node") for f in (doc.get("distribution") or {}).get("fragments", [])}
        if size == "large":
            assert explained.get("would_distribute") == "true", explained
            assert (explained.get("written_by") or "").startswith("every node"), explained
            assert "write: " in (explained.get("placement") or ""), explained
            assert len(nodes) >= 2, doc.get("distribution")
        else:
            assert explained.get("would_distribute") == "false", explained
            assert explained.get("reason") == "one node is the cheaper plan", explained
            assert not doc.get("distribution"), doc.get("distribution")
        cluster_fp, one_fp = lake.fingerprint(cluster_t), lake.fingerprint(one_t)
        assert cluster_fp == one_fp and cluster_fp["rows"] > 0, (size, cluster_fp, one_fp)


@pytest.mark.parametrize("kind", ["delete", "update"])
def test_auto_finds_a_cheap_changes_rows_on_one_node_and_an_expensive_ones_across_the_nodes(lake, kind):
    """Property: under auto a DELETE or UPDATE is placed by cost with the change by row id it ends with (this node
    reads the table's row ids again to apply what the nodes found): a WHERE that costs little to evaluate runs on one
    node, as finding its rows on the nodes saves less than that, and one that costs much is evaluated across the
    nodes. EXPLAIN DISTRIBUTED says which. Both tables equal one node's."""
    s = lake.session()
    for cost, where in (("cheap", "i % 5 = 0"), ("expensive", "md5(md5(md5(md5(k || i::VARCHAR)))) < '4'")):
        cluster_t, one_t = lake.name(f"{kind}_{cost}_c"), lake.name(f"{kind}_{cost}_o")
        for t in (cluster_t, one_t):
            lake.copy_in_files(t, "big")
        write = (lambda t: f"DELETE FROM lake.main.{t} WHERE {where}") if kind == "delete" else \
            (lambda t: f"UPDATE lake.main.{t} SET k = k || '!' WHERE {where}")
        lake.mode(s, "off")
        s.execute(sql=write(one_t))
        lake.mode(s, "auto")
        explained = h.explain(s, write(cluster_t))
        doc = s.execute(sql=write(cluster_t))
        if cost == "cheap":
            assert explained.get("would_distribute") == "false" and explained.get("reason") == "one node is the cheaper plan", explained
            assert not doc.get("distribution"), doc.get("distribution")
        else:
            assert explained.get("would_distribute") == "true", explained
            assert len({f.get("node") for f in (doc.get("distribution") or {}).get("fragments", [])}) >= 2, doc.get("distribution")
        cluster_fp, one_fp = lake.fingerprint(cluster_t), lake.fingerprint(one_t)
        assert cluster_fp == one_fp and cluster_fp["rows"] > 0, (cost, cluster_fp, one_fp)
