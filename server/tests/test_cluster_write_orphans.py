"""The files of distributed writes that never commit are removed without an operator.

A distributed INSERT or CREATE TABLE AS has every node write a Parquet file (hc-<statement id>-<node>.parquet)
into the lake and registers them in one transaction. A failed or cancelled write takes its files back
itself; when its coordinator dies, the first live node's sweeper removes them once they are older than
cluster_write_orphan_lease_seconds, the cluster's write journal names them for that lake (the coordinator
journals a write's files in the store before any node writes) and DuckLake lists them as referenced by no
snapshot. Committed data (a committed write's files, however old), DuckLake's own files, other files and
files no journal entry names (another lake's sharing the data path, ones put there by hand) are never
touched, and a
write that takes longer than half the lease fails rather than commit files the sweep may take. A store
user's write is no different: its committed files stay, and a file written under a claim that no
coordinator journaled is not the sweep's.

Three nodes share one DuckLake (metadata in the test PostgreSQL, files on this machine). Needs the
docker-compose PostgreSQL (`services`)."""

import hashlib
import os
import pathlib
import time
import uuid

import psycopg
import pytest

import cluster_harness as h
from conftest import TIMEOUT_SCALE
from rbac import mint
from test_cluster import eventually
from test_cluster_plan_writes_access import claimed_session, write_claim
from test_cluster_writes_acid import BIG_FILES, BIG_ROWS, Lake, open_lake, running_on_workers, submit, write_directory

pytestmark = [pytest.mark.services]



def age(path: pathlib.Path, seconds: float = 3600) -> None:
    then = time.time() - seconds
    os.utime(path, (then, then))


def plant(directory: pathlib.Path, name: str, old: bool = True) -> pathlib.Path:
    """A small Parquet file (a copy of an existing one) in the table's directory, no snapshot's."""
    source = next(directory.glob("*.parquet"))
    target = directory / name
    target.write_bytes(source.read_bytes())
    if old:
        age(target)
    return target


def orphans(session) -> set:
    session.execute(sql="SET hardcharger.distribution = 'off'")
    return {pathlib.Path(r["path"]).name
            for r in session.rows(sql="CALL ducklake_delete_orphaned_files('lake', dry_run => true, cleanup_all => true)")}


def registered(session, table: str) -> list:
    session.execute(sql="SET hardcharger.distribution = 'off'")
    return [r["data_file"] for r in session.rows(sql=f"SELECT data_file FROM ducklake_list_files('lake', '{table}')")]


def make_big(session) -> None:
    session.execute(sql="SET hardcharger.distribution = 'off'")
    session.execute(sql="CREATE TABLE lake.main.big (i BIGINT, g INTEGER, k VARCHAR)")
    for f in range(BIG_FILES):
        session.execute(sql=f"INSERT INTO lake.main.big SELECT range, range % 7, 'k' || (range % 13) "
                            f"FROM range({f * BIG_ROWS // 2}, {(f + 1) * BIG_ROWS // 2})")


