"""Who creates objects where, when servers share one access-control store (README, "Servers
sharing one access-control store").

A server alone on its store works as before: users create objects in its own catalogs (its
database, in memory or a file; temp; an attached DuckDB, SQLite, PostgreSQL or MySQL
database), whether the store is its own DuckDB file or a PostgreSQL database. While several
servers run on one store (or the server is a cluster node), only the administrator creates,
replaces or renames objects in a server's own catalogs and in network databases; users create
theirs in shared catalogs (DuckLake, Iceberg) and in temp. What users made in a server's own
catalogs while it ran alone stays theirs: its owner and the roles granted it keep using it."""

import pathlib
import time
import uuid

import psycopg
import pytest

from conftest import TIMEOUT_SCALE
from rbac import rbac_env
from test_rbac_name_holders import holders
from test_rbac_shared_store_names import RULE, attempt, grants, refused_by_rule, session, synced

USERS = ["CREATE USER bob", "CREATE USER carol", "CREATE USER mallory", "CREATE ROLE makers", "CREATE ROLE readers",
         "GRANT makers TO USER bob", "GRANT makers TO USER mallory", "GRANT readers TO USER carol"]
MAKERS_IN_S = ["GRANT USAGE ON SCHEMA s TO makers", "GRANT USAGE ON SCHEMA s TO readers",
               "GRANT CREATE TABLE, CREATE VIEW, CREATE MACRO, DROP MACRO, CREATE TYPE, DROP TYPE, CREATE SEQUENCE, "
               "ALTER TABLE, DROP TABLE ON SCHEMA s TO makers",
               "GRANT CREATE SCHEMA ON CATALOG memory TO makers"]
# What a user makes in a server's own catalog, one statement each (made in schema s).
CREATES = ["CREATE TABLE memory.s.t1 (x INTEGER)",
           "CREATE TABLE memory.s.t2 AS SELECT 1 AS x",
           "CREATE OR REPLACE TABLE memory.s.t3 (x INTEGER)",
           "CREATE VIEW memory.s.v1 AS SELECT 1 AS x",
           "CREATE MACRO memory.s.m1(x) AS x + 1",
           "CREATE TYPE memory.s.e1 AS ENUM ('a', 'b')",
           "CREATE SEQUENCE memory.s.q1",
           "CREATE SCHEMA memory.s2"]


def setup_server(admin):
    admin.execute(sql="CREATE SCHEMA IF NOT EXISTS s")
    for sql in USERS + MAKERS_IN_S:
        admin.execute(sql=sql)


def bobs_objects(server):
    """bob's table (with a row, SELECT to readers), view and macro in s."""
    bob = session(server, "bob")
    bob.execute(sql="CREATE TABLE memory.s.t AS SELECT 'bob row' AS x")
    bob.execute(sql="GRANT SELECT ON memory.s.t TO readers")
    bob.execute(sql="CREATE VIEW memory.s.bv AS SELECT x FROM memory.s.t")
    bob.execute(sql="CREATE MACRO memory.s.bm(x) AS x * 2")


def every_create_works(server):
    bob = session(server, "bob")
    for sql in CREATES:
        assert attempt(bob, sql)[0] == "ok", sql
    assert attempt(bob, "ALTER TABLE memory.s.t1 RENAME TO t1_renamed")[0] == "ok"
    assert ("bob", "OWNERSHIP") in grants(server.admin(), "t1_renamed")
    assert ("bob", "OWNERSHIP") in grants(server.admin(), "t2")


# --- A server alone on its store: as before -------------------------------------------------


@pytest.mark.services
def test_a_server_with_its_own_store_lets_users_create_as_before(launcher, tmp_path):
    server = launcher.start(env=rbac_env(store_uri=str(tmp_path / "rbac.duckdb")))
    setup_server(server.admin())
    every_create_works(server)


@pytest.mark.services
def test_a_server_alone_on_a_postgresql_store_lets_users_create_as_before(launcher, pg_store, tmp_path):
    """Also with a database file, and again after a restart (its earlier run is no other server)."""
    env = rbac_env(store_uri=pg_store.new_database())
    db = tmp_path / "memory.duckdb"
    server = launcher.start(env=env, args=["--database", str(db)])
    setup_server(server.admin())
    every_create_works(server)
    server.stop()
    again = launcher.start(env=env, args=["--database", str(db)])
    bob = session(again, "bob")
    assert attempt(bob, "CREATE TABLE memory.s.after_restart (x INTEGER)")[0] == "ok"
    assert attempt(bob, "SELECT count(*) AS n FROM memory.s.t2") == ("ok", [{"n": 1}])


def exists_in(target: str, name: str) -> bool:
    with psycopg.connect(conninfo=target) as conn:
        return conn.execute(query=f"SELECT to_regclass('public.{name}') IS NOT NULL").fetchone()[0]


@pytest.mark.services
@pytest.mark.parametrize("wrapper", ["", "EXPLAIN ANALYZE "])
def test_a_create_table_as_in_an_attached_postgresql_database_is_its_creators(launcher, pg_store, wrapper):
    """DuckDB runs a CREATE TABLE ... AS whose rows come from nowhere else in the PostgreSQL
    database whole (its plan is that database's own query), also under EXPLAIN ANALYZE: the
    table is checked as a creation (CREATE TABLE on its schema, no EXECUTE on postgres_query
    needed: the query is the statement's own) and gets its creator as owner, who reads it.
    carol, without CREATE TABLE, makes nothing; a postgres_query the user writes in the
    statement still needs EXECUTE."""
    target = pg_store.new_database()
    server = launcher.start(env=rbac_env(store_uri=pg_store.new_database()),
                            args=["--init-sql-commands", f"LOAD postgres; ATTACH '{target}' AS pgc (TYPE postgres)"])
    admin = server.admin()
    for sql in USERS + ["GRANT USAGE ON SCHEMA pgc.public TO makers", "GRANT USAGE ON SCHEMA pgc.public TO readers",
                        "GRANT CREATE TABLE ON SCHEMA pgc.public TO makers"]:
        admin.execute(sql=sql)
    bob = session(server, "bob")
    assert attempt(bob, f"{wrapper}CREATE TABLE pgc.public.u AS SELECT 'v' AS x")[0] == "ok"
    assert exists_in(target=target, name="u")
    assert grants(admin, "u") == [("bob", "OWNERSHIP")]
    assert attempt(bob, "SELECT x FROM pgc.public.u") == ("ok", [{"x": "v"}])
    refused = attempt(session(server, "carol"), f"{wrapper}CREATE TABLE pgc.public.w AS SELECT 'c' AS x")
    assert refused[0] == "error" and "no CREATE TABLE privilege" in refused[1], refused
    assert not exists_in(target=target, name="w")
    written = attempt(bob, f"{wrapper}CREATE TABLE pgc.public.z AS SELECT * FROM postgres_query('pgc', 'SELECT 1 AS x')")
    assert written[0] == "error" and "postgres_query" in written[1], written
    assert not exists_in(target=target, name="z")


