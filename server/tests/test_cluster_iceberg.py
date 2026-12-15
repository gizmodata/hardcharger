"""Iceberg tables in statements on a cluster.

Every node reads an Iceberg table from the catalog itself, and each would read it as it is when its own
part of the statement binds: a commit in between would give two nodes two snapshots. So the asking node
asks the catalog which snapshot the table is at when the statement is planned, and every part of the plan,
on every node, reads the table AT that snapshot: shared out by its data files, or by row numbers in them
where there are too few files, with the delete files of that snapshot applied by whichever node reads the
rows. EXPLAIN DISTRIBUTED names the snapshot. Where no snapshot can be given to the nodes (the table has
none, its catalog does not answer, its columns were changed after the snapshot was written) the statement
runs on one node, and EXPLAIN says why.

The tables are written by PyIceberg under the test's directory (iceberg_catalog.py) and served by Iceberg
REST catalogs of the test's own, one for each node over the same warehouse, so that a test sees which node
asks for a table and can commit between two nodes' reads. Needs the network once, to INSTALL iceberg and
avro (DuckDB's extension repository): without it these fail, they don't skip."""

import dataclasses
import json
import re
import sys
import uuid

import duckdb
import pyarrow as pa
import pytest
from pyiceberg.types import LongType

import cluster_harness as h
from conftest import TSAN_EXTENSIONS, free_port
from iceberg_catalog import Catalog, CommitAt, Warehouse
from rbac import mint, rbac_env
from services import S3_PORT, require
from test_cluster import alive_names, eventually, start_node

pytestmark = [
    pytest.mark.skipif(sys.platform == "win32", reason="the warehouse's locations are file: URLs of POSIX paths (iceberg_catalog.Warehouse)"),
    # The TSan job's extension fixture instruments only the extensions it builds in (tsan.supp); iceberg and
    # avro here are DuckDB's prebuilt downloads. Iceberg runs its catalog requests as tasks through its own
    # copies of DuckDB's task queue and shared pointers, whose synchronization TSan cannot see, so statements
    # over an Iceberg table report races in whatever engine, server and Chargewire code shares those objects
    # (253 reports in two 2.15 TSan shards, each with iceberg frames in a racing stack). The native and ASan
    # jobs run this file with the real extensions.
    pytest.mark.skipif(TSAN_EXTENSIONS, reason="iceberg is an uninstrumented prebuilt module under TSan (see tsan.supp)"),
]

ROWS = 10000
AGGREGATE = "SELECT g, count(*) AS n, sum(i) AS s FROM {source} GROUP BY g ORDER BY g"
# Every row: how many, their sum, and a value that differs when any row is another, missing or doubled.
EXACT = "SELECT count(*) AS n, sum(i) AS s, sum(hash(i, g) % 1000003) AS h FROM {source}"
FORCE = "SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1"


def numbers(start: int, stop: int) -> pa.Table:
    """Rows i from `start` to `stop`, and g = i % 7."""
    return pa.table({"i": pa.array(range(start, stop), type=pa.int64()), "g": pa.array([i % 7 for i in range(start, stop)], type=pa.int64())})


@dataclasses.dataclass
class Lake:
    admin: object       # the asking node's session
    warehouse: Warehouse
    catalogs: list      # a catalog server for each node, the asking node's first
    nodes: list


@pytest.fixture
def lake(launcher, tmp_path, request):
    """Nodes of a fixed size (the planner counts their threads and memory) that have the Iceberg catalog
    `ice` attached, each from a catalog server of its own over one warehouse. `request.param`: how many
    nodes (two), the nodes' environment, and `s3` for a warehouse whose files are in the tests' S3
    service (docker-compose.yml), which every node reads with an S3 secret of its own."""
    param = getattr(request, "param", None) or {}
    names = ["node-a", "node-b", "node-c"][:param.get("nodes", 2)]
    extensions = tmp_path / "extensions"
    init = f"SET threads = 4; SET extension_directory = '{extensions}'; INSTALL iceberg; INSTALL avro; LOAD iceberg;"
    if param.get("s3"):
        require(S3_PORT, "the S3 service")
        warehouse = Warehouse(directory=tmp_path / "lake", location=f"s3://ducklake/iceberg-{uuid.uuid4()}",
                              properties={"s3.endpoint": f"http://127.0.0.1:{S3_PORT}", "s3.access-key-id": "minioadmin",
                                          "s3.secret-access-key": "minioadmin", "s3.region": "us-east-1"})
        init += (f" CREATE SECRET s3_iceberg (TYPE s3, KEY_ID 'minioadmin', SECRET 'minioadmin', ENDPOINT '127.0.0.1:{S3_PORT}', "
                 "USE_SSL false, URL_STYLE 'path', REGION 'us-east-1');")
    else:
        warehouse = Warehouse(directory=tmp_path / "lake")
    catalogs = [Catalog(warehouse=warehouse) for _ in names]
    cluster = str(uuid.uuid4())
    ports = {name: free_port() for name in names}
    try:
        nodes = [start_node(launcher, cluster_id=cluster, node_name=name, cluster_port=ports[name],
                            peers=[f"http://127.0.0.1:{port}" for other, port in ports.items() if other != name],
                            args=["--memory-limit", "4GiB", "--init-sql-commands", init], env=param.get("env"))
                 for name in names]
        assert eventually(check=lambda: alive_names(nodes[0]) == set(names))
        for node, catalog in zip(nodes, catalogs):
            node.running.admin().execute(sql=catalog.attach_sql())
        yield Lake(admin=nodes[0].running.admin(), warehouse=warehouse, catalogs=catalogs, nodes=nodes)
    finally:
        for catalog in catalogs:
            catalog.close()