def test_a_dead_coordinators_files_are_swept_and_committed_data_is_kept(launcher, pg_store, tmp_path):
    """The coordinator is killed while the nodes write a distributed INSERT. Without an operator,
    within the lease and a sweep interval: every file that write left is gone; a committed distributed
    write's files (aged past the lease), other unregistered files and an old write-named file no write
    journaled stay, and the table reads as before."""
    lease = 20
    cluster = open_lake(launcher, pg_store, tmp_path, extra_env={"HARDCHARGER_CLUSTER_WRITE_ORPHAN_LEASE_SECONDS": str(lease)})
    lake = Lake(cluster, tmp_path)
    s = lake.session()
    make_big(s)
    s.execute(sql="CREATE TABLE lake.main.target (i BIGINT, g INTEGER, k VARCHAR)")
    # Committed rows written by the nodes: hc-*.parquet files that a snapshot references.
    lake.mode(s, "force")
    doc = s.execute(sql="INSERT INTO lake.main.target SELECT i, g, k FROM lake.main.big WHERE i % 1000 = 0")
    assert doc.get("distribution"), doc
    directory = write_directory(tmp_path, "target")
    committed = lake.files("target")
    assert committed and all(name.startswith("hc-q_") for name in committed), committed
    for name in committed:
        age(directory / name)  # older than the lease, and still never to be swept
    other = lake.session(1)
    lake.mode(other, "off")
    before = other.rows(sql="SELECT count(*) AS n, sum(i) AS total FROM lake.main.target")
    snapshot = other.scalar(sql="SELECT max(snapshot_id) FROM ducklake_snapshots('lake')")
    planted_old = plant(directory, "hc-q_planted-node-z.parquet").name
    kept = [plant(directory, "keep-me.parquet").name, plant(directory, "ducklake-not-ours.parquet").name]
    # The write whose coordinator dies.
    marker = "2007"
    submit(s, f"INSERT INTO lake.main.target SELECT i, g, k FROM lake.main.big WHERE length(repeat(k, {marker})) > 0")
    assert eventually(check=lambda: running_on_workers(lake, marker), timeout=30), "the write never reached the workers"
    cluster.coordinator.running.process.kill()
    cluster.coordinator.running.process.wait(timeout=30)
    # The dead write's files, as they appear: on a slow build the nodes can notice the coordinator is
    # gone after the lease, when a sweep may already have taken files they wrote early.
    left: set[str] = set()

    def stopped() -> bool:
        left.update(set(lake.files("target")) - set(committed) - {planted_old, *kept})
        return not running_on_workers(lake, marker)

    assert eventually(check=stopped, timeout=120), "the nodes kept writing"
    left.update(set(lake.files("target")) - set(committed) - {planted_old, *kept})
    assert left and all(name.startswith("hc-q_") for name in left), left  # the dead write's files
    # Swept by the first live node within the lease plus a sweep interval (a quarter of it), plus slack.
    deadline = (lease + lease / 4 + 30) * TIMEOUT_SCALE

    def swept() -> bool:
        files = set(lake.files("target"))
        return not (left & files)

    assert eventually(check=swept, timeout=deadline), (sorted(lake.files("target")), sorted(left))
    assert set(lake.files("target")) == set(committed) | set(kept) | {planted_old}
    assert other.rows(sql="SELECT count(*) AS n, sum(i) AS total FROM lake.main.target") == before
    assert other.scalar(sql="SELECT max(snapshot_id) FROM ducklake_snapshots('lake')") == snapshot
    assert {pathlib.Path(p).name for p in registered(other, "target")} <= set(committed)
    assert {name for name in orphans(other) if name.startswith("hc-q_")} == {planted_old}, orphans(other)
    swept_log = [r for node in cluster.nodes[1:] for r in node.running.log_records()
                 if r.get("message") == "removed the files of distributed writes that never committed"]
    assert swept_log, "no sweep was logged"


@pytest.fixture(scope="module")
def short_lease(module_launcher, pg_store, tmp_path_factory):
    """A cluster whose lease is 6 s: sweeps every 1.5 s; a write may write its files for 3 s."""
    tmp = tmp_path_factory.mktemp("orphans")
    cluster = open_lake(module_launcher, pg_store, tmp, extra_env={"HARDCHARGER_CLUSTER_WRITE_ORPHAN_LEASE_SECONDS": "6"})
    lake = Lake(cluster, tmp)
    make_big(lake.session())
    yield lake
    cluster.stop()


