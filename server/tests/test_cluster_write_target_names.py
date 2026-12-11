"""The table a distributed write goes into is the one DuckDB's binder resolves its name to.

INSERT INTO ... SELECT, CREATE TABLE ... AS SELECT, UPDATE, DELETE and MERGE name their target
in any spelling DuckDB takes: `t` under `USE lake`, `lake.t` (catalog.table), `lake.main.t`,
`main.t` under `USE lake`, quoted and in any case, and `lake.t` with a schema named `lake` in the
lake. Each is planned across the nodes into the very table one node's run writes, and gives the
same rows; a name DuckDB refuses as ambiguous gets DuckDB's own error in every mode. With no
cluster at all (a single server), the same statements run as they always did.

Two nodes share one DuckLake (metadata in the test PostgreSQL, files on this machine). Needs the
docker-compose PostgreSQL (`services`).
"""

import pytest

import cluster_harness as h
from chargewire_client import ChargewireError
from test_cluster_writes_acid import Lake, open_lake, rows_affected

pytestmark = [pytest.mark.services]

SRC_FILES, SRC_ROWS = 6, 20_000
COLUMNS = "i, g, k"


@pytest.fixture(scope="module")
def lake(module_launcher, pg_store, tmp_path_factory):
    tmp = tmp_path_factory.mktemp("targetnames")
    cluster = open_lake(module_launcher, pg_store, tmp, extra_env=h.PLAN_AS_LARGE, count=2)
    admin = cluster.coordinator.running.admin()
    admin.execute(sql="SET hardcharger.distribution = 'off'")
    admin.execute(sql="CREATE TABLE lake.main.src (i BIGINT, g INTEGER, k VARCHAR)")
    for f in range(SRC_FILES):  # six files: shared out between the two nodes
        admin.execute(sql=f"INSERT INTO lake.main.src SELECT range, range % 7, 'k' || (range % 13) "
                          f"FROM range({f * SRC_ROWS}, {(f + 1) * SRC_ROWS})")
    yield Lake(cluster, tmp)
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


def fingerprint(session, table: str) -> dict:
    """The rows of lake.main.<table> (stored name), order-independent."""
    rows, _, _ = h.run(session, f'SELECT {COLUMNS} FROM lake.main."{table}"')
    return h.checksums(rows)


def explain(session, sql: str) -> dict:
    return {r["item"]: r["value"] for r in session.rows(sql=f"EXPLAIN DISTRIBUTED {sql}")}


def stored_tables(session, stem: str) -> list:
    """The lake's tables whose stored name starts with `stem`, any case."""
    return sorted(r["table_name"] for r in session.rows(
        sql=f"SELECT table_name FROM duckdb_tables() WHERE database_name = 'lake' AND schema_name = 'main' "
            f"AND lower(table_name) LIKE lower('{stem}%')"))


# (id, session setup, the name as written: {t} is the table's name as written)
SPELLINGS = [
    ("bare-under-use-lake", ["USE lake"], "{t}"),
    ("catalog.table", [], "lake.{t}"),
    ("catalog.schema.table", [], "lake.main.{t}"),
    ("schema.table-under-use-lake", ["USE lake"], "main.{t}"),
    ("quoted-catalog.table", [], '"lake".{t}'),
    ("quoted-everything", [], '"lake"."main".{t}'),
    ("upper-case-catalog.table", [], "LAKE.{t}"),
]


def session_with(lake, setup: list, mode: str):
    s = lake.session()
    for sql in setup:
        s.execute(sql=sql)
    lake.mode(s, mode)
    return s