@pytest.mark.services
def test_an_explain_of_a_create_table_as_in_postgresql_makes_and_records_nothing(launcher, pg_store):
    target = pg_store.new_database()
    server = launcher.start(env=rbac_env(store_uri=pg_store.new_database()),
                            args=["--init-sql-commands", f"LOAD postgres; ATTACH '{target}' AS pgc (TYPE postgres)"])
    admin = server.admin()
    for sql in USERS + ["GRANT USAGE ON SCHEMA pgc.public TO makers", "GRANT CREATE TABLE ON SCHEMA pgc.public TO makers"]:
        admin.execute(sql=sql)
    assert attempt(session(server, "bob"), "EXPLAIN CREATE TABLE pgc.public.e AS SELECT 'v' AS x")[0] == "ok"
    assert not exists_in(target=target, name="e")
    assert grants(admin, "e") == []
    refused = attempt(session(server, "carol"), "EXPLAIN CREATE TABLE pgc.public.e AS SELECT 'v' AS x")
    assert refused[0] == "error" and "no CREATE TABLE privilege" in refused[1], refused


# --- Several servers on one store ------------------------------------------------------------


@pytest.mark.services
def test_users_make_nothing_in_a_servers_own_catalog_while_another_server_runs(launcher, pg_store, tmp_path):
    """bob's objects on a, made while a ran alone, stay his and his readers' once b starts.
    From then on every user creation, replacement or rename in a's or b's own catalogs is
    refused (temp is the session's own: allowed), the administrator's is not. Once b stops, a
    is alone again: users create as before."""
    env = rbac_env(store_uri=pg_store.new_database())
    a = launcher.start(env=env)
    admin_a = a.admin()
    setup_server(admin_a)
    bobs_objects(a)
    b = launcher.start(env=env)
    admin_b = b.admin()
    admin_b.execute(sql="CREATE SCHEMA s")
    for server in (a, b):
        bob = session(server, "bob")
        for sql in CREATES + ["CREATE OR REPLACE VIEW memory.s.bv AS SELECT 'other' AS x",
                              "CREATE OR REPLACE MACRO memory.s.bm(x) AS 0"]:
            refused_by_rule(attempt(bob, sql))
        assert attempt(bob, "CREATE TEMP TABLE scratch AS SELECT 1 AS x")[0] == "ok"
        assert attempt(bob, "SELECT x FROM scratch") == ("ok", [{"x": 1}])
    refused_by_rule(attempt(session(a, "bob"), "ALTER TABLE memory.s.t RENAME TO t_new"))
    # bob's objects: his, readable by readers, writable by him.
    bob_a = session(a, "bob")
    assert attempt(bob_a, "INSERT INTO memory.s.t VALUES ('more')")[0] == "ok"
    assert attempt(bob_a, "SELECT count(*) AS n FROM memory.s.bv") == ("ok", [{"n": 2}])
    assert attempt(bob_a, "SELECT memory.s.bm(21) AS y") == ("ok", [{"y": 42}])
    assert attempt(bob_a, "GRANT SELECT ON memory.s.bv TO readers")[0] == "ok"
    assert attempt(session(a, "carol"), "SELECT count(*) AS n FROM memory.s.t") == ("ok", [{"n": 2}])
    assert attempt(session(a, "mallory"), "SELECT x FROM memory.s.t")[0] == "error"
    # The administrator creates as before.
    for admin in (admin_a, admin_b):
        assert attempt(admin, "CREATE TABLE memory.s.admins (x INTEGER)")[0] == "ok"
    # b stops: a runs alone again.
    b.stop()
    deadline = time.monotonic() + 30
    while attempt(bob_a, "CREATE TABLE memory.s.after_b (x INTEGER)")[0] != "ok":
        assert time.monotonic() < deadline, "a never ran alone again"
        time.sleep(0.5)


@pytest.mark.services
def test_the_refusal_says_what_to_do(launcher, pg_store):
    env = rbac_env(store_uri=pg_store.new_database())
    a = launcher.start(env=env)
    setup_server(a.admin())
    launcher.start(env=env)
    refused = attempt(session(a, "bob"), "CREATE TABLE memory.s.t (x INTEGER)")
    assert refused[0] == "error" and "permission_denied" in refused[1], refused
    assert "catalog memory is this server's own" in refused[1] and RULE in refused[1], refused


@pytest.mark.services
def test_an_attached_postgresql_database_takes_no_users_tables_while_servers_share_the_store(launcher, pg_store):
    target = pg_store.new_database()
    env = rbac_env(store_uri=pg_store.new_database())
    args = ["--init-sql-commands", f"LOAD postgres; ATTACH '{target}' AS pgc (TYPE postgres)"]
    a = launcher.start(env=env, args=args)
    admin_a = a.admin()
    for sql in USERS + ["GRANT USAGE ON SCHEMA pgc.public TO makers",
                        "GRANT CREATE TABLE ON SCHEMA pgc.public TO makers"]:
        admin_a.execute(sql=sql)
    launcher.start(env=env, args=args)
    for sql in ["CREATE TABLE pgc.public.t (x INTEGER)", "CREATE TABLE pgc.public.t AS SELECT 1 AS x",
                "EXPLAIN ANALYZE CREATE TABLE pgc.public.t AS SELECT 1 AS x"]:
        refused_by_rule(attempt(session(a, "bob"), sql))
    with psycopg.connect(conninfo=target) as conn:
        assert conn.execute(query="SELECT to_regclass('public.t')").fetchone()[0] is None
    assert attempt(admin_a, "CREATE TABLE pgc.public.t (x INTEGER)")[0] == "ok"