def test_committed_writes_are_never_swept(short_lease):
    """Distributed INSERTs commit one after another while the sweeper runs every 1.5 s; each one's
    files, aged far past the lease right after it commits, stay, and the table has every row."""
    lake = short_lease
    s = lake.session()
    t = lake.name("kept")
    lake.mode(s, "off")
    s.execute(sql=f"CREATE TABLE lake.main.{t} (i BIGINT, g INTEGER, k VARCHAR)")
    directory = write_directory(lake.tmp, t)
    expected = 0
    for part in range(5):
        lake.mode(s, "force")
        doc = s.execute(sql=f"INSERT INTO lake.main.{t} SELECT i, g, k FROM lake.main.big WHERE i % 50 = {part}")
        assert doc.get("distribution"), doc
        expected += doc["result"]["rows_affected"] if "result" in doc else doc["rows_affected"]
        for name in lake.files(t):
            age(directory / name)
        time.sleep(1)
    files = lake.files(t)
    time.sleep(4)  # at least two more sweeps
    assert lake.files(t) == files
    other = lake.session(1)
    lake.mode(other, "off")
    assert other.scalar(sql=f"SELECT count(*) FROM lake.main.{t}") == expected
    assert sorted(pathlib.Path(p).name for p in registered(other, t)) == files


def test_a_write_longer_than_half_the_lease_fails_and_leaves_nothing(short_lease):
    lake = short_lease
    s = lake.session()
    t = lake.name("slow")
    lake.mode(s, "off")
    s.execute(sql=f"CREATE TABLE lake.main.{t} (i BIGINT, g INTEGER, k VARCHAR)")
    s.execute(sql=f"INSERT INTO lake.main.{t} VALUES (1, 1, 'kept')")
    before, snapshot, files = lake.fingerprint(t), lake.snapshot(), lake.files(t)
    lake.mode(s, "force")
    started = time.monotonic()
    problem = s.error(sql=f"INSERT INTO lake.main.{t} SELECT i, g, k FROM lake.main.big WHERE length(repeat(k, 6000)) > 0")
    took = time.monotonic() - started
    assert took > 3, f"the write took {took:.1f} s, not over half the lease: make it slower"
    # The coordinator refuses to register what took that long, or a node that finished its file after its
    # claim (half the lease) expired removed it and failed first.
    assert ("half of cluster_write_orphan_lease_seconds" in problem["detail"] or
            "after its claim expired; the file was removed" in problem["detail"]), problem
    assert lake.fingerprint(t) == before
    assert lake.snapshot() == snapshot
    assert lake.files(t) == files  # its files were taken back at once
    # A node still writing after the coordinator gave up leaves at most an unregistered file, swept once it
    # is older than the lease: nothing of the failed write stays.
    directory = write_directory(lake.tmp, t)
    assert eventually(check=lambda: sorted(p.name for p in directory.glob("hc-q_*.parquet")) == [f for f in files if f.startswith("hc-q_")], timeout=25), \
        sorted(p.name for p in directory.glob("hc-q_*.parquet"))
    assert lake.fingerprint(t) == before


@pytest.fixture(scope="module")
def late_finisher(module_launcher, pg_store, tmp_path_factory):
    """A cluster like short_lease where node-c finishes its file of every distributed write 14 s after
    writing it: past its claim (half the 6 s lease) and past twice the lease, sweeps running meanwhile."""
    tmp = tmp_path_factory.mktemp("orphans_late")
    cluster = open_lake(module_launcher, pg_store, tmp, extra_env={
        "HARDCHARGER_CLUSTER_WRITE_ORPHAN_LEASE_SECONDS": "6",
        "HARDCHARGER_TEST_FINISH_WRITE_LATE": "node-c:14000"})
    lake = Lake(cluster, tmp)
    make_big(lake.session())
    yield lake
    cluster.stop()