@pytest.mark.parametrize("setup,written", [pytest.param(s, w, id=i) for i, s, w in SPELLINGS])
def test_a_ctas_and_an_insert_go_where_one_node_puts_them(lake, setup, written):
    """CREATE TABLE <name> AS SELECT and INSERT INTO <name> SELECT, under force and under auto, are
    planned across both nodes for every spelling of the lake table's name, and leave the table
    one node's run leaves its twin."""
    one = session_with(lake, setup, "off")
    stem = lake.name("tn")
    names = {mode: f"{stem}_{mode}" for mode in ("off", "force", "auto")}
    ctas = "CREATE TABLE {name} AS SELECT " + COLUMNS + " FROM lake.main.src WHERE i % 3 = 0"
    insert = "INSERT INTO {name} SELECT " + COLUMNS + " FROM lake.main.src WHERE i % 3 = 1"
    try:
        # One node's run: where the rows go, and what they are.
        one.execute(sql=ctas.format(name=written.format(t=names["off"])))
        one.execute(sql=insert.format(name=written.format(t=names["off"])))
        assert stored_tables(one, names["off"]) == [names["off"]]
        expected = fingerprint(one, names["off"])
        assert expected["rows"] == SRC_ROWS * SRC_FILES * 2 // 3

        for mode in ("force", "auto"):
            s = session_with(lake, setup, mode)
            name = written.format(t=names[mode])
            # Planned across the nodes (under force: auto may find one node cheaper for this little data).
            lake.mode(s, "force")
            plan = explain(s, ctas.format(name=name))
            assert plan["eligible"] == "true", (mode, name, plan)
            lake.mode(s, mode)
            made = s.execute(sql=ctas.format(name=name))
            lake.mode(s, "force")
            plan = explain(s, insert.format(name=name))
            assert plan["eligible"] == "true", (mode, name, plan)
            lake.mode(s, mode)
            added = s.execute(sql=insert.format(name=name))
            assert rows_affected(added) == SRC_ROWS * SRC_FILES // 3, added
            if mode == "force":
                assert distributed_nodes(made) == {"node-a", "node-b"}, made.get("distribution")
                assert distributed_nodes(added) == {"node-a", "node-b"}, added.get("distribution")
            assert stored_tables(one, names[mode]) == [names[mode]], mode
            got = fingerprint(one, names[mode])
            assert (got["rows"], got["sha256"]) == (expected["rows"], expected["sha256"]), mode
    finally:
        cleanup = lake.session()
        lake.mode(cleanup, "off")
        for name in names.values():
            cleanup.execute(sql=f'DROP TABLE IF EXISTS lake.main."{name}"')


@pytest.mark.parametrize("setup,written", [pytest.param(s, w, id=i) for i, s, w in SPELLINGS])
def test_an_update_a_delete_and_a_merge_go_where_one_node_puts_them(lake, setup, written):
    """UPDATE <name>, DELETE FROM <name> and MERGE INTO <name> under force, for every spelling:
    planned across both nodes, changing the table one node's run changes in its twin."""
    admin = lake.session()
    lake.mode(admin, "off")
    stem = lake.name("ud")
    t, twin = f"{stem}_dist", f"{stem}_one"
    try:
        for name in (t, twin):
            admin.execute(sql=f"CREATE TABLE lake.main.{name} AS SELECT {COLUMNS} FROM lake.main.src LIMIT 0")
            for f in range(SRC_FILES):
                admin.execute(sql=f"INSERT INTO lake.main.{name} SELECT {COLUMNS} FROM lake.main.src WHERE i % {SRC_FILES} = {f}")
        update = "UPDATE {name} SET k = k || '!' WHERE i % 5 = 0"
        delete = "DELETE FROM {name} WHERE i % 3 = 0"
        merge = ("MERGE INTO {name} AS tt USING (SELECT i, k FROM lake.main.src WHERE i % 7 = 0) AS s ON tt.i = s.i "
                 "WHEN MATCHED THEN UPDATE SET k = s.k || '?'")
        one = session_with(lake, setup, "off")
        for sql in (update, delete, merge):
            one.execute(sql=sql.format(name=written.format(t=twin)))
        s = session_with(lake, setup, "force")
        for sql in (update, delete, merge):
            plan = explain(s, sql.format(name=written.format(t=t)))
            assert plan["eligible"] == "true", (sql, plan)
            doc = s.execute(sql=sql.format(name=written.format(t=t)))
            assert distributed_nodes(doc) == {"node-a", "node-b"}, doc.get("distribution")
        got, expected = fingerprint(admin, t), fingerprint(admin, twin)
        assert (got["rows"], got["sha256"]) == (expected["rows"], expected["sha256"])
    finally:
        for name in (t, twin):
            admin.execute(sql=f"DROP TABLE IF EXISTS lake.main.{name}")