@pytest.mark.services
def test_users_create_in_a_ducklake_whose_metadata_every_server_reaches(launcher, pg_store, tmp_path):
    """A DuckLake with its metadata in PostgreSQL is one catalog for every server: users create
    there while servers share the store; a DuckLake whose metadata is a local file is the
    server's own."""
    env = rbac_env(store_uri=pg_store.new_database())
    lake_db = pg_store.new_database()
    attach = (f"ATTACH 'ducklake:postgres:{lake_db}' AS lake "
              f"(DATA_PATH '{tmp_path / 'lake_data'}/')")
    a = launcher.start(env=env)
    admin_a = a.admin()
    for sql in ["INSTALL ducklake", "LOAD ducklake", attach,
                f"ATTACH 'ducklake:{tmp_path / 'own.ducklake'}' AS own_lake (DATA_PATH '{tmp_path / 'own_data'}/')"]:
        admin_a.execute(sql=sql)
    for sql in USERS + ["GRANT USAGE ON SCHEMA lake.main TO makers", "GRANT CREATE TABLE ON SCHEMA lake.main TO makers",
                        "GRANT USAGE ON SCHEMA own_lake.main TO makers",
                        "GRANT CREATE TABLE ON SCHEMA own_lake.main TO makers"]:
        admin_a.execute(sql=sql)
    launcher.start(env=env)
    bob = session(a, "bob")
    assert attempt(bob, "CREATE TABLE lake.main.shared_t AS SELECT 1 AS x")[0] == "ok"
    assert ("bob", "OWNERSHIP") in grants(admin_a, "shared_t")
    refused_by_rule(attempt(bob, "CREATE TABLE own_lake.main.t AS SELECT 1 AS x"))


# --- Review round 6 ----------------------------------------------------------------------------


@pytest.mark.services
def test_a_postgresql_database_every_server_attaches_is_one_object_for_all(launcher, pg_store):
    """Every server attaches the same PostgreSQL database: bob's table there, made while a ran
    alone, is no conflict on a server that starts later; bob and carol read it there too."""
    target = pg_store.new_database()
    env = rbac_env(store_uri=pg_store.new_database())
    args = ["--init-sql-commands", f"LOAD postgres; ATTACH '{target}' AS pgc (TYPE postgres)"]
    a = launcher.start(env=env, args=args)
    admin_a = a.admin()
    for sql in USERS + ["GRANT USAGE ON SCHEMA pgc.public TO makers", "GRANT USAGE ON SCHEMA pgc.public TO readers",
                        "GRANT CREATE TABLE ON SCHEMA pgc.public TO makers",
                        "GRANT EXECUTE ON TABLE FUNCTION postgres_query TO makers"]:
        admin_a.execute(sql=sql)
    bob_a = session(a, "bob")
    bob_a.execute(sql="CREATE TABLE pgc.public.t (x VARCHAR)")
    bob_a.execute(sql="INSERT INTO pgc.public.t VALUES ('shared row')")
    bob_a.execute(sql="GRANT SELECT ON pgc.public.t TO readers")
    b = launcher.start(env=env, args=args)
    assert holders(b.admin(), "t")["pgc.public.t"]["on_this_server"] == "held"
    for user in ("bob", "carol"):
        assert attempt(session(b, user), "SELECT x FROM pgc.public.t") == ("ok", [{"x": "shared row"}]), user
    assert attempt(session(b, "mallory"), "SELECT x FROM pgc.public.t")[0] == "error"


def file_server_and_another(launcher, pg_store, tmp_path):
    """bob's s.t (SELECT to readers) in server a's database file, made while a ran alone; then
    server b (in memory) starts."""
    env = rbac_env(store_uri=pg_store.new_database())
    (tmp_path / "a").mkdir()
    db = tmp_path / "a" / "memory.duckdb"  # catalog "memory", as b's
    a = launcher.start(env=env, args=["--database", str(db)])
    setup_server(a.admin())
    bob = session(a, "bob")
    bob.execute(sql="CREATE TABLE s.t AS SELECT 'bob data' AS x")
    bob.execute(sql="GRANT SELECT ON s.t TO readers")
    b = launcher.start(env=env)
    b.admin().execute(sql="CREATE SCHEMA s")
    return env, db, a, b


@pytest.mark.services
def test_a_stopped_database_files_names_stay_its_own(launcher, pg_store, tmp_path):
    """a stops (a restart): the administrator's DROP TABLE IF EXISTS s.t on b, which has no such
    table, is refused, and so is mallory's CREATE of the name on b (b runs alone meanwhile).
    When a starts again bob and carol read bob's table."""
    env, db, a, b = file_server_and_another(launcher, pg_store, tmp_path)
    a.stop()
    admin_b = synced(b.admin())
    refused = attempt(admin_b, "DROP TABLE IF EXISTS s.t")
    assert refused[0] == "error" and "RELEASE NAME TABLE memory.s.t" in refused[1], refused
    made = attempt(session(b, "mallory"), "CREATE TABLE memory.s.t (x VARCHAR)")
    assert made[0] == "error" and "user bob" in made[1], made
    a2 = launcher.start(env=env, args=["--database", str(db)])
    assert grants(a2.admin(), "t") == [("bob", "OWNERSHIP"), ("readers", "SELECT")]
    for user in ("bob", "carol"):
        assert attempt(session(a2, user), "SELECT x FROM s.t") == ("ok", [{"x": "bob data"}]), user