def explain(admin, sql):
    return {row["item"]: row["value"] for row in admin.rows(sql="EXPLAIN DISTRIBUTED " + sql)}


def one_node(admin, sql):
    admin.execute(sql="SET hardcharger.distribution='off'")
    rows = admin.rows(sql=sql)
    assert rows
    return rows


def versions(plan: dict, table: str) -> set:
    """The snapshots the plan's parts read `table` at, each as its SQL names it (None: at none)."""
    found = re.findall(rf"ice\.ns\.{table} AS \w+\([^)]*\)(?: AT \(VERSION => (\d+)\))?", json.dumps(plan))
    assert found, plan
    return {version or None for version in found}


def pinned_note(table: str, snapshot: int) -> str:
    return (f"ice.ns.{table}: an Iceberg table, read at snapshot {snapshot} wherever it is read "
            "(the one it was at when the statement was planned)\n")


def shared_out(lake: Lake, sql: str, table: str, expected=None) -> dict:
    """`sql`, forced over the nodes, gives what one node gives (or `expected`), and every part of its plan
    reads `table` at the snapshot the catalog has it at now. Gives the plan."""
    if expected is None:
        expected = one_node(lake.admin, sql)
    snapshot = lake.warehouse.snapshot_id(name=table)
    lake.admin.execute(sql=FORCE)
    plan = explain(lake.admin, sql)
    assert plan["would_distribute"] == "true", plan
    assert pinned_note(table=table, snapshot=snapshot) in plan["placement"], plan
    assert versions(plan=plan, table=table) == {str(snapshot)}, plan
    assert lake.admin.rows(sql=sql) == expected
    return plan


def test_a_table_is_shared_out_by_its_files_at_the_snapshot_the_catalog_has_it_at(lake, tmp_path):
    lake.warehouse.create(name="four", rows=numbers(0, ROWS), files=4)
    asked, other = lake.catalogs
    alone = AGGREGATE.format(source="ice.ns.four")
    expected = one_node(lake.admin, alone)
    assert sum(row["n"] for row in expected) == ROWS and asked.loads and other.loads == []
    plan = shared_out(lake=lake, sql=alone, table="four", expected=expected)
    # Each node has two of the four data files, by their names, and read the table from the catalog itself.
    assert "on every node" in plan["placement"] and 'filename COLLATE "binary" IN' in plan["fragment_sql"], plan
    assert len(set(re.findall(r"ns/four/data/[^']*\.parquet", plan["fragment_sql"]))) == 2, plan
    assert other.loads and set(other.loads) == {"four"}, other.loads
    # In auto, ten thousand rows are not worth the nodes: one node, and nothing to pin.
    lake.admin.execute(sql="SET hardcharger.distribution='auto'")
    assert explain(lake.admin, alone)["would_distribute"] == "false"
    assert lake.admin.rows(sql=alone) == expected

    # Joined to Parquet files and to another Iceberg table: each table at its own snapshot.
    lake.warehouse.create(name="dim", rows=pa.table({"g": pa.array(range(7), type=pa.int64()), "w": pa.array(range(7, 14), type=pa.int64())}))
    files = tmp_path / "files"
    files.mkdir()
    for part in range(4):
        duckdb.connect().execute(f"COPY (SELECT range AS i FROM range({part * 2500}, {(part + 1) * 2500})) TO '{files}/part{part}.parquet' (FORMAT parquet)")
    joined = (f"SELECT d.w, count(*) AS n, sum(f.i) AS s FROM read_parquet('{files}/part*.parquet') f JOIN ice.ns.four t ON f.i = t.i "
              "JOIN ice.ns.dim d ON t.g = d.g GROUP BY d.w ORDER BY d.w")
    plan = shared_out(lake=lake, sql=joined, table="four")
    assert pinned_note(table="dim", snapshot=lake.warehouse.snapshot_id(name="dim")) in plan["placement"], plan
    assert versions(plan=plan, table="dim") == {str(lake.warehouse.snapshot_id(name="dim"))}, plan


