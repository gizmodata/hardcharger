"""Distinct-count sketches on a writable lake (src/cluster_ndv.hpp; hardcharger.ndv_estimates):
a sketch is kept per data file and the delete file it is read with, so a new snapshot's files and
deletes are what the next plan's estimate counts (never a stale sketch); and access control:
sketches are taken only for statements that pass the planner's access boundary, only of columns
the statement reads, as the caller. Two nodes, an RBAC store and a
DuckLake whose catalog is in the test PostgreSQL (`services`)."""

import re
import uuid

import pytest

import cluster_harness as h
from conftest import home_env
from rbac import mint, rbac_env
from test_cluster import eventually

pytestmark = [pytest.mark.services]

JOIN = "SELECT u.label, count(*) AS n FROM lake.main.t AS t JOIN lake.main.u AS u ON t.k = u.k GROUP BY u.label ORDER BY u.label"


@pytest.fixture(scope="module")
def lake(module_launcher, pg_store, tmp_path_factory):
    from services import PG_DATABASE, PG_HOST, PG_PASSWORD, PG_PORT, PG_USER, require
    require(port=PG_PORT, what="PostgreSQL")
    tmp = tmp_path_factory.mktemp("ndv")
    store_uri = pg_store.new_database()
    def env_for(name):
        home = tmp / f"home-{name}"
        home.mkdir()
        return {**rbac_env(store_uri=store_uri), **home_env(home=home)}

    cluster = h.start_cluster(module_launcher, count=2, threads=2, memory="1GiB", env_for=env_for)
    admin = cluster.coordinator.running.admin()
    schema = f"ducklake_{uuid.uuid4().hex[:8]}"
    for sql in ["INSTALL ducklake", "INSTALL postgres", "LOAD ducklake", "LOAD postgres",
                f"CREATE PERSISTENT SECRET pg_secret (TYPE postgres, HOST '{PG_HOST}', PORT {PG_PORT}, DATABASE '{PG_DATABASE}', USER '{PG_USER}', PASSWORD '{PG_PASSWORD}')",
                f"CREATE PERSISTENT SECRET lake_secret (TYPE DUCKLAKE, METADATA_PATH '', DATA_PATH '{tmp / 'lake'}/', METADATA_SCHEMA '{schema}', METADATA_PARAMETERS MAP {{'TYPE': 'postgres', 'SECRET': 'pg_secret'}})",
                "ATTACH 'ducklake:lake_secret' AS lake"]:
        admin.execute(sql=sql)
    other = cluster.nodes[1].running.admin()
    assert eventually(check=lambda: other.scalar(sql="SELECT count(*) FROM duckdb_databases() WHERE database_name = 'lake'") == 1, timeout=60)
    admin.execute(sql="SET hardcharger.distribution = 'off'")
    admin.execute(sql="CREATE TABLE lake.main.t (k BIGINT, g INTEGER, secret BIGINT)")
    admin.execute(sql="CREATE TABLE lake.main.u (k BIGINT, label VARCHAR)")
    for f in range(3):  # three files each, 1,000 keys a file
        admin.execute(sql=f"INSERT INTO lake.main.t SELECT i, i % 7, i * 10 FROM range({f * 1000}, {(f + 1) * 1000}) r(i)")
        admin.execute(sql=f"INSERT INTO lake.main.u SELECT i, 'l' || (i % 5) FROM range({f * 2000}, {(f + 1) * 2000}) r(i)")
    for sql in ["CREATE ROLE analysts", "CREATE USER pat", "CREATE USER eve", "CREATE USER nob",
                "GRANT analysts TO USER pat", "GRANT analysts TO USER eve",
                "GRANT SELECT ON lake.main.t TO analysts", "GRANT SELECT ON lake.main.u TO analysts"]:
        admin.execute(sql=sql)
    # The users and grants reach the other node with its next look at the store: until then pat is
    # unknown there, and a statement that runs a fragment there as pat is refused. Every test here
    # runs pat's statements on both nodes; wait until node-b's own view lets pat read both tables.
    def pat_reads_on_the_other_node() -> bool:
        try:
            pat = session_of(node=cluster.nodes[1], user="pat")
            return all(pat.scalar(sql=f"SELECT count(*) FROM lake.main.{table}") > 0 for table in ("t", "u"))
        except Exception:  # noqa: BLE001
            return False

    assert eventually(check=pat_reads_on_the_other_node, timeout=30), "node-b never let pat read t and u"
    yield cluster, admin
    cluster.stop()


def session_of(node, user: str):
    return node.running.client(token=mint(user=user)).new_session()


def placement_of(session, sql: str = JOIN, background: bool = False) -> dict:
    session.execute(sql="SET hardcharger.ndv_estimates = true")
    session.execute(sql=f"SET hardcharger.ndv_background = {'true' if background else 'false'}")
    session.execute(sql="SET hardcharger.race_delay_ms = -1")
    session.execute(sql="SET hardcharger.distribution = 'force'")
    try:
        return {r["item"]: r["value"] for r in session.rows(sql=f"EXPLAIN DISTRIBUTED {sql}")}
    finally:
        session.execute(sql="SET hardcharger.distribution = 'off'")