def test_mixed_case_names_resolve_to_the_stored_name(lake):
    """A table stored as "Mixed_..." written unquoted in another case (lake.MIXED_...) is the stored
    table; a CTAS of a quoted mixed-case name makes that name, as one node does."""
    admin = lake.session()
    lake.mode(admin, "off")
    stored = lake.name("Mixed")
    made = lake.name("Made")
    try:
        admin.execute(sql=f'CREATE TABLE lake.main."{stored}" AS SELECT {COLUMNS} FROM lake.main.src LIMIT 0')
        s = lake.session()
        lake.mode(s, "force")
        doc = s.execute(sql=f"INSERT INTO lake.{stored.upper()} SELECT {COLUMNS} FROM lake.main.src WHERE i % 2 = 0")
        assert distributed_nodes(doc) == {"node-a", "node-b"}, doc.get("distribution")
        doc = s.execute(sql=f'CREATE TABLE "lake"."{made}" AS SELECT {COLUMNS} FROM lake.main.src WHERE i % 2 = 1')
        assert distributed_nodes(doc) == {"node-a", "node-b"}, doc.get("distribution")
        assert stored_tables(admin, stored) == [stored]
        assert stored_tables(admin, made) == [made]
        total = SRC_ROWS * SRC_FILES
        assert admin.scalar(sql=f'SELECT count(*) FROM lake.main."{stored}"') == total // 2
        assert admin.scalar(sql=f'SELECT count(*) FROM lake.main."{made}"') == total // 2
    finally:
        for name in (stored, made):
            admin.execute(sql=f'DROP TABLE IF EXISTS lake.main."{name}"')


def test_a_local_table_written_as_schema_table_is_not_taken_for_the_lake(lake):
    """`main.t` with the node's own catalog current is the node's own table, not the lake's: it
    runs on one node, and force says it is not in a DuckLake."""
    s = lake.session()
    lake.mode(s, "off")
    t = lake.name("local")
    s.execute(sql=f"CREATE TABLE main.{t} (i BIGINT, g INTEGER, k VARCHAR)")
    try:
        lake.mode(s, "force")
        for sql in (f"INSERT INTO main.{t} SELECT {COLUMNS} FROM lake.main.src",
                    f"CREATE TABLE main.{t}_made AS SELECT {COLUMNS} FROM lake.main.src"):
            problem = s.error(sql=sql)
            assert "can't be distributed" in problem["detail"] and "DuckLake" in problem["detail"], (sql, problem)
        lake.mode(s, "auto")
        assert rows_affected(s.execute(sql=f"INSERT INTO main.{t} SELECT {COLUMNS} FROM lake.main.src")) == SRC_ROWS * SRC_FILES
        assert s.scalar(sql=f"SELECT count(*) FROM main.{t}") == SRC_ROWS * SRC_FILES
    finally:
        lake.mode(s, "off")
        s.execute(sql=f"DROP TABLE IF EXISTS main.{t}")
        s.execute(sql=f"DROP TABLE IF EXISTS main.{t}_made")