@pytest.mark.services
def test_a_catalog_that_cannot_be_listed_is_held_and_applies_no_records(launcher, pg_store, tmp_path):
    """b keeps bob's s.t in its database file (made while b ran alone). b restarts while an
    attached PostgreSQL database is gone: that catalog can't be listed (an error in the log),
    but b's own catalog is, and b still holds s.t: the administrator's DROP TABLE IF EXISTS on a
    is refused, and carol still reads bob's table on b."""
    pgx = pg_store.new_database()
    dbname = pgx.rsplit("/", 1)[1].split("?")[0]
    maint = pgx.rsplit("/", 1)[0] + "/postgres"
    env = rbac_env(store_uri=pg_store.new_database())
    (tmp_path / "b").mkdir()
    db = tmp_path / "b" / "memory.duckdb"
    b = launcher.start(env=env, args=["--database", str(db)])
    setup_server(b.admin())
    bob = session(b, "bob")
    bob.execute(sql="CREATE TABLE s.t AS SELECT 'bob secret' AS x")
    bob.execute(sql="GRANT SELECT ON s.t TO readers")
    b.stop()
    a = launcher.start(env=env)
    a.admin().execute(sql="CREATE SCHEMA s")
    # pgx's connections are cut during b's next start (a PostgreSQL restart): its listing fails.
    init = (f"LOAD postgres; ATTACH '{pgx}' AS pgx (TYPE postgres); ATTACH '{maint}' AS pgadm (TYPE postgres); "
            f"CALL postgres_execute('pgadm', 'SELECT pg_terminate_backend(pid) FROM pg_stat_activity "
            f"WHERE datname = ''{dbname}''')")
    b2 = launcher.start(env=env, args=["--database", str(db), "--init-sql-commands", init])
    assert holders(b2.admin(), "t")["memory.s.t"]["on_this_server"] == "held"
    refused = attempt(synced(a.admin()), "DROP TABLE IF EXISTS s.t")
    assert refused[0] == "error" and "RELEASE NAME" in refused[1], refused
    assert attempt(session(b2, "carol"), "SELECT x FROM s.t") == ("ok", [{"x": "bob secret"}])


@pytest.mark.services
def test_a_catalog_attached_later_with_a_name_another_user_made_first_is_a_conflict(launcher, pg_store, tmp_path):
    """mallory made lite.main.secrets on a while it ran alone; b, which also has a PostgreSQL
    catalog whose database is gone, attaches its own file as lite: its secrets are a conflict
    there (b's listing of lite succeeds whatever pgx does), and mallory reads nothing."""
    import duckdb
    pgx = pg_store.new_database()
    env = rbac_env(store_uri=pg_store.new_database())
    a = launcher.start(env=env)
    admin_a = a.admin()
    admin_a.execute(sql="CREATE SCHEMA s")
    for sql in USERS:
        admin_a.execute(sql=sql)
    admin_a.execute(sql=f"ATTACH '{tmp_path / 'other.duckdb'}' AS lite")
    admin_a.execute(sql="GRANT USAGE, CREATE TABLE ON SCHEMA lite.main TO makers")
    session(a, "mallory").execute(sql="CREATE TABLE lite.main.secrets (x VARCHAR)")
    lite = tmp_path / "lite.duckdb"
    with duckdb.connect(str(lite)) as connection:
        connection.execute(query="CREATE TABLE secrets AS SELECT 'b-only secret' AS x")
    b = launcher.start(env=env, args=["--init-sql-commands", f"LOAD postgres; ATTACH '{pgx}' AS pgx (TYPE postgres)"])
    dbname = pgx.rsplit("/", 1)[1].split("?")[0]
    with psycopg.connect(conninfo=pgx.rsplit("/", 1)[0] + "/postgres", autocommit=True) as conn:
        conn.execute(query=f'DROP DATABASE "{dbname}" WITH (FORCE)')
    admin_b = synced(b.admin())
    admin_b.execute(sql=f"ATTACH '{lite}' AS lite")
    got = attempt(session(b, "mallory"), "SELECT * FROM lite.main.secrets")
    assert got[0] == "error" and "permission_denied" in got[1], got


@pytest.mark.services
@pytest.mark.parametrize(argnames="clustered", argvalues=[False, True])
def test_sibling_catalog_transactions_adopt_only_their_committed_names(launcher, pg_store, tmp_path, clustered):
    import duckdb
    from test_cluster import start_node

    uri = pg_store.new_database()
    env = rbac_env(store_uri=uri)
    if clustered:
        node = start_node(launcher=launcher, cluster_id=str(object=uuid.uuid4()), node_name="a", env=env).running
    else:
        node = launcher.start(env=env)
    aliases = ("undone", "kept_a", "kept_b")
    for name in aliases:
        with duckdb.connect(database=str(object=tmp_path / f"{name}.duckdb")) as db:
            db.execute(query="CREATE TABLE sample AS SELECT 42 AS v")

    def attach(client, name):
        client.execute(sql=f"ATTACH '{tmp_path / (name + '.duckdb')}' AS {name}")
        assert client.scalar(sql=f"SELECT v FROM {name}.main.sample") == 42

    def recorded(db, table):
        return db.execute(query=f"SELECT catalog_name FROM hardcharger_rbac.{table} WHERE object_name = 'sample' "
                                "AND catalog_name = ANY(%s) ORDER BY catalog_name", params=(list(aliases),)).fetchall()

    first, second = node.admin(), node.admin()
    first.execute(sql="BEGIN")
    attach(client=first, name=aliases[0])
    second.execute(sql="BEGIN")
    for name in aliases[1:]:
        attach(client=second, name=name)
    with psycopg.connect(conninfo=uri, autocommit=True) as db:
        for table in ("owners", "name_holders"):
            assert recorded(db=db, table=table) == []
        second.execute(sql="COMMIT")
        for table in ("owners", "name_holders"):
            assert recorded(db=db, table=table) == [("kept_a",), ("kept_b",)]
        first.execute(sql="ROLLBACK")
        for table in ("owners", "name_holders"):
            assert recorded(db=db, table=table) == [("kept_a",), ("kept_b",)]


@pytest.mark.services
@pytest.mark.parametrize(argnames="via_secret", argvalues=[False, True], ids=["option", "secret"])
def test_a_lake_and_its_configured_metadata_catalog_are_adopted_together(launcher, pg_store, tmp_path, via_secret):
    uri = pg_store.new_database()
    node = launcher.start(env=rbac_env(store_uri=uri))
    lake, sibling = node.admin(), node.admin()
    path = tmp_path / "known.ducklake"
    data = tmp_path / "data"
    lake.execute(sql=f"ATTACH 'ducklake:{path}' AS seed (DATA_PATH '{data}')")
    lake.execute(sql="CREATE TABLE seed.main.sample AS SELECT 42 AS v")
    lake.execute(sql="DETACH seed")
    if via_secret:
        lake.execute(sql=f"CREATE SECRET lake_cfg (TYPE DUCKLAKE, METADATA_PATH '{path}', "
                         "METADATA_CATALOG 'configured_metadata')")
        attach = "ATTACH 'ducklake:lake_cfg' AS configured_lake"
    else:
        attach = f"ATTACH 'ducklake:{path}' AS configured_lake (METADATA_CATALOG 'configured_metadata')"
    lake.execute(sql="BEGIN")
    lake.execute(sql=attach)
    assert lake.scalar(sql="SELECT v FROM configured_lake.main.sample") == 42
    sibling.execute(sql="ATTACH ':memory:' AS independent")
    with psycopg.connect(conninfo=uri, autocommit=True) as db:
        def adopted():
            return db.execute(query="SELECT DISTINCT catalog_name FROM hardcharger_rbac.owners "
                                    "WHERE catalog_name IN ('configured_lake', 'configured_metadata') "
                                    "ORDER BY catalog_name").fetchall()
        assert adopted() == []
        lake.execute(sql="COMMIT")
        assert adopted() == [("configured_lake",), ("configured_metadata",)]
        assert db.execute(query="SELECT owner_kind FROM hardcharger_rbac.owners "
                                "WHERE catalog_name='configured_lake' AND object_name='sample'").fetchall() == [("system",)]