@pytest.mark.services
@pytest.mark.parametrize("lake", [{"s3": True}], indirect=True)
def test_a_table_on_object_storage_is_shared_out_at_its_snapshot(lake):
    """A table whose files are in S3: shared out by its files, and a table of one file by row numbers,
    its footer read once and kept, as for a table on a disk."""
    lake.warehouse.create(name="four", rows=numbers(0, ROWS), files=4)
    plan = shared_out(lake=lake, sql=AGGREGATE.format(source="ice.ns.four"), table="four")
    assert len(set(re.findall(r"'s3://ducklake/iceberg-[^']*/ns/four/data/[^']*\.parquet'", plan["fragment_sql"]))) == 2, plan
    lake.warehouse.create(name="one", rows=numbers(0, 400000), properties={"write.parquet.row-group-limit": "50000"})
    exact = EXACT.format(source="ice.ns.one")
    plan = shared_out(lake=lake, sql=exact, table="one")
    assert "file_row_number < 200000" in plan["fragment_sql"] and "file_row_number >= 200000" in plan["fragment_sql"], plan
    again = explain(lake.admin, exact)
    assert "ice.ns.one: 1 file shared out by row numbers cut at 200000 (footers read to plan it: 0, kept from earlier plans: 1)\n" in again["placement"], again
    assert lake.catalogs[1].loads


def test_a_table_of_one_file_is_shared_out_by_row_numbers_and_its_footer_is_read_once(lake):
    lake.warehouse.create(name="one", rows=numbers(0, 400000), properties={"write.parquet.row-group-limit": "50000"})
    alone = AGGREGATE.format(source="ice.ns.one")
    plan = shared_out(lake=lake, sql=alone, table="one")
    assert "file_row_number < 200000" in plan["fragment_sql"] and "file_row_number >= 200000" in plan["fragment_sql"], plan
    # The run after the EXPLAIN had the footer the EXPLAIN read, and so has every plan from now on.
    again = explain(lake.admin, alone)
    assert "ice.ns.one: 1 file shared out by row numbers cut at 200000 (footers read to plan it: 0, kept from earlier plans: 1)\n" in again["placement"], again
    assert lake.admin.rows(sql=EXACT.format(source="ice.ns.one")) == one_node(lake.admin, EXACT.format(source="ice.ns.one"))