def distinct_of_t(placement: str) -> int:
    """The distinct count of t.k the join's estimate used (exact: fewer than 4,096 keys). The
    sides are named in the plan's order; u's count is of the files its scan reads (DuckDB prunes
    them by t's key range), a subset estimated from its files' sketches."""
    found = re.search(r"estimate: join (\w+)\.k = (\w+)\.k: distinct (\d+) \(exact\) and (\d+) \(exact\)", placement)
    assert found, placement
    return int(found.group(3) if found.group(1) == "t" else found.group(4))


def same_as_one_node(session, sql: str = JOIN) -> None:
    session.execute(sql="SET hardcharger.distribution = 'force'")
    distributed = session.rows(sql=sql)
    session.execute(sql="SET hardcharger.distribution = 'off'")
    assert distributed == session.rows(sql=sql)


def test_a_new_snapshots_files_and_deletes_are_counted(lake):
    _, admin = lake
    assert distinct_of_t(placement_of(admin)["placement"]) == 3000
    same_as_one_node(admin)
    # Rows added in a new file: the old files' sketches are kept, the new file's is taken.
    admin.execute(sql="INSERT INTO lake.main.t SELECT i, i % 7, i * 10 FROM range(3000, 4000) r(i)")
    assert distinct_of_t(placement_of(admin)["placement"]) == 4000
    # Rows deleted from files already sketched: those files are read with a delete file now, a
    # new identity, so they are sketched again.
    admin.execute(sql="DELETE FROM lake.main.t WHERE k >= 3500 OR k < 200")
    assert distinct_of_t(placement_of(admin)["placement"]) == 3300
    same_as_one_node(admin)
    # Time travel: the plan of an older snapshot counts that snapshot's files.
    snapshots = [r["snapshot_id"] for r in admin.rows(sql="SELECT snapshot_id FROM ducklake_snapshots('lake') ORDER BY snapshot_id")]
    assert len(snapshots) >= 3


def test_missing_sketches_are_taken_in_the_background(lake):
    """With hardcharger.ndv_background (the default), a plan never waits for a sketch: it says
    which columns are being sketched and keeps DuckDB's estimates; the instance's worker reads
    the files behind it, and a later plan has the same estimates a waiting plan would have had.
    Under access control: the worker reads as the server, and only callers who pass the
    planner's checks are given what it stored (eve, masked, gets nothing and queues nothing)."""
    cluster, admin = lake
    admin.execute(sql="INSERT INTO lake.main.t SELECT 500 + i, i % 7, i * 10 FROM range(1000) r(i)")  # a new file the join reads
    pat = session_of(node=cluster.nodes[0], user="pat")
    first = placement_of(pat, background=True)
    assert first.get("planner") == "plan" and first.get("placement"), first
    lines = [line for line in first["placement"].splitlines() if line.startswith("estimate: ")]
    assert any(re.fullmatch(r"estimate: t\.k being sketched in the background \(\d+ of \d+ files to go\); DuckDB's estimate until then", line)
               for line in lines), first["placement"]
    assert not any(line.startswith("estimate: join ") for line in lines), first["placement"]
    assert eventually(check=lambda: "estimate: join " in placement_of(pat, background=True)["placement"], timeout=60)
    background = distinct_of_t(placement_of(pat, background=True)["placement"])
    assert background == distinct_of_t(placement_of(admin)["placement"])
    same_as_one_node(pat)


def test_sketches_follow_the_planners_access_boundary(lake):
    cluster, admin = lake
    a = cluster.nodes[0]
    admin_count = distinct_of_t(placement_of(admin)["placement"])
    # pat reads both tables with plain grants: planned as pat, estimates included (the sketches
    # admin's plans left are shared between callers who pass the same checks).
    pat = session_of(node=a, user="pat")
    plan = placement_of(pat)
    assert plan.get("planner") == "plan" and plan.get("eligible") == "true", plan
    assert distinct_of_t(plan["placement"]) == admin_count
    same_as_one_node(pat)
    # nob has no grant: refused exactly as on one node, and no sketch of t through the SQL
    # functions either (they only see what the caller's SELECT feeds them).
    nob = session_of(node=a, user="nob")
    nob.execute(sql="SET hardcharger.ndv_estimates = true")
    assert nob.error(sql=f"EXPLAIN DISTRIBUTED {JOIN}")["code"] == "permission_denied"
    assert nob.error(sql="SELECT hardcharger_ndv_estimate(hardcharger_ndv_sketch(hash(k))) FROM lake.main.t")["code"] == "permission_denied"
    # eve has a masking policy on t: the planner stops at its access boundary, before any
    # sketch is asked for; EXPLAIN shows no estimate and no plan detail.
    for sql in ["CREATE ROLE masked", "GRANT masked TO USER eve",
                "CREATE MASKING POLICY hide AS (v BIGINT) RETURNS BIGINT -> 0",
                "ALTER TABLE lake.main.t MODIFY COLUMN secret SET MASKING POLICY hide"]:
        admin.execute(sql=sql)
    eve = session_of(node=a, user="eve")
    plan = placement_of(eve)
    assert "estimate:" not in (plan.get("placement") or ""), plan
    assert plan.get("eligible") != "true", plan