@pytest.mark.services
def test_manual_prepared_commit_adopts_names_before_the_next_rollback(launcher, pg_store, tmp_path):
    import duckdb

    uri = pg_store.new_database()
    node = launcher.start(env=rbac_env(store_uri=uri))
    path = tmp_path / "manual_adoption.duckdb"
    with duckdb.connect(database=str(object=path)) as source:
        source.execute(query="CREATE TABLE sample AS SELECT 42 AS v")
    client = node.admin()
    assert client.set_options(options={"autocommit": False}).status_code == 200

    def execute(sql, parameters=None):
        prepared = client.prepare(sql=sql)
        result = client.execute_prepared(prepared_id=prepared["prepared_id"], parameters=parameters, arrow=False)
        assert result.status_code == 201 and result.json()["state"] == "succeeded"

    def rows(db):
        return db.execute(query="SELECT owner_kind, server FROM hardcharger_rbac.owners "
                                "JOIN hardcharger_rbac.name_holders USING (object_key) "
                                "WHERE owners.catalog_name = 'manual_adoption' AND owners.object_name = 'sample'").fetchall()

    execute(sql="ATTACH $1", parameters=[str(object=path)])
    with psycopg.connect(conninfo=uri, autocommit=True) as db:
        assert rows(db=db) == []
        execute(sql="COMMIT")
        committed = rows(db=db)
        assert len(committed) == 1 and committed[0][0] == "system" and committed[0][1]
        client.execute(sql="ROLLBACK")
        assert rows(db=db) == committed


@pytest.mark.services
def test_attach_revisits_external_tables_after_a_catalog_recovers(launcher, pg_store):
    from psycopg import sql
    from psycopg.conninfo import conninfo_to_dict

    uri, source_uri = pg_store.new_database(), pg_store.new_database()
    with psycopg.connect(conninfo=source_uri, autocommit=True) as source:
        source.execute(query="CREATE TABLE initial_table(v INTEGER)")
    opts = conninfo_to_dict(conninfo=source_uri)
    pg_options = {"host": "PGHOST", "port": "PGPORT", "dbname": "PGDATABASE", "user": "PGUSER",
                  "password": "PGPASSWORD", "sslmode": "PGSSLMODE"}
    env = rbac_env(store_uri=uri, **{variable: opts[key] for key, variable in pg_options.items() if key in opts})
    node = launcher.start(env=env)
    client = node.admin()
    client.execute(sql="ATTACH '' AS refresh_source (TYPE postgres)")
    with psycopg.connect(conninfo=uri, autocommit=True) as db:
        def tables():
            return db.execute(query="SELECT owners.object_name FROM hardcharger_rbac.owners "
                                    "JOIN hardcharger_rbac.name_holders USING (object_key) "
                                    "WHERE owners.catalog_name = 'refresh_source' AND owners.object_type='table' "
                                    "ORDER BY owners.object_name").fetchall()

        assert tables() == [("initial_table",)]
        with psycopg.connect(conninfo=source_uri, autocommit=True) as source:
            source.execute(query="CREATE TABLE online_table(v INTEGER)")
        client.execute(sql="CALL postgres_clear_cache()")
        client.execute(sql="ATTACH ':memory:' AS online_refresh")
        assert tables() == [("initial_table",), ("online_table",)]
        with psycopg.connect(conninfo=source_uri, autocommit=True) as source:
            source.execute(query="CREATE TABLE externally_added(v INTEGER)")
        client.execute(sql="CALL postgres_clear_cache()")
        database = sql.Identifier(opts["dbname"])
        db.execute(query=sql.SQL(obj="ALTER DATABASE {database} ALLOW_CONNECTIONS false").format(database=database))
        try:
            db.execute(query="SELECT pg_terminate_backend(pid) FROM pg_stat_activity WHERE datname=%s",
                       params=(opts["dbname"],))
            client.execute(sql="ATTACH ':memory:' AS first_refresh")
            assert "could not list an attached catalog for access control" in node.log()
            assert tables() == [("initial_table",), ("online_table",)]
        finally:
            db.execute(query=sql.SQL(obj="ALTER DATABASE {database} ALLOW_CONNECTIONS true").format(database=database))
        client.execute(sql="CALL postgres_clear_cache()")
        client.execute(sql="ATTACH ':memory:' AS next_refresh")
        assert tables() == [("externally_added",), ("initial_table",), ("online_table",)]


@pytest.mark.services
def test_startup_adopts_new_names_and_adds_holders_to_existing_owners(launcher, pg_store):
    uri = pg_store.new_database()
    env = rbac_env(store_uri=uri)
    init = "CREATE TABLE existing_table (x INTEGER); CREATE VIEW existing_view AS SELECT x FROM existing_table"
    launcher.start(env=env, args=["--init-sql-commands", init])
    launcher.start(env=env, args=["--init-sql-commands", init + "; CREATE TABLE new_table (x INTEGER)"])
    with psycopg.connect(conninfo=uri) as db:
        rows = db.execute(query="""
            SELECT o.object_name, o.object_type, o.owner_kind, count(h.server)
            FROM hardcharger_rbac.owners AS o JOIN hardcharger_rbac.name_holders AS h USING (object_key)
            WHERE o.catalog_name='memory' AND o.object_name IN ('existing_table', 'existing_view', 'new_table')
            GROUP BY o.object_name, o.object_type, o.owner_kind ORDER BY o.object_name
        """).fetchall()
    assert rows == [("existing_table", "table", "system", 2), ("existing_view", "view", "system", 2),
                    ("new_table", "table", "system", 1)]