def test_delete_files_are_applied_by_the_node_that_reads_the_rows(lake):
    """Positional and equality deletes, under file shares and under row shares: a node's share has the
    rows of its files or its row numbers, less the deleted ones; none is missing, doubled or brought back."""
    warehouse, admin = lake.warehouse, lake.admin
    warehouse.create(name="four", rows=numbers(0, ROWS), files=4)
    warehouse.create(name="one", rows=numbers(0, 400000), properties={"write.parquet.row-group-limit": "50000"})
    for table, rows in (("four", ROWS), ("one", 400000)):
        # Positional deletes, written by this server: every row in ten, in every file and on both sides of a cut.
        admin.execute(sql="SET hardcharger.distribution='off'")
        admin.execute(sql=f"DELETE FROM ice.ns.{table} WHERE i % 10 = 3")
        # Equality deletes, as a streaming writer leaves them: rows of every share, by their value.
        gone = [0, 1, rows // 2 - 1, rows // 2, rows // 2 + 1, rows - 2, rows - 1]
        warehouse.equality_delete(name=table, column="i", values=gone)
        # A row written after them with a deleted value is a new row: the delete is not for it.
        warehouse.table(name=table).append(pa.table({"i": pa.array([1], type=pa.int64()), "g": pa.array([1], type=pa.int64())}))
        kinds = {row["content"] for row in admin.rows(sql=f"SELECT content FROM iceberg_metadata('ice.ns.{table}')")}
        assert {"POSITION_DELETES", "EQUALITY_DELETES"} <= kinds, kinds
        source = f"ice.ns.{table}"
        exact = one_node(admin, EXACT.format(source=source))
        assert exact[0]["n"] == rows - rows // 10 - len(gone) + 1, exact
        plan = shared_out(lake=lake, sql=EXACT.format(source=source), table=table, expected=exact)
        assert ("file_row_number" if table == "one" else 'filename COLLATE "binary" IN') in plan["fragment_sql"], plan
        shared_out(lake=lake, sql=AGGREGATE.format(source=source), table=table)
        # Which rows are left: none of the deleted, and the one written after.
        left = f"SELECT i, count(*) AS n FROM {source} WHERE i % 10 = 3 OR i IN ({', '.join(str(i) for i in gone)}) GROUP BY i ORDER BY i"
        admin.execute(sql=FORCE)
        assert admin.rows(sql=left) == [{"i": 1, "n": 1}]


def commit_overwrite(warehouse: Warehouse, table: str):
    warehouse.table(name=table).overwrite(numbers(ROWS, ROWS + ROWS // 2))
    warehouse.table(name=table).append(numbers(ROWS + ROWS // 2, 2 * ROWS))


def commit_rewrite(warehouse: Warehouse, table: str):
    # As a compaction leaves it: the same rows, in two new files for the four.
    warehouse.table(name=table).overwrite(numbers(0, ROWS // 2))
    warehouse.table(name=table).append(numbers(ROWS // 2, ROWS))


def commit_delete(warehouse: Warehouse, table: str):
    warehouse.table(name=table).delete(delete_filter="g = 3")


# The third node starts its part of a statement on a table hold_fragment_* two seconds after it is asked
# to (a test build's hook): its transaction starts after the other nodes' have.
HELD = {"nodes": 3, "env": {"HARDCHARGER_TEST_HOLD_NODE": "node-c:2000"}}


@pytest.mark.test_hooks
@pytest.mark.parametrize("lake", [HELD], indirect=True)
@pytest.mark.parametrize("commit", [commit_overwrite, commit_rewrite, commit_delete])
def test_a_commit_between_two_nodes_reads_changes_nothing_of_the_answer(lake, commit):
    """Another engine commits to the table after two nodes started their parts of the statement and before
    the third starts its own. Each node reads an Iceberg table as it was when its part's transaction started,
    so unpinned, two would read the table as it was and the third as it is now. All three read the snapshot
    the statement was planned at, and the answer is the one of that snapshot."""
    h.assert_test_hooks()
    warehouse, admin = lake.warehouse, lake.admin
    table = "hold_fragment_t"
    warehouse.create(name=table, rows=numbers(0, ROWS), files=4)
    planned = warehouse.snapshot_id(name=table)
    sql = EXACT.format(source=f"ice.ns.{table}")
    expected = one_node(admin, sql)
    admin.execute(sql=FORCE)
    plan = explain(admin, sql)
    assert plan["would_distribute"] == "true" and pinned_note(table=table, snapshot=planned) in plan["placement"], plan
    # Every node has a share: the third's is its own files, not the rows no other node has.
    assert re.search(pattern=r"node-c'\)\) THEN \(\(CAST\(\(filename COLLATE \"binary\" IN", string=plan["fragment_sql"]), plan
    # When the second node asks its catalog for the table: its part has started, the third's has not.
    at = CommitAt(table=table, commit=lambda: commit(warehouse, table))
    lake.catalogs[1].on_load = at
    lake.catalogs[2].on_load = at
    try:
        assert admin.rows(sql=sql) == expected
    finally:
        lake.catalogs[1].on_load = lake.catalogs[2].on_load = None
    # The commit landed before the third node asked for the table, and has changed what the table is now.
    assert at.done and lake.catalogs[1].answered[-1][1] != planned and lake.catalogs[2] in at.after, at.after
    assert warehouse.snapshot_id(name=table) != planned
    after = one_node(admin, sql)
    assert (after == expected) == (commit is commit_rewrite), after
    shared_out(lake=lake, sql=sql, table=table, expected=after)


def test_a_commit_while_a_statement_is_planned_gives_it_the_table_as_it_was_when_it_started(lake):
    """Another engine commits to the table each time the asking node asks its catalog for the table in turn,
    while the statement is planned. One node reads the table as it was when its transaction started, and so
    does the statement on the nodes, whenever the commit lands: its plan pins the snapshot the table was at
    then, not the one the catalog has it at when asked."""
    warehouse, admin = lake.warehouse, lake.admin
    asked = lake.catalogs[0]
    for load in range(1, 16):
        table = f"p{load}"
        warehouse.create(name=table, rows=numbers(0, ROWS), files=4)
        sql = EXACT.format(source=f"ice.ns.{table}")
        expected = one_node(admin, sql)
        admin.execute(sql=FORCE)
        at = CommitAt(table=table, commit=lambda table=table: commit_overwrite(warehouse, table), load=load)
        asked.on_load = at
        try:
            assert admin.rows(sql=sql) == expected, load
        finally:
            asked.on_load = None
        if not at.done:
            # The statement asks for the table fewer times than this: every point of it was tried.
            assert at.loads < load and load > 2, load
            break
        assert one_node(admin, sql) != expected
    else:
        pytest.fail("the statement asked the catalog for the table more often than this test commits")


def test_a_table_rolled_back_is_read_at_the_snapshot_it_was_rolled_back_to(lake):
    warehouse = lake.warehouse
    warehouse.create(name="four", rows=numbers(0, ROWS), files=4)
    snapshots = [snapshot.snapshot_id for snapshot in warehouse.table(name="four").snapshots()]
    assert len(snapshots) == 4
    sql = EXACT.format(source="ice.ns.four")
    # Rolled back by this server, and then further by another engine: each time the table's newest
    # snapshot is not its current one.
    for back, by_server in ((2, True), (1, False)):
        if by_server:
            lake.admin.execute(sql="SET hardcharger.distribution='off'")
            lake.admin.execute(sql=f"CALL iceberg_rollback_to_snapshot('ice.ns.four', {snapshots[back]})")
        else:
            warehouse.rollback(name="four", snapshot_id=snapshots[back])
        assert warehouse.snapshot_id(name="four") == snapshots[back] != snapshots[-1]
        assert max(warehouse.table(name="four").snapshots(), key=lambda snapshot: snapshot.sequence_number).snapshot_id == snapshots[-1]
        expected = one_node(lake.admin, sql)
        assert expected[0]["n"] == (back + 1) * ROWS // 4
        plan = shared_out(lake=lake, sql=sql, table="four", expected=expected)
        assert str(snapshots[-1]) not in json.dumps(plan), plan


def test_a_version_the_statement_names_is_read_by_every_node_and_a_time_by_the_asking_node(lake, tmp_path):
    warehouse, admin = lake.warehouse, lake.admin
    warehouse.create(name="four", rows=numbers(0, ROWS), files=4)
    asked, other = lake.catalogs
    second = warehouse.table(name="four").snapshots()[1].snapshot_id
    at_version = AGGREGATE.format(source=f"ice.ns.four AT (VERSION => {second})")
    expected = one_node(admin, at_version)
    assert sum(row["n"] for row in expected) == ROWS // 2
    admin.execute(sql=FORCE)
    plan = explain(admin, at_version)
    assert plan["would_distribute"] == "true", plan
    assert "ice.ns.four: an Iceberg table, read at the version the statement names\n" in plan["placement"], plan
    assert versions(plan=plan, table="four") == {str(object=second)} and 'filename COLLATE "binary" IN' in plan["fragment_sql"], plan
    assert admin.rows(sql=at_version) == expected
    assert other.loads

    # At a time, each node would look the snapshot up itself: the asking node reads the table.
    other.loads.clear()
    at_time = AGGREGATE.format(source="ice.ns.four AT (TIMESTAMP => now())")
    expected = one_node(admin, at_time)
    admin.execute(sql=FORCE)
    plan = explain(admin, at_time)
    assert plan["would_distribute"] == "false", plan
    reason = "an Iceberg table read AT a TIMESTAMP is read by the node that is asked: ice.ns.four"
    assert plan["reason"] == f"nothing in it can be shared out over the nodes ({reason})", plan
    with pytest.raises(Exception, match=re.escape(reason)):
        admin.rows(sql=at_time)
    admin.execute(sql="SET hardcharger.distribution='auto'")
    assert admin.rows(sql=at_time) == expected
    # Joined to files that are shared out, the statement runs on both nodes; the table's rows are read
    # once, by the asking node, and sent to the others' parts.
    files = tmp_path / "files"
    files.mkdir()
    for part in range(4):
        duckdb.connect().execute(f"COPY (SELECT range AS i FROM range({part * 2500}, {(part + 1) * 2500})) TO '{files}/part{part}.parquet' (FORMAT parquet)")
    joined = (f"SELECT t.g, count(*) AS n, sum(f.i) AS s FROM read_parquet('{files}/part*.parquet') f "
              "JOIN ice.ns.four t AT (TIMESTAMP => now()) ON f.i = t.i GROUP BY t.g ORDER BY t.g")
    expected = one_node(admin, joined)
    admin.execute(sql=FORCE)
    plan = explain(admin, joined)
    assert plan["would_distribute"] == "true" and "on every node" in plan["placement"], plan
    assert "ice.ns.four: an Iceberg table read AT a TIMESTAMP, by the asking node\n" in plan["placement"], plan
    assert "ns/four/data" not in json.dumps(plan), plan
    assert admin.rows(sql=joined) == expected
    assert other.loads == [], other.loads


CHANGED_SINCE = ("the columns of Iceberg table ice.ns.{table} were changed after its current snapshot was written, "
                 "and the nodes would read them as the snapshot has them")
CHANGED_MEANWHILE = ("the columns of Iceberg table ice.ns.{table} are not those of its snapshot the nodes would read "
                     "(they were changed after it was written)")


def drop_first_column(warehouse: Warehouse, table: str):
    with warehouse.lock:
        with warehouse.table(name=table).update_schema(allow_incompatible_changes=True) as update:
            update.delete_column(path="i")


def test_a_table_whose_columns_were_changed_after_its_snapshot_runs_on_one_node(lake):
    """A read AT a snapshot gives the columns the table had when the snapshot was written. A table whose
    columns were changed since, with nothing written, is not given to the nodes that way: one node reads it,
    with the columns it has now. The next commit to it writes a snapshot with those, and it is shared out again."""
    warehouse, admin = lake.warehouse, lake.admin
    warehouse.create(name="four", rows=numbers(0, ROWS), files=4)
    shared_out(lake=lake, sql=AGGREGATE.format(source="ice.ns.four"), table="four")
    snapshot = warehouse.snapshot_id(name="four")

    def on_one_node(sql, table="four"):
        expected = one_node(admin, sql)
        admin.execute(sql=FORCE)
        plan = explain(admin, sql)
        assert plan["would_distribute"] == "false" and plan["reason"] == CHANGED_SINCE.format(table=table), plan
        with pytest.raises(Exception, match=re.escape(CHANGED_SINCE.format(table=table))):
            admin.rows(sql=sql)
        admin.execute(sql="SET hardcharger.distribution='auto'")
        assert admin.rows(sql=sql) == expected
        return expected

    # A column dropped and one of its name and type added: the same columns to look at, and another
    # column all the same (the rows written before have no value of it).
    warehouse.create(name="again", rows=numbers(0, ROWS), files=4)
    with warehouse.lock:
        with warehouse.table(name="again").update_schema(allow_incompatible_changes=True) as update:
            update.delete_column(path="g")
        with warehouse.table(name="again").update_schema() as update:
            update.add_column(path="g", field_type=LongType())
    assert on_one_node(AGGREGATE.format(source="ice.ns.again"), table="again") == [{"g": None, "n": ROWS, "s": sum(range(ROWS))}]

    with warehouse.lock:
        with warehouse.table(name="four").update_schema() as update:
            update.add_column(path="x", field_type=LongType())
    assert warehouse.snapshot_id(name="four") == snapshot
    added = on_one_node("SELECT g, count(*) AS n, sum(i) AS s, count(x) AS x FROM ice.ns.four GROUP BY g ORDER BY g")
    assert sum(row["n"] for row in added) == ROWS and {row["x"] for row in added} == {0}
    # The first column dropped: the snapshot's second column is now the table's first.
    drop_first_column(warehouse=warehouse, table="four")
    assert warehouse.snapshot_id(name="four") == snapshot
    counted = "SELECT g, count(*) AS n, count(x) AS x FROM ice.ns.four GROUP BY g ORDER BY g"
    dropped = on_one_node(counted)
    assert [row["g"] for row in dropped] == list(range(7)) and sum(row["n"] for row in dropped) == ROWS
    # A row written with the columns of now: a snapshot the nodes can read.
    warehouse.table(name="four").append(pa.table({"g": pa.array([3], type=pa.int64()), "x": pa.array([5], type=pa.int64())}))
    assert sum(row["x"] for row in one_node(admin, counted)) == 1
    shared_out(lake=lake, sql=counted, table="four")


class ChangeAt:
    """Changes a table's columns when a catalog server is asked for it the `load`th time."""

    def __init__(self, table: str, load: int, change):
        self.table, self.load, self.change, self.loads, self.changed = table, load, change, 0, False

    def before(self, catalog, name: str):
        if name == self.table:
            self.loads += 1
            if self.loads == self.load:
                self.change()
                self.changed = True

    def read(self, catalog, name: str):
        pass


def test_columns_changed_while_a_statement_is_planned_never_give_it_other_columns_rows(lake):
    """The table's first column is dropped at each point of a statement's planning in turn (each time the
    asking node asks the catalog for the table), and once it runs. Whenever it lands, the statement gives
    the right rows or says that the columns changed: its nodes never read one column for another."""
    warehouse, admin = lake.warehouse, lake.admin
    asked = lake.catalogs[0]
    reasons = {}
    for load in range(1, 13):
        table = f"t{load}"
        warehouse.create(name=table, rows=numbers(0, ROWS), files=4)
        sql = f"SELECT g, count(*) AS n FROM ice.ns.{table} GROUP BY g ORDER BY g"
        expected = one_node(admin, sql)
        assert [row["g"] for row in expected] == list(range(7))
        admin.execute(sql=FORCE)
        change = ChangeAt(table=table, load=load, change=lambda table=table: drop_first_column(warehouse=warehouse, table=table))
        asked.on_load = change
        try:
            assert admin.rows(sql=sql) == expected
            reasons[load] = None
        except Exception as error:  # noqa: BLE001
            reasons[load] = next((text for text in (CHANGED_SINCE, CHANGED_MEANWHILE) if text.format(table=table) in str(error)), None)
            assert reasons[load], error
        finally:
            asked.on_load = None
        if not change.changed:
            # The statement asks for the table fewer times than this: every point of it was tried.
            assert reasons[load] is None and change.loads < load
            break
    else:
        pytest.fail("the statement asked the catalog for the table more often than this test changes it")
    # The change landed before the snapshot was asked for, after it and before the last plan, and after
    # the plan (when the nodes read the snapshot's own columns, which the plan has).
    assert set(reasons.values()) == {CHANGED_SINCE, CHANGED_MEANWHILE, None}, reasons
    assert [load for load, reason in reasons.items() if reason is None and load < max(reasons)], reasons


def test_a_table_without_a_snapshot_or_whose_catalog_does_not_answer_runs_on_one_node(lake):
    warehouse, admin = lake.warehouse, lake.admin
    warehouse.create(name="four", rows=numbers(0, ROWS), files=4)
    with warehouse.lock:
        warehouse.catalog.create_table("ns.empty", schema=numbers(0, 1).schema)
    joined = "SELECT count(*) AS n, count(e.i) AS e FROM ice.ns.four f LEFT JOIN ice.ns.empty e ON f.i = e.i"
    expected = one_node(admin, joined)
    assert expected == [{"n": ROWS, "e": 0}]
    admin.execute(sql=FORCE)
    plan = explain(admin, joined)
    assert plan["would_distribute"] == "false" and plan["reason"] == "Iceberg table ice.ns.empty has no snapshot to pin for the nodes", plan
    admin.execute(sql="SET hardcharger.distribution='auto'")
    assert admin.rows(sql=joined) == expected


@pytest.mark.test_hooks
@pytest.mark.parametrize("lake", [{"env": h.PLAN_AS_LARGE}], indirect=True)
def test_auto_shares_an_iceberg_table_out_when_it_is_worth_the_nodes(lake):
    """Planned as data a thousand times larger, a hundred thousand rows in four files are worth sharing out
    in auto (as Parquet files of the same rows are): at the table's snapshot, as when forced."""
    h.assert_test_hooks()
    lake.warehouse.create(name="four", rows=numbers(0, 10 * ROWS), files=4)
    sql = AGGREGATE.format(source="ice.ns.four")
    expected = one_node(lake.admin, sql)
    snapshot = lake.warehouse.snapshot_id(name="four")
    lake.admin.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=-1")
    plan = explain(lake.admin, sql)
    assert plan["would_distribute"] == "true" and "on every node" in plan["placement"], plan
    assert pinned_note(table="four", snapshot=snapshot) in plan["placement"] and versions(plan=plan, table="four") == {str(snapshot)}, plan
    assert lake.admin.rows(sql=sql) == expected
    assert lake.catalogs[1].loads


def test_a_write_to_an_iceberg_table_is_the_asking_nodes(lake):
    """INSERT, UPDATE and DELETE on an Iceberg table run on the node that is asked, which commits each
    once: in auto, whatever the statement reads. Forced over the nodes they are refused, with the reason."""
    warehouse, admin = lake.warehouse, lake.admin
    asked, other = lake.catalogs
    warehouse.create(name="four", rows=numbers(0, ROWS), files=4)
    warehouse.create(name="sink", rows=numbers(0, 1))
    writes = ["INSERT INTO ice.ns.sink SELECT i + 100000, g FROM ice.ns.four WHERE g = 3",
              "UPDATE ice.ns.sink SET g = 30 WHERE i % 2 = 0 AND i >= 100000",
              "DELETE FROM ice.ns.sink WHERE i % 5 = 0 AND i >= 100000"]
    admin.execute(sql=FORCE)
    for write in writes:
        with pytest.raises(Exception, match=f"this {write.split()[0]} can't be distributed: the target is not a DuckLake table"):
            admin.execute(sql=write)
    assert asked.commits == [] and other.commits == []
    admin.execute(sql="SET hardcharger.distribution='auto'")
    for write in writes:
        admin.execute(sql=write)
    assert asked.commits == ["sink"] * 3 and other.commits == [], (asked.commits, other.commits)
    # As PyIceberg reads the table, and as the other node does.
    table = warehouse.table(name="sink").scan().to_arrow()
    wanted = sorted((i + 100000, 30 if i % 2 == 0 else 3) for i in range(ROWS) if i % 7 == 3 and i % 5 != 0)
    assert sorted(zip(table["i"].to_pylist(), table["g"].to_pylist())) == [(0, 0), *wanted]
    read = lake.nodes[1].running.admin().rows(sql="SELECT i, g FROM ice.ns.sink ORDER BY i")
    assert [(row["i"], row["g"]) for row in read] == [(0, 0), *wanted]
    assert asked.unknown == [] and other.unknown == []


@pytest.mark.services
def test_a_user_reads_an_iceberg_table_on_the_cluster_only_with_the_right_to(launcher, pg_store, tmp_path):
    """The nodes' parts run as the caller: a user with SELECT on the table gets on the cluster what one node
    gives them, and a user without is refused by every node as one node refuses them, with nothing of the
    table in the refusal. The snapshot is the server's own question to the catalog: it needs no right of the
    caller's to the catalog's functions."""
    warehouse = Warehouse(directory=tmp_path / "lake")
    warehouse.create(name="four", rows=numbers(0, ROWS), files=4)
    catalog = Catalog(warehouse=warehouse)
    extensions = tmp_path / "extensions"
    init = f"SET threads = 4; SET extension_directory = '{extensions}'; INSTALL iceberg; INSTALL avro; LOAD iceberg;"
    cluster = str(uuid.uuid4())
    env = rbac_env(store_uri=pg_store.new_database())
    ports = {"node-a": free_port(), "node-b": free_port()}
    try:
        nodes = [start_node(launcher, cluster_id=cluster, node_name=name, cluster_port=ports[name],
                            peers=[f"http://127.0.0.1:{port}" for other, port in ports.items() if other != name],
                            args=["--memory-limit", "4GiB", "--init-sql-commands", init], env=env)
                 for name in ports]
        assert eventually(check=lambda: alive_names(nodes[0]) == alive_names(nodes[1]) == set(ports), timeout=30)
        for node in nodes:
            session = node.running.admin()
            # The cluster replays an ATTACH to the other nodes too: whichever comes first attaches it.
            try:
                session.execute(sql=catalog.attach_sql().replace("ATTACH ", "ATTACH IF NOT EXISTS "))
            except Exception as error:  # noqa: BLE001
                assert "already exists" in str(error), error
            assert eventually(check=lambda: session.scalar(sql="SELECT count(*) FROM duckdb_databases() WHERE database_name = 'ice'") == 1)
        admin = nodes[0].running.admin()
        for sql in ["CREATE ROLE readers", "CREATE USER pat", "CREATE USER vic", "GRANT readers TO USER pat",
                    "GRANT SELECT ON ice.ns.four TO readers"]:
            admin.execute(sql=sql)
        sql = AGGREGATE.format(source="ice.ns.four")
        expected = one_node(admin, sql)
        snapshot = warehouse.snapshot_id(name="four")

        def known_everywhere() -> bool:
            # The store's users and grants reach the other node with its next look at the store.
            try:
                return all(one_node(node.running.client(token=mint(user="pat")).new_session(), sql) == expected for node in nodes)
            except Exception:  # noqa: BLE001
                return False

        assert eventually(check=known_everywhere, timeout=30)
        for node in nodes:
            pat = node.running.client(token=mint(user="pat")).new_session()
            assert one_node(pat, sql) == expected
            pat.execute(sql=FORCE)
            plan = explain(pat, sql)
            assert plan["would_distribute"] == "true" and pinned_note(table="four", snapshot=snapshot) in plan["placement"], plan
            assert pat.rows(sql=sql) == expected
            # The catalog's functions are not pat's to call; the plan above did not need them to be.
            with pytest.raises(Exception, match="(?i)permission|privilege|not allowed|denied"):
                pat.rows(sql="SELECT snapshot_id FROM iceberg_snapshots('ice.ns.four')")
            vic = node.running.client(token=mint(user="vic")).new_session()
            refusals = []
            for mode in ("off", "auto", "force"):
                vic.execute(sql=f"SET hardcharger.distribution='{mode}'")
                for statement in (sql, "EXPLAIN DISTRIBUTED " + sql):
                    with pytest.raises(Exception) as refused:
                        vic.rows(sql=statement)
                    refusals.append(re.sub(r'"request_id":"[^"]*"', "", str(refused.value)))
            # One refusal, whatever the mode: and no snapshot, file or value of the table in it.
            assert len(set(refusals)) == 1, refusals
            assert str(snapshot) not in refusals[0] and "parquet" not in refusals[0] and "metadata" not in refusals[0], refusals[0]
    finally:
        catalog.close()