@pytest.mark.test_hooks
def test_a_node_never_finishes_a_file_after_its_claim_expired(late_finisher):
    """A node may finish its file of a write only while its claim holds (half the lease): one that
    finishes later (a slow node; one whose answer the coordinator never got, whose file would land after
    the write took its files back, its journal entries perhaps gone) removes the file itself and fails.
    So the write fails and leaves no file, now or after the lease and several sweeps, and the table is as
    it was."""
    h.assert_test_hooks()
    lake = late_finisher
    s = lake.session()
    t = lake.name("late_finish")
    lake.mode(s, "off")
    s.execute(sql=f"CREATE TABLE lake.main.{t} (i BIGINT, g INTEGER, k VARCHAR)")
    s.execute(sql=f"INSERT INTO lake.main.{t} VALUES (1, 1, 'a')")
    before = lake.fingerprint(t)
    lake.mode(s, "force")
    began = time.monotonic()
    problem = s.error(sql=f"INSERT INTO lake.main.{t} SELECT i, g, k FROM lake.main.big WHERE i % 50 = 0")
    assert time.monotonic() - began > 12, "node-c did not finish late"
    assert "node node-c" in problem["detail"] and "after its claim expired; the file was removed" in problem["detail"], problem
    assert lake.files(t) == []
    time.sleep(6 + 2 * 6 / 4 + 1)  # the lease and two sweeps
    assert lake.files(t) == []
    assert lake.fingerprint(t) == before


@pytest.fixture(scope="module")
def short_lease_plan(module_launcher, pg_store, tmp_path_factory):
    """A cluster like short_lease, of its own for the store users' writes (written by the nodes)."""
    tmp = tmp_path_factory.mktemp("orphans_plan")
    cluster = open_lake(module_launcher, pg_store, tmp, extra_env={"HARDCHARGER_CLUSTER_WRITE_ORPHAN_LEASE_SECONDS": "6"})
    lake = Lake(cluster, tmp)
    make_big(lake.session())
    yield lake
    cluster.stop()


def test_a_store_users_committed_files_are_kept_and_an_unjournaled_one_is_not_swept(short_lease_plan):
    """kim, a store user, writes a distributed INSERT (its files aged past the lease once it commits),
    and a node writes a file under a claim for kim that no coordinator journaled: the committed files
    stay, the table has every row, and the other file is not the sweep's either (no write of this
    cluster's journal names it)."""
    lake = short_lease_plan
    admin = lake.session()
    lake.mode(admin, "off")
    for sql in ["CREATE ROLE sweepers", "CREATE USER kim", "GRANT sweepers TO USER kim",
                "GRANT CREATE TABLE, SELECT, INSERT ON SCHEMA lake.main TO sweepers"]:
        admin.execute(sql=sql)
    for node in lake.cluster.nodes:
        def ready(node=node) -> bool:
            try:
                node.running.client(token=mint(user="kim")).new_session().rows(sql="SELECT count(*) FROM lake.main.big")
                return True
            except Exception:  # noqa: BLE001
                return False

        assert eventually(check=ready, timeout=60), "kim's grants never reached every node"
    kim = lake.cluster.coordinator.running.client(token=mint(user="kim")).new_session()
    t = lake.name("kims")
    lake.mode(kim, "off")
    kim.execute(sql=f"CREATE TABLE lake.main.{t} (i BIGINT, g INTEGER, k VARCHAR)")
    lake.mode(kim, "force")
    doc = kim.execute(sql=f"INSERT INTO lake.main.{t} SELECT i, g, k FROM lake.main.big WHERE i % 3 = 0")
    assert doc.get("distribution"), doc
    expected = doc["result"]["rows_affected"] if "result" in doc else doc["rows_affected"]
    directory = write_directory(lake.tmp, t)
    committed = lake.files(t)
    assert len({name.rsplit("-", 1)[-1] for name in committed}) >= 2, committed  # written on two nodes or more
    for name in committed:
        age(directory / name)
    left = directory / "hc-q_0123456789abcdef-node-b.parquet"
    session, refusal = claimed_session(lake.cluster.nodes[1], write_claim(path=left, node="node-b", user="kim"), user="kim")
    assert session is not None, refusal
    session.execute(sql="SET hardcharger.distribution = 'off'")
    session.execute(sql=f"COPY (SELECT i, g, k FROM lake.main.big WHERE i < 10) TO '{left}' (FORMAT parquet)")
    assert left.exists()
    age(left)
    time.sleep(6 * TIMEOUT_SCALE)  # at least three sweeps (every 1.5 s) past the lease
    assert left.exists()
    assert sorted(lake.files(t)) == sorted(committed + [left.name])
    other = lake.session(1)
    lake.mode(other, "off")
    assert other.scalar(sql=f"SELECT count(*) FROM lake.main.{t}") == expected