@pytest.mark.services
def test_failed_holder_batch_rolls_back_owners_and_its_journal_before_retry(launcher, pg_store, tmp_path):
    import duckdb

    uri = pg_store.new_database()
    admin = launcher.start(env=rbac_env(store_uri=uri)).admin()
    path = tmp_path / "fixture.duckdb"
    with duckdb.connect(database=str(object=path)) as fixture:
        fixture.execute(query="CREATE TABLE sample (x INTEGER)")
        fixture.execute(query="CREATE VIEW sample_view AS SELECT x FROM sample")

    with psycopg.connect(conninfo=uri, autocommit=True) as db:
        db.execute(query="ALTER TABLE hardcharger_rbac.name_holders ADD CONSTRAINT unavailable_holder "
                         "CHECK (catalog_name <> 'retry_catalog' OR object_name <> 'sample_view')")
        admin.execute(sql=f"ATTACH '{path}' AS retry_catalog")
        assert db.execute(query="SELECT count(*) FROM hardcharger_rbac.owners "
                                "WHERE catalog_name='retry_catalog'").fetchone() == (0,)
        assert db.execute(query="SELECT count(*) FROM hardcharger_rbac.name_holders "
                                "WHERE catalog_name='retry_catalog'").fetchone() == (0,)
        assert db.execute(query="SELECT count(*) FROM hardcharger_rbac.snapshot_changes "
                                "WHERE changed_keys LIKE '%retry_catalog%'").fetchone() == (0,)
        db.execute(query="ALTER TABLE hardcharger_rbac.name_holders DROP CONSTRAINT unavailable_holder")
        admin.execute(sql="ATTACH ':memory:' AS refresh_catalog")
        assert db.execute(query="""
            SELECT o.object_name, o.object_type, o.owner_kind, count(h.server)
            FROM hardcharger_rbac.owners AS o JOIN hardcharger_rbac.name_holders AS h USING (object_key)
            WHERE o.catalog_name='retry_catalog' GROUP BY o.object_name, o.object_type, o.owner_kind ORDER BY o.object_name
        """).fetchall() == [("sample", "table", "system", 1), ("sample_view", "view", "system", 1)]


@pytest.mark.services
def test_name_registration_retries_a_smaller_prefix_after_repeated_conflicts(launcher, pg_store):
    """Model a writer that always beats a large batch. The trigger runs after
    inserting owners and holders. Each oversized attempt must roll back both
    sets before retrying a shorter prefix from exactly the same position."""
    target = pg_store.new_database()
    with psycopg.connect(conninfo=target, autocommit=True) as db:
        db.execute(query="""CREATE SCHEMA app;
            DO $$ BEGIN FOR i IN 1..1250 LOOP
                EXECUTE format('CREATE TABLE app.t%s (x INTEGER)', i);
            END LOOP; END $$""")
    uri = pg_store.new_database()
    client = launcher.start(env=rbac_env(store_uri=uri)).admin()
    with psycopg.connect(conninfo=uri, autocommit=True) as db:
        db.execute(query="""
            CREATE SEQUENCE public.conflicts;
            CREATE FUNCTION public.limit_names() RETURNS trigger LANGUAGE plpgsql AS $$
            BEGIN
                IF (SELECT count(*) FROM added WHERE catalog_name='imported') > 500 THEN
                    PERFORM nextval('public.conflicts');
                    RAISE EXCEPTION 'could not serialize large batch' USING ERRCODE = '40001';
                END IF;
                RETURN NULL;
            END $$;
            CREATE TRIGGER limit_names AFTER INSERT ON hardcharger_rbac.name_holders
                REFERENCING NEW TABLE AS added FOR EACH STATEMENT EXECUTE FUNCTION public.limit_names();
        """)
        client.execute(sql=f"LOAD postgres; ATTACH '{target}' AS imported (TYPE postgres)")
        assert db.execute(query="SELECT last_value FROM public.conflicts").fetchone()[0] >= 2
        rows = db.execute(query="""
            SELECT o.object_name, o.owner_kind, count(h.server)
            FROM hardcharger_rbac.owners o LEFT JOIN hardcharger_rbac.name_holders h
              ON h.catalog_name = o.catalog_name AND h.schema_path = o.schema_path
             AND h.object_name = o.object_name AND h.object_type = o.object_type
            WHERE o.catalog_name='imported' AND o.object_type='table'
            GROUP BY o.object_name, o.owner_kind
        """).fetchall()
        assert set(rows) == {(f"t{i}", "system", 1) for i in range(1, 1251)}


@pytest.mark.services
# 30000 names take most of the start's one-minute budget for taking them up on a native build:
# a sanitizer build is several times slower and runs out of it (by design: the next start goes on),
# so that size runs on native builds only (marker native_speed).
@pytest.mark.parametrize("tables", [2000, pytest.param(30000, marks=pytest.mark.native_speed)])
def test_a_first_start_with_many_objects_keeps_the_store_answering(launcher, pg_store, tables, record_property):
    """b attaches a PostgreSQL database with many tables made outside Hardcharger. Its first
    start takes up their names in seconds, and the administrator's CREATE TABLE on a (a store
    write) never waits long meanwhile."""
    import concurrent.futures
    import threading
    target = pg_store.new_database()
    with psycopg.connect(conninfo=target, autocommit=True) as conn:
        conn.execute(query="CREATE SCHEMA app")
        for lo in range(1, tables + 1, 4000):
            conn.execute(query=f"DO $$ BEGIN FOR i IN {lo}..{min(lo + 3999, tables)} LOOP "
                               "EXECUTE format('CREATE TABLE app.t%s (x INTEGER)', i); END LOOP; END $$")
    env = rbac_env(store_uri=pg_store.new_database())
    a = launcher.start(env=env)
    admin_a = a.admin()
    admin_a.execute(sql="CREATE SCHEMA s")
    waits = []
    stop = threading.Event()

    def writer():
        i = 0
        while not stop.is_set():
            began = time.monotonic()
            admin_a.execute(sql=f"CREATE TABLE s.w{i} (x INT)")
            waits.append(time.monotonic() - began)
            i += 1
            time.sleep(0.2)

    with concurrent.futures.ThreadPoolExecutor(max_workers=1) as executor:
        pending = executor.submit(writer)
        began = time.monotonic()
        try:
            launcher.start(env=env,
                           args=["--init-sql-commands", f"LOAD postgres; ATTACH '{target}' AS pgc (TYPE postgres)"],
                           startup_seconds=120)
            took = time.monotonic() - began
        finally:
            stop.set()
        pending.result()
    with psycopg.connect(conninfo=env["HARDCHARGER_RBAC_STORE_URI"]) as conn:
        held = conn.execute(query="SELECT count(*) FROM hardcharger_rbac.name_holders "
                                  "WHERE catalog_name = 'pgc'").fetchone()[0]
    assert held >= tables + 1  # the tables and their schema (and public)
    worst = max(waits)
    record_property(name="timing: first start", value=f"{took:.3f} s")
    record_property(name="timing: slowest concurrent CREATE TABLE", value=f"{worst:.3f} s across {len(waits)} writes")
    assert took < 20 * TIMEOUT_SCALE and worst < 2 * TIMEOUT_SCALE, (took, worst)