@pytest.mark.parametrize("setup", [pytest.param(["USE lake"], id="use-lake"), pytest.param([], id="own-catalog")])
def test_a_schema_named_like_the_catalog_resolves_as_on_one_node(lake, setup):
    """With a schema named `lake` inside the lake, `lake.t` could name the catalog's main.t or the
    schema lake.t. Without `USE lake` DuckDB takes the catalog; under `USE lake` it refuses the name as
    ambiguous. Every distribution mode does what one node does: the same table, or the same error."""
    admin = lake.session()
    lake.mode(admin, "off")
    admin.execute(sql="CREATE SCHEMA IF NOT EXISTS lake.lake")
    stem = lake.name("amb")
    landed = {}
    try:
        for mode in ("off", "force", "auto"):
            t = f"{stem}_{mode}"
            for schema in ("main", "lake"):
                admin.execute(sql=f"CREATE TABLE lake.{schema}.{t} AS SELECT {COLUMNS} FROM lake.main.src LIMIT 0")
            s = session_with(lake, setup, mode)
            outcome = {}
            for kind, sql in (("insert", f"INSERT INTO lake.{t} SELECT {COLUMNS} FROM lake.main.src WHERE i % 2 = 0"),
                              ("ctas", f"CREATE TABLE lake.{t}_new AS SELECT {COLUMNS} FROM lake.main.src WHERE i % 2 = 1")):
                try:
                    doc = s.execute(sql=sql)
                except ChargewireError as error:  # DuckDB's own refusal (an ambiguous name), as one node gives it
                    outcome[kind] = {"error": str(error).split('"request_id"')[0]}
                    continue
                if mode == "force":
                    assert distributed_nodes(doc) == {"node-a", "node-b"}, (kind, doc.get("distribution"))
                outcome[kind] = {"distributed": mode == "force"}
            outcome["rows"] = {schema: admin.scalar(sql=f"SELECT count(*) FROM lake.{schema}.{t}") for schema in ("main", "lake")}
            outcome["made_in"] = sorted(r["schema_name"] for r in admin.rows(
                sql=f"SELECT schema_name FROM duckdb_tables() WHERE database_name = 'lake' AND table_name = '{t}_new'"))
            landed[mode] = outcome
        for mode in ("force", "auto"):
            for key in ("rows", "made_in"):
                assert landed[mode][key] == landed["off"][key], (mode, key, landed)
            for kind in ("insert", "ctas"):
                assert ("error" in landed[mode][kind]) == ("error" in landed["off"][kind]), (mode, kind, landed)
                if "error" in landed["off"][kind]:
                    assert landed[mode][kind]["error"] == landed["off"][kind]["error"], (mode, kind, landed)
        if setup:  # USE lake: DuckDB finds `lake` both a catalog and a schema of the current catalog
            assert all("Ambiguous reference" in landed["off"][kind]["error"] for kind in ("insert", "ctas")), landed
        else:  # the node's own catalog current: `lake` is the catalog, the table lake.main's
            assert landed["off"]["rows"] == {"main": SRC_ROWS * SRC_FILES // 2, "lake": 0}, landed
            assert landed["off"]["made_in"] == ["main"], landed
    finally:
        for mode in ("off", "force", "auto"):
            for schema in ("main", "lake"):
                admin.execute(sql=f"DROP TABLE IF EXISTS lake.{schema}.{stem}_{mode}")
                admin.execute(sql=f"DROP TABLE IF EXISTS lake.{schema}.{stem}_{mode}_new")
        admin.execute(sql="DROP SCHEMA IF EXISTS lake.lake")


@pytest.mark.parametrize("mode", ["auto", "force"])
def test_a_single_server_writes_a_catalog_table_name(launcher, tmp_path, mode):
    """No cluster: CREATE TABLE lake.t AS and INSERT INTO lake.t (catalog.table) run as they did
    before clusters, in the default mode and under force."""
    running = launcher.start()
    s = running.admin()
    s.execute(sql=f"ATTACH 'ducklake:{tmp_path / 'single.ducklake'}' AS lake (DATA_PATH '{tmp_path / 'single-data'}/')")
    s.execute(sql=f"SET hardcharger.distribution = '{mode}'")
    s.execute(sql="CREATE TABLE lake.t AS SELECT range AS i FROM range(10)")
    assert rows_affected(s.execute(sql="INSERT INTO lake.t SELECT range AS i FROM range(10, 15)")) == 5
    s.execute(sql="USE lake")
    s.execute(sql="CREATE TABLE main.u AS SELECT * FROM t")
    assert s.scalar(sql="SELECT count(*) FROM lake.main.t") == 15
    assert s.scalar(sql="SELECT count(*) FROM lake.main.u") == 15