# For the tests below, whose files are aged by hand: a short lease (sweeps every quarter of it) that
# still gives each node's part of the distributed INSERT its half of the lease under a sanitizer.
SCALED_LEASE = str(round(6 * TIMEOUT_SCALE))


def test_a_lake_whose_data_path_is_another_lakes_sweeps_none_of_its_files(module_launcher, pg_store, tmp_path):
    """A second lake attached with the same data path as `lake`: no snapshot of its own references `lake`'s
    committed files, and still none of them is swept (a file in more than one lake's data path is
    nobody's to sweep); `lake` keeps every row."""
    cluster = open_lake(module_launcher, pg_store, tmp_path, extra_env={"HARDCHARGER_CLUSTER_WRITE_ORPHAN_LEASE_SECONDS": SCALED_LEASE})
    try:
        lake = Lake(cluster, tmp_path)
        s = lake.session()
        make_big(s)
        lake.mode(s, "off")
        s.execute(sql=f"ATTACH 'ducklake:{tmp_path / 'twin.ducklake'}' AS twin (DATA_PATH '{tmp_path / 'lake'}/')")
        s.execute(sql="CREATE TABLE lake.main.target (i BIGINT, g INTEGER, k VARCHAR)")
        lake.mode(s, "force")
        doc = s.execute(sql="INSERT INTO lake.main.target SELECT i, g, k FROM lake.main.big WHERE i % 10 = 0")
        assert doc.get("distribution"), doc
        expected = doc["result"]["rows_affected"] if "result" in doc else doc["rows_affected"]
        directory = write_directory(tmp_path, "target")
        committed = lake.files("target")
        assert committed, directory
        for name in committed:
            age(directory / name)
        time.sleep(6 * TIMEOUT_SCALE)  # at least three sweeps (every quarter lease)
        assert lake.files("target") == committed
        lake.mode(s, "off")
        assert s.scalar(sql="SELECT count(*) FROM lake.main.target") == expected
    finally:
        cluster.stop()


@pytest.fixture(scope="module")
def attaching_lake(module_launcher, pg_store, tmp_path_factory):
    directory = tmp_path_factory.mktemp(basename="attach-sweep")
    store = pg_store.new_database()
    cluster = open_lake(launcher=module_launcher, pg_store=pg_store, tmp=directory, count=2, store_uri=store,
                        extra_env={"HARDCHARGER_CLUSTER_WRITE_ORPHAN_LEASE_SECONDS": "4",
                                   "HARDCHARGER_LOG_LEVEL": "debug"})
    try:
        yield cluster, directory, store
    finally:
        cluster.stop()


@pytest.mark.parametrize(argnames="finish", argvalues=["commit", "prepared_manual_commit", "lazy_manual_commit", "rollback", "close", "aborted_close",
                                    "interrupted_rollback"])