AWKWARD_NAMES = ["'", '"', ",", "{", "}", "\\", "a b", ";)\"'@:/%", "x", "NULL", "{a,b}", "a\"b'c\\d",
                 "日本語テーブル", "{}", "[]"]
AWKWARD_SCHEMA = 'sch"e,ma {x}\'\\'


@pytest.mark.services
@pytest.mark.parametrize("filler", [0, 2037])
def test_a_first_start_takes_up_awkward_names_exactly(launcher, pg_store, filler):
    """Names a first start takes up go to the store as lists of values (a statement per table
    and chunk): quotes, braces, commas, backslashes, spaces and multi-byte names each arrive as
    exactly one owner and one holder row with the name as it is, alone or among a chunk's worth
    (2037 more: a full chunk and a partial last one)."""
    import json
    target = pg_store.new_database()

    def ident(name: str) -> str:
        return '"' + name.replace('"', '""') + '"'

    with psycopg.connect(conninfo=target, autocommit=True) as conn:
        conn.execute(query=f"CREATE SCHEMA {ident(AWKWARD_SCHEMA)}")
        for name in AWKWARD_NAMES:
            conn.execute(query=f"CREATE TABLE {ident(AWKWARD_SCHEMA)}.{ident(name)} (x INTEGER)")
        if filler:
            conn.execute(query="CREATE SCHEMA app")
            conn.execute(query=f"DO $$ BEGIN FOR i IN 1..{filler} LOOP "
                               "EXECUTE format('CREATE TABLE app.t%s (x INTEGER)', i); END LOOP; END $$")
    env = rbac_env(store_uri=pg_store.new_database())
    launcher.start(env=env)  # another server on the store: names are held per server
    launcher.start(env=env, args=["--init-sql-commands", f"LOAD postgres; ATTACH '{target}' AS pgc (TYPE postgres)"],
                   startup_seconds=120)
    with psycopg.connect(conninfo=env["HARDCHARGER_RBAC_STORE_URI"]) as conn:
        held = conn.execute(query="SELECT schema_path, object_name, object_type, server "
                                  "FROM hardcharger_rbac.name_holders WHERE catalog_name = 'pgc'").fetchall()
        owned = conn.execute(query="SELECT schema_path, object_name, object_type, owner_kind, owner_id "
                                   "FROM hardcharger_rbac.owners WHERE catalog_name = 'pgc'").fetchall()
    held_rows = [(tuple(json.loads(path)), name, kind) for path, name, kind, _ in held]
    owned_rows = [(tuple(json.loads(path)), name, kind) for path, name, kind, _, _ in owned]
    assert len({server for *_, server in held}) == 1, held[:5]
    assert all(kind == "system" and owner_id == "" for *_, kind, owner_id in owned), owned[:5]
    for name in AWKWARD_NAMES:
        row = ((AWKWARD_SCHEMA,), name, "table")
        assert held_rows.count(row) == 1, (name, [r for r in held_rows if r[0] == (AWKWARD_SCHEMA,)])
        assert owned_rows.count(row) == 1, (name, [r for r in owned_rows if r[0] == (AWKWARD_SCHEMA,)])
    assert held_rows.count(((AWKWARD_SCHEMA,), "", "schema")) == 1, [r for r in held_rows if r[2] == "schema"]
    tables = [r for r in held_rows if r[2] == "table"]
    assert len(tables) == len(set(tables)) == len(AWKWARD_NAMES) + filler, len(tables)
    assert sorted(held_rows) == sorted(owned_rows)


def store_rollbacks(store_uri: str) -> int:
    """The store database's rolled-back transactions so far (each failed write attempt is one)."""
    with psycopg.connect(conninfo=store_uri, autocommit=True) as conn:
        conn.execute(query="SELECT pg_stat_force_next_flush()")
        conn.execute(query="SELECT pg_stat_clear_snapshot()")
        return conn.execute(query="SELECT xact_rollback FROM pg_stat_database "
                                  "WHERE datname = current_database()").fetchone()[0]


@pytest.mark.services
def test_writers_on_two_servers_take_turns_on_the_store(launcher, pg_store):
    """Administrators on two servers sharing a store create tables as fast as they can. A
    write that waited on the other server's and lost retries at once: each one still finishes
    quickly, and failed attempts stay bounded (one at most per write the other server
    committed), so the two never retry each other indefinitely."""
    import threading
    env = rbac_env(store_uri=pg_store.new_database())
    a = launcher.start(env=env)
    b = launcher.start(env=env)
    admins = {"a": a.admin(), "b": b.admin()}
    for admin in admins.values():
        admin.execute(sql="CREATE SCHEMA s")  # each server's own catalog
    per_writer = 25
    waits: dict[str, list[float]] = {"a": [], "b": [], "b2": []}
    errors: list[BaseException] = []
    store_uri = env["HARDCHARGER_RBAC_STORE_URI"]
    before = store_rollbacks(store_uri=store_uri)

    def writer(name: str):
        admin = admins[name] if name in admins else b.admin()
        try:
            for i in range(per_writer):
                began = time.monotonic()
                admin.execute(sql=f"CREATE TABLE s.{name}_{i} (x INT)")
                waits[name].append(time.monotonic() - began)
        except BaseException as error:  # noqa: BLE001 (reported below)
            errors.append(error)

    threads = [threading.Thread(target=writer, kwargs={"name": name}) for name in waits]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join(timeout=120 * TIMEOUT_SCALE)
    assert not any(thread.is_alive() for thread in threads), "a writer never finished"
    assert not errors, errors
    assert all(len(w) == per_writer for w in waits.values()), {k: len(w) for k, w in waits.items()}
    statements = per_writer * len(waits)
    failed_attempts = store_rollbacks(store_uri=store_uri) - before
    worst = max(max(w) for w in waits.values())
    print(f"TURNS statements={statements} failed_attempts={failed_attempts} worst={worst:.3f}", flush=True)
    # Measured: 24-29 failed attempts for 75 statements, the worst statement 0.28 s.
    assert failed_attempts <= statements, (failed_attempts, statements)
    assert worst < 2 * TIMEOUT_SCALE, worst


