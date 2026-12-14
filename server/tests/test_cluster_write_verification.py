"""The coordinator of a distributed INSERT or CREATE TABLE AS registers no node's file unless the file
holds the rows its node said it wrote and has the target's columns.

A node is made to misbehave by a fault hook only a test build has (-DHARDCHARGER_TEST_HOOKS=ON; run with
HARDCHARGER_TEST_BINARY naming it): node-b's answer says one row more than it wrote (tables fault_rows_*), or
node-b writes an extra column (fault_schema_*). Each write, by a store user and by the administrator, fails
naming node-b, registers nothing, leaves none of its files behind, and the table reads as before.

Three nodes share one DuckLake (metadata in the test PostgreSQL, files on this machine). Needs the
docker-compose PostgreSQL (`services`)."""


import pytest

import cluster_harness as h

from conftest import BINARY, TIMEOUT_SCALE
from rbac import mint
from test_cluster import eventually
from test_cluster_plan_writes_access import distributed_nodes
from test_cluster_writes_acid import SRC_FILES, SRC_ROWS, Lake, open_lake

pytestmark = [pytest.mark.services, pytest.mark.test_hooks]

HOOK = b"HARDCHARGER_TEST_FAULT_WRITE_NODE"


@pytest.fixture(scope="module")
def lake(module_launcher, pg_store, tmp_path_factory):
    assert HOOK in BINARY.read_bytes(), f"{BINARY} has no test hooks: build it with -DHARDCHARGER_TEST_HOOKS=ON"
    tmp = tmp_path_factory.mktemp("verify")
    cluster = open_lake(module_launcher, pg_store, tmp, extra_env={"HARDCHARGER_TEST_FAULT_WRITE_NODE": "node-b"})
    lake = Lake(cluster, tmp)
    admin = cluster.coordinator.running.admin()
    admin.execute(sql="SET hardcharger.distribution = 'off'")
    admin.execute(sql="CREATE TABLE lake.main.src (i BIGINT, g INTEGER, k VARCHAR)")
    for f in range(SRC_FILES):
        admin.execute(sql=f"INSERT INTO lake.main.src SELECT range, range % 7, 'k' || (range % 13) "
                          f"FROM range({f * SRC_ROWS}, {(f + 1) * SRC_ROWS})")
    for sql in ["CREATE ROLE writers", "CREATE USER pat", "GRANT writers TO USER pat",
                "GRANT CREATE TABLE, SELECT, INSERT ON SCHEMA lake.main TO writers"]:
        admin.execute(sql=sql)
    for node in cluster.nodes:
        def ready(node=node) -> bool:
            try:
                node.running.client(token=mint(user="pat")).new_session().rows(sql="SELECT count(*) FROM lake.main.src")
                return True
            except Exception:  # noqa: BLE001
                return False

        assert eventually(check=ready, timeout=60), "pat's grants never reached every node"
    yield lake
    cluster.stop()


@pytest.mark.parametrize("fault", ["rows", "schema"])
@pytest.mark.parametrize("who", ["store user", "administrator"])
@pytest.mark.parametrize("kind", ["insert", "ctas"])
def test_a_nodes_file_that_does_not_match_is_never_registered(lake, fault, who, kind):
    session = lake.cluster.coordinator.running.client(token=mint(user="pat")).new_session() if who == "store user" \
        else lake.session()
    t = lake.name(f"fault_{fault}_{kind}")
    lake.mode(session, "off")
    if kind == "insert":
        session.execute(sql=f"CREATE TABLE lake.main.{t} AS SELECT i, g, k FROM lake.main.src WHERE i < 10")
    admin = lake.session()
    lake.mode(admin, "off")
    snapshot = admin.scalar(sql="SELECT max(snapshot_id) FROM ducklake_snapshots('lake')")
    before = lake.files(t)
    write = (f"INSERT INTO lake.main.{t} SELECT i, g, k FROM lake.main.src WHERE i % 2 = 0" if kind == "insert"
             else f"CREATE TABLE lake.main.{t} AS SELECT i, g, k FROM lake.main.src WHERE i % 2 = 0")
    # The same write on a table no fault applies to commits (the hook touches only fault_* tables).
    control = lake.name(f"plain_{kind}")
    if kind == "insert":
        session.execute(sql=f"CREATE TABLE lake.main.{control} AS SELECT i, g, k FROM lake.main.src WHERE i < 10")
    lake.mode(session, "force")
    ok = session.execute(sql=write.replace(t, control))
    assert ok.get("distribution"), ok
    snapshot = admin.scalar(sql="SELECT max(snapshot_id) FROM ducklake_snapshots('lake')")
    error = session.error(sql=write)
    detail = error.get("detail", "")
    expected = "holds" if fault == "rows" else "has the columns"
    assert f"node node-b's file {expected}" in detail and "nothing was written to the lake" in detail, error
    assert admin.scalar(sql="SELECT max(snapshot_id) FROM ducklake_snapshots('lake')") == snapshot
    assert lake.files(t) == before  # every node's file of the failed write is gone, at once
    if kind == "insert":
        assert admin.scalar(sql=f"SELECT count(*) FROM lake.main.{t}") == 10
    else:
        assert not admin.rows(sql=f"SELECT table_name FROM duckdb_tables() WHERE database_name = 'lake' AND table_name = '{t}'")


def test_a_refused_write_releases_capacity_while_it_runs_locally(launcher, pg_store, tmp_path):
    hold = tmp_path / "hold-local-write"
    cluster = open_lake(launcher=launcher, pg_store=pg_store, tmp=tmp_path, count=2, memory="256MiB",
                        extra_env={**h.PLAN_AS_LARGE, "HARDCHARGER_TEST_REFUSE_WRITE": "1",
                                   "HARDCHARGER_TEST_STAGE_FILE": str(hold)})
    try:
        writer = cluster.coordinator.running.admin()
        reader = cluster.coordinator.running.admin()
        writer.execute(sql="SET hardcharger.distribution = 'off'")
        writer.execute(sql="CREATE TABLE lake.main.source (i BIGINT)")
        for first in range(0, 400_000, 100_000):
            writer.execute(sql=f"INSERT INTO lake.main.source SELECT range FROM range({first}, {first + 100_000})")
        writer.execute(sql="CREATE TABLE lake.main.dest (i BIGINT)")
        writer.execute(sql="SET hardcharger.distribution = 'auto'")
        reader.execute(sql="SET hardcharger.distribution = 'force'")
        hold.write_text(data="node-a:local-write:hold\n")
        write = writer.submit(sql="INSERT INTO lake.main.dest SELECT i FROM lake.main.source",
                              headers={"Prefer": "respond-async"}).json()["statement_id"]
        assert eventually(check=lambda: '"stage":"local-write"' in cluster.coordinator.running.log(), timeout=30)
        read = reader.submit(sql="SELECT sum(i) FROM lake.main.source",
                             headers={"Prefer": "respond-async"}).json()["statement_id"]
        # At 256 MiB the coordinator admits only one distributed plan at a time.
        done = reader.wait_done(statement_id=read, timeout=10 * TIMEOUT_SCALE)
        assert done["state"] == "succeeded", done
        assert distributed_nodes(doc=done) == {"node-a", "node-b"}, done.get("distribution")
        assert writer.status(statement_id=write)["state"] == "running"
        hold.unlink()
        assert writer.wait_done(statement_id=write)["state"] == "succeeded"
        assert writer.scalar(sql="SELECT count(*) FROM lake.main.dest") == 400_000
    finally:
        hold.unlink(missing_ok=True)
        cluster.stop()