def test_an_expired_write_is_swept_only_after_an_attachment_transaction_ends(attaching_lake, finish):
    cluster, directory, store = attaching_lake
    writer = cluster.coordinator.running.admin()
    observer = cluster.coordinator.running.admin()
    alias = "pending_" + uuid.uuid4().hex[:10]
    snapshot_path = observer.scalar(sql="SELECT path FROM duckdb_databases() WHERE database_name = 'lake'")
    data_path = observer.scalar(sql="SELECT value FROM __ducklake_metadata_lake.ducklake_metadata WHERE key = 'data_path'")
    identity = hashlib.sha256(string=f"hardcharger write lake v1\n{snapshot_path}\n{data_path}".encode()).hexdigest()
    # A real expired journal entry for the fixture's already-attached lake. Its missing
    # file is old enough to be forgotten as soon as a sweep can inspect this lake.
    path = str(object=directory / "lake" / "hardcharger-writes" / f"hc-q_{alias}-node-a.parquet")
    cluster_id = cluster.coordinator.cluster_id
    metadata = alias + "_metadata"
    try:
        writer.execute(sql=f"CREATE PERSISTENT SECRET {alias} (TYPE DUCKLAKE, METADATA_PATH '', "
                           f"DATA_PATH '{directory / alias}/', METADATA_SCHEMA '{metadata}', "
                           "METADATA_PARAMETERS MAP {'TYPE': 'postgres', 'SECRET': 'pg_secret'})")
        lake_path = "ducklake:" + alias
        if finish in ("rollback", "close", "aborted_close", "interrupted_rollback"):
            # Exercise rollback/close of an existing lake. Its metadata stays usable if
            # DuckDB keeps its instance-wide alias visible after rolling back the transaction.
            writer.execute(sql=f"ATTACH '{lake_path}' AS {alias}")
            writer.execute(sql=f"DETACH {alias}")
        if finish in ("prepared_manual_commit", "lazy_manual_commit"):
            assert writer.set_options(options={"autocommit": False}).status_code == 200
        if finish == "lazy_manual_commit":
            writer.execute(sql=f"COMMIT; ATTACH '{lake_path}' AS {alias}")
        elif finish == "prepared_manual_commit":
            prepared = writer.prepare(sql="ATTACH $1")
            reply = writer.execute_prepared(prepared_id=prepared["prepared_id"], parameters=[lake_path], arrow=False)
            assert reply.status_code == 201 and reply.json()["state"] == "succeeded", reply.text
        else:
            writer.execute(sql="BEGIN")
            writer.execute(sql=f"ATTACH '{lake_path}' AS {alias}")

        if finish == "interrupted_rollback":
            response = writer.submit(sql="SELECT sleep_ms(4000)", headers={"Chargewire-Statement-Timeout": "1000",
                                                                         "Prefer": "respond-async"})
            doc = writer.wait_done(statement_id=response.json()["statement_id"])
            assert doc["state"] == "cancelled" and doc["cancel_reason"] == "timeout", doc
        if finish == "aborted_close":
            writer.error(sql="SELECT * FROM absent_table_for_aborted_attachment")
            session = writer.http.get(url=writer.url, headers=writer.headers())
            assert session.status_code == 200 and session.json()["transaction"] == "aborted", session.text

        coordinator = cluster.coordinator.running
        before = len(coordinator.log_records())
        with psycopg.connect(conninfo=store, autocommit=True) as journal:
            journal.execute(query="INSERT INTO hardcharger_cluster.writes (cluster_id, statement_id, lake, file, created_at) "
                                  "VALUES (%s, %s, %s, %s, now() - interval '1 hour')",
                            params=(cluster_id, "q_" + alias, identity, path))

            def present():
                return journal.execute(query="SELECT count(*) FROM hardcharger_cluster.writes WHERE cluster_id = %s AND file = %s",
                                       params=(cluster_id, path)).fetchone()[0]

            assert eventually(check=lambda: any(row.get("message") == "deferred the distributed write sweep during a catalog change"
                                                for row in coordinator.log_records()[before:]), timeout=20)
            assert present() == 1
            if finish in ("close", "aborted_close"):
                writer.close()
            elif finish == "prepared_manual_commit":
                commit = writer.prepare(sql="COMMIT")
                reply = writer.execute_prepared(prepared_id=commit["prepared_id"], arrow=False)
                assert reply.status_code == 201 and reply.json()["state"] == "succeeded", reply.text
                writer.execute(sql="ROLLBACK")
            elif finish == "lazy_manual_commit":
                assert writer.http.post(url=f"{writer.url}/commit", headers=writer.headers()).status_code == 204
                writer.execute(sql="ROLLBACK")
            elif finish == "interrupted_rollback":
                writer.execute(sql="ROLLBACK")
            else:
                writer.execute(sql=finish.upper())
            if finish in ("commit", "prepared_manual_commit", "lazy_manual_commit"):
                # The first DDL must succeed immediately on a new connection. The peer also
                # applies the bound catalog attachment, including the prepared path parameter.
                assert journal.execute(query="SELECT count(*) FROM hardcharger_cluster.objects WHERE cluster_id = %s "
                                             "AND kind = 'catalog' AND name = %s", params=(cluster_id, alias)).fetchone()[0] == 1
                observer.execute(sql=f"CREATE TABLE {alias}.main.first_table AS SELECT 42 AS value")
                peer = cluster.nodes[1].running.admin()
                try:
                    assert eventually(check=lambda: peer.scalar(sql="SELECT count(*) FROM duckdb_databases() "
                                                                    "WHERE database_name = ?", parameters=[alias]) == 1)
                    assert peer.scalar(sql=f"SELECT value FROM {alias}.main.first_table") == 42
                finally:
                    peer.close()
            assert eventually(check=lambda: present() == 0, timeout=20)
    finally:
        writer.close()
        observer.close()