@pytest.mark.services
def test_two_servers_with_one_identity_never_run_together(launcher, pg_store):
    """Two deployments sharing one store whose pods have the same cluster node name: the second
    refuses to start (it would share the first one's holder), and the first runs on."""
    env = rbac_env(store_uri=pg_store.new_database(), HARDCHARGER_CLUSTER_NODE_NAME="hardcharger-0")
    a = launcher.start(env=env)
    second = launcher.start(env=env, expect_up=False)
    deadline = time.monotonic() + 60
    while second.process.poll() is None:
        assert time.monotonic() < deadline, "the second server kept running"
        time.sleep(0.2)
    log = second.log()
    assert "another running server uses this server's identity" in log, log[-2000:]
    assert a.admin().rows(sql="SELECT 1 AS x") == [{"x": 1}]


@pytest.mark.services
def test_a_nested_schemas_objects_are_known_by_their_full_name(launcher, pg_store):
    """mallory made memory.ns.inner.payroll on b while it ran alone; a starts with init SQL making
    its own ns.inner.payroll: a conflict under its full nested name, and she reads nothing."""
    env = rbac_env(store_uri=pg_store.new_database())
    b = launcher.start(env=env, args=["--init-sql-commands", "CREATE SCHEMA ns; CREATE SCHEMA ns.inner"])
    admin_b = b.admin()
    for sql in USERS + ["GRANT USAGE ON SCHEMA memory.ns TO makers", "GRANT USAGE ON SCHEMA memory.ns.inner TO makers",
                        "GRANT CREATE TABLE ON SCHEMA memory.ns.inner TO makers"]:
        admin_b.execute(sql=sql)
    session(b, "mallory").execute(sql="CREATE TABLE memory.ns.inner.payroll (who VARCHAR, pay INT)")
    a = launcher.start(env=env, args=["--init-sql-commands", "CREATE SCHEMA ns; CREATE SCHEMA ns.inner; "
                                      "CREATE TABLE ns.inner.payroll AS SELECT 'ceo' AS who, 900000 AS pay"])
    assert holders(a.admin(), "payroll")["memory.ns.inner.payroll"]["on_this_server"] == "conflict"
    got = attempt(session(a, "mallory"), "SELECT * FROM memory.ns.inner.payroll")
    assert got[0] == "error" and "permission_denied" in got[1], got


@pytest.mark.services
def test_copied_tables_are_the_administrators_and_users_make_none_of_their_names(launcher, pg_store, tmp_path):
    """The administrator's COPY FROM DATABASE on a, while b runs: mallory makes no table of a
    copied name in b's own catalog of that name."""
    env = rbac_env(store_uri=pg_store.new_database())
    a, b = launcher.start(env=env), launcher.start(env=env)
    admin_a, admin_b = a.admin(), b.admin()
    for sql in [f"ATTACH '{tmp_path / 'src.duckdb'}' AS src", "CREATE TABLE src.main.copied AS SELECT 'a row' AS x",
                f"ATTACH '{tmp_path / 'dst.duckdb'}' AS dst", "COPY FROM DATABASE src TO dst"]:
        admin_a.execute(sql=sql)
    for sql in [f"ATTACH '{tmp_path / 'b_dst.duckdb'}' AS dst"] + USERS + \
            ["GRANT USAGE, CREATE TABLE ON SCHEMA dst.main TO makers"]:
        admin_b.execute(sql=sql)
    refused_by_rule(attempt(session(b, "mallory"), "CREATE TABLE dst.main.copied (x VARCHAR)"))
    deadline = time.monotonic() + 30
    while attempt(admin_a, "SELECT count(*) AS n FROM hardcharger_users() WHERE name = 'mallory'") != ("ok", [{"n": 1}]):
        assert time.monotonic() < deadline, "a never saw mallory, whom b created"
        time.sleep(0.5)
    assert attempt(session(a, "mallory"), "SELECT x FROM dst.main.copied")[0] == "error"


@pytest.mark.services
def test_servers_whose_clocks_disagree_agree_on_who_runs(launcher, pg_store):
    """b's beats are written as if b's clock ran 25 s behind a's (a trigger in the store moves
    the time b writes): a still counts b as running, and bob creates nothing in a's own catalog.
    Whether a server runs is read from the store's own clock."""
    uri = pg_store.new_database()
    env = rbac_env(store_uri=uri)
    a = launcher.start(env=env)
    setup_server(a.admin())
    b = launcher.start(env=env)
    with psycopg.connect(conninfo=uri, autocommit=True) as conn:
        holders_b = [r[0] for r in conn.execute(query="SELECT server FROM hardcharger_rbac.name_holder_servers").fetchall()
                     if str(b.port) in r[0]]
        assert len(holders_b) == 1, holders_b
        conn.execute(query="""CREATE FUNCTION hardcharger_rbac.skew() RETURNS trigger LANGUAGE plpgsql AS $$
            BEGIN IF NEW.seen_ms > 0 THEN NEW.seen_ms := NEW.seen_ms - 25000; END IF; RETURN NEW; END $$""")
        conn.execute(query=f"""CREATE TRIGGER skew BEFORE INSERT OR UPDATE ON hardcharger_rbac.name_holder_servers
            FOR EACH ROW WHEN (NEW.server = '{holders_b[0]}') EXECUTE FUNCTION hardcharger_rbac.skew()""")
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:  # past two of b's beats and a's re-reads
        refused_by_rule(attempt(session(a, "bob"), "CREATE TABLE memory.s.made_while_b_runs (x INTEGER)"))
        time.sleep(1)
    assert b.process.poll() is None