def test_a_lake_attached_over_a_detached_lakes_data_path_sweeps_none_of_its_files(module_launcher, pg_store, tmp_path):
    """`lake`'s distributed write commits; `lake` is then detached from the cluster (no node has it), and a new,
    empty lake is attached with the same data path: to it every file of `lake` is an orphan, older than the
    lease. No journal entry names them for the new lake, so none is swept, and `lake`, attached again, has every row."""
    cluster = open_lake(module_launcher, pg_store, tmp_path, extra_env={"HARDCHARGER_CLUSTER_WRITE_ORPHAN_LEASE_SECONDS": SCALED_LEASE})
    try:
        lake = Lake(cluster, tmp_path)
        s = lake.session()
        make_big(s)
        s.execute(sql="CREATE TABLE lake.main.target (i BIGINT, g INTEGER, k VARCHAR)")
        lake.mode(s, "force")
        doc = s.execute(sql="INSERT INTO lake.main.target SELECT i, g, k FROM lake.main.big WHERE i % 10 = 0")
        assert doc.get("distribution"), doc
        expected = doc["result"]["rows_affected"] if "result" in doc else doc["rows_affected"]
        directory = write_directory(tmp_path, "target")
        committed = lake.files("target")
        assert committed and all(name.startswith("hc-q_") for name in committed), committed
        for name in committed:
            age(directory / name)
        lake.mode(s, "off")
        s.execute(sql="DETACH lake")
        for node in cluster.nodes:
            assert eventually(check=lambda node=node: node.running.admin().scalar(
                sql="SELECT count(*) FROM duckdb_databases() WHERE database_name = 'lake'") == 0, timeout=30), node.node_name
        s.execute(sql=f"ATTACH 'ducklake:{tmp_path / 'newcomer.ducklake'}' AS newcomer (DATA_PATH '{tmp_path / 'lake'}/')")
        assert {pathlib.Path(r["path"]).name for r in s.rows(
            sql="CALL ducklake_delete_orphaned_files('newcomer', dry_run => true, cleanup_all => true)")} >= set(committed)
        time.sleep(6 * TIMEOUT_SCALE)  # at least three sweeps (every quarter lease) past the lease
        assert sorted(p.name for p in directory.glob("hc-q_*.parquet")) == sorted(committed)
        s.execute(sql="DETACH newcomer")
        s.execute(sql="ATTACH 'ducklake:lake_secret' AS lake")
        assert s.scalar(sql="SELECT count(*) FROM lake.main.target") == expected
    finally:
        cluster.stop()
