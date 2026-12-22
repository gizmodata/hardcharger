"""Servers sharing one access-control store, each with its own DuckDB catalogs: the store
records which servers hold an object of each such name (SHOW NAME HOLDERS). A name's records
(owner, grants, policies) go with a drop or rename only when no other server holds the name;
a server that starts with an object whose name another principal made first on another
server keeps it out of that principal's reach (a conflict); and the administrator frees a
name only servers that no longer run (or servers not on record) hold with RELEASE NAME. While
several servers share the store users make no objects in a server's own catalogs: theirs there
were made while their server ran alone on it."""

import pathlib

import psycopg
import pytest

from rbac import rbac_env
from test_rbac_shared_store_names import (attempt, grants, owners_of, refused_as_held, refused_by_rule, session, synced,
                                         two_servers)


def holders(admin, name: str) -> dict:
    """SHOW NAME HOLDERS on `admin`'s server, for names ending in `.name`: {name: row}."""
    rows = synced(admin).rows(sql="SHOW NAME HOLDERS")
    return {r["name"]: r for r in rows if r["name"].endswith("." + name)}


def bob_table_on_both(launcher, pg_store, tmp_path):
    """bob's t on servers a and b, each made while its server ran alone on the store."""
    def make(where):
        def run(srv):
            bob = session(srv, "bob")
            bob.execute(sql=f"CREATE TABLE memory.s.t AS SELECT '{where}' AS x")
            bob.execute(sql="GRANT SELECT ON memory.s.t TO readers")
        return run
    a, b, admin_a, admin_b = two_servers(launcher, pg_store, alone=make("on a"), b_alone=make("on b"), tmp_path=tmp_path)
    assert grants(admin_a, "t") == [("bob", "OWNERSHIP"), ("readers", "SELECT")]
    return a, b, admin_a, admin_b


@pytest.mark.services
def test_the_owners_drop_on_one_server_keeps_the_records_another_server_still_needs(launcher, pg_store, tmp_path):
    """bob's t on servers a and b; his DROP on b keeps the name's records (a still holds t):
    mallory makes no t on b and reads nothing on a, where bob and carol still read bob's table.
    Once bob drops a's copy too, the name is free: the administrator's, made again on b."""
    a, b, admin_a, admin_b = bob_table_on_both(launcher, pg_store, tmp_path)
    assert len(holders(admin_a, "t")["memory.s.t"]["holders"].split(", ")) == 2
    session(b, "bob").execute(sql="DROP TABLE memory.s.t")
    assert grants(admin_a, "t") == [("bob", "OWNERSHIP"), ("readers", "SELECT")]
    assert holders(admin_a, "t")["memory.s.t"]["on_this_server"] == "held"
    refused_by_rule(attempt(session(b, "mallory"), "CREATE TABLE memory.s.t (x VARCHAR)"))
    assert attempt(session(a, "mallory"), "SELECT * FROM memory.s.t")[0] == "error"
    assert attempt(session(a, "bob"), "SELECT x FROM memory.s.t") == ("ok", [{"x": "on a"}])
    assert attempt(session(a, "carol"), "SELECT x FROM memory.s.t") == ("ok", [{"x": "on a"}])
    refused_by_rule(attempt(session(b, "bob"), "CREATE TABLE memory.s.t AS SELECT 'b again' AS x"))
    session(a, "bob").execute(sql="DROP TABLE memory.s.t")
    assert grants(admin_a, "t") == [] and holders(admin_a, "t") == {}
    synced(admin_b)
    assert attempt(admin_b, "CREATE TABLE memory.s.t (x VARCHAR)")[0] == "ok"
    assert owners_of(admin_b, "t") == []


@pytest.mark.services
def test_a_rename_on_one_server_is_refused_and_keeps_the_records(launcher, pg_store, tmp_path):
    a, b, admin_a, admin_b = bob_table_on_both(launcher, pg_store, tmp_path)
    refused_by_rule(attempt(session(b, "bob"), "ALTER TABLE memory.s.t RENAME TO t2"))
    assert grants(admin_a, "t") == [("bob", "OWNERSHIP"), ("readers", "SELECT")]
    assert grants(admin_a, "t2") == []
    assert attempt(session(a, "carol"), "SELECT x FROM memory.s.t") == ("ok", [{"x": "on a"}])
    assert attempt(session(b, "carol"), "SELECT x FROM memory.s.t") == ("ok", [{"x": "on b"}])


@pytest.mark.services
def test_a_schema_cascade_on_one_server_keeps_what_another_server_still_holds(launcher, pg_store, tmp_path):
    def make(srv):
        bob = session(srv, "bob")
        bob.execute(sql="CREATE SCHEMA memory.bs")
        bob.execute(sql="CREATE TABLE memory.bs.t AS SELECT 'x' AS x")
        bob.execute(sql="GRANT USAGE ON SCHEMA memory.bs TO readers")
        bob.execute(sql="GRANT SELECT ON memory.bs.t TO readers")
    a, b, admin_a, admin_b = two_servers(launcher, pg_store, alone=make, b_alone=make, tmp_path=tmp_path)
    session(b, "bob").execute(sql="DROP SCHEMA memory.bs CASCADE")
    assert ("readers", "SELECT") in grants(admin_a, "t")
    refused_by_rule(attempt(session(b, "mallory"), "CREATE SCHEMA memory.bs"))
    assert attempt(session(a, "carol"), "SELECT x FROM memory.bs.t") == ("ok", [{"x": "x"}])
    assert attempt(session(a, "mallory"), "SELECT x FROM memory.bs.t")[0] == "error"


@pytest.mark.services
@pytest.mark.parametrize("kind", ["TABLE", "VIEW", "SCHEMA"])
def test_an_administrators_drop_if_exists_of_a_name_another_server_holds_is_refused(launcher, pg_store, kind):
    """The administrator's DROP ... IF EXISTS on server b, which has no object of bob's name,
    would leave server a's object without records: refused, naming a, and so is RELEASE NAME
    while a runs. Dropping it on a frees the name."""
    if kind == "SCHEMA":
        name, read = "memory.t", "SELECT x FROM memory.t.inside"
    else:
        name, read = "memory.s.t", "SELECT x FROM memory.s.t"

    def alone(a):
        bob = session(a, "bob")
        if kind == "SCHEMA":
            bob.execute(sql="CREATE SCHEMA memory.t")
            bob.execute(sql="CREATE TABLE memory.t.inside AS SELECT 'bob on a' AS x")
        else:
            bob.execute(sql=f"CREATE {kind} memory.s.t AS SELECT 'bob on a' AS x")
    a, b, admin_a, admin_b = two_servers(launcher, pg_store, alone=alone)
    refused = attempt(admin_b, f"DROP {kind} IF EXISTS {name}")
    assert refused[0] == "error" and "permission_denied" in refused[1] and f"RELEASE NAME {kind} {name}" in refused[1], \
        refused
    assert holders(admin_a, "t")[name]["owner"] == "bob"
    refused = attempt(admin_b, f"RELEASE NAME {kind} {name}")
    assert refused[0] == "error" and "running servers hold" in refused[1], refused
    assert attempt(session(a, "bob"), read) == ("ok", [{"x": "bob on a"}])
    create = "CREATE SCHEMA memory.t" if kind == "SCHEMA" else f"CREATE {kind} memory.s.t AS SELECT 'm' AS x"
    refused_as_held(attempt(admin_b, create))
    admin_a.execute(sql=f"DROP {kind} {name}" + (" CASCADE" if kind == "SCHEMA" else ""))
    assert name not in holders(admin_b, "t")
    assert attempt(admin_b, create)[0] == "ok"


@pytest.mark.services
def test_an_init_object_of_a_name_another_user_made_first_is_a_conflict_not_hers(launcher, pg_store):
    """mallory makes memory.main.payroll on server b; server a starts with init SQL making a
    payroll of its own: a conflict, logged, shown by SHOW NAME HOLDERS, and mallory's records
    don't reach a's payroll (she reads nothing there; the administrator still does)."""
    env = rbac_env(store_uri=pg_store.new_database())
    b = launcher.start(env=env)
    admin_b = b.admin()
    for sql in ["CREATE USER mallory", "CREATE ROLE makers", "GRANT makers TO USER mallory",
                "GRANT USAGE ON CATALOG memory TO makers", "GRANT CREATE TABLE ON CATALOG memory TO makers"]:
        admin_b.execute(sql=sql)
    session(b, "mallory").execute(sql="CREATE TABLE memory.main.payroll (who VARCHAR, pay INT)")
    a = launcher.start(env=env, args=["--init-sql-commands", "CREATE TABLE payroll AS SELECT 'ceo' AS who, 900000 AS pay"])
    admin_a = a.admin()
    assert grants(admin_a, "payroll") == [("mallory", "OWNERSHIP")]
    got = attempt(session(a, "mallory"), "SELECT * FROM memory.main.payroll")
    assert got[0] == "error" and "permission_denied" in got[1], got
    assert attempt(session(a, "mallory"), "DROP TABLE memory.main.payroll")[0] == "error"
    assert admin_a.rows(sql="SELECT pay FROM memory.main.payroll") == [{"pay": 900000}]
    assert holders(admin_a, "payroll")["memory.main.payroll"]["on_this_server"] == "conflict"
    assert "another principal made first on another server" in pathlib.Path(a.log_path).read_text()
    # mallory sees her own name (held by b), not a's conflict; RELEASE NAME is the administrator's.
    mine = session(a, "mallory").rows(sql="SHOW NAME HOLDERS")
    assert [(r["name"], r["on_this_server"]) for r in mine] == [("memory.main.payroll", "")]
    refused = attempt(session(a, "mallory"), "RELEASE NAME TABLE memory.main.payroll")
    assert refused[0] == "error" and "only an administrator" in refused[1], refused


@pytest.mark.services
def test_an_attached_files_object_of_a_name_another_user_made_first_is_a_conflict(launcher, pg_store, tmp_path):
    import duckdb
    lite = tmp_path / "lite.duckdb"
    with duckdb.connect(str(lite)) as connection:
        connection.execute(query="CREATE TABLE secrets AS SELECT 'from the file' AS x")
    def alone(a):
        a.admin().execute(sql=f"ATTACH '{tmp_path / 'other.duckdb'}' AS lite")
        a.admin().execute(sql="GRANT USAGE, CREATE TABLE ON SCHEMA lite.main TO makers")
        session(a, "mallory").execute(sql="CREATE TABLE lite.main.secrets (x VARCHAR)")
    a, b, admin_a, admin_b = two_servers(launcher, pg_store, alone=alone)
    admin_b.execute(sql=f"ATTACH '{lite}' AS lite")
    got = attempt(session(b, "mallory"), "SELECT * FROM lite.main.secrets")
    assert got[0] == "error" and "permission_denied" in got[1], got
    assert holders(admin_b, "secrets")["lite.main.secrets"]["on_this_server"] == "conflict"


@pytest.mark.services
def test_a_stopped_server_in_memory_holds_nothing(launcher, pg_store, tmp_path):
    """bob's t on a (in memory) and b; a stops: bob's drop on b frees the name, and b, alone on
    the store again, lets users create in its own catalog."""
    a, b, admin_a, admin_b = bob_table_on_both(launcher, pg_store, tmp_path)
    a.stop()
    session(b, "bob").execute(sql="DROP TABLE memory.s.t")
    assert grants(admin_b, "t") == []
    assert attempt(session(b, "mallory"), "CREATE TABLE memory.s.t (x VARCHAR)")[0] == "ok"


@pytest.mark.services
def test_a_restarted_server_stops_holding_names_it_lost(launcher, pg_store):
    """A server in memory loses bob's t at a restart: it no longer holds the name, so bob's drop
    on the other server frees it; with a database file, its objects keep their holder."""
    env = rbac_env(store_uri=pg_store.new_database())
    a = launcher.start(env=env)
    admin_a = a.admin()
    for sql in ["CREATE SCHEMA s", "CREATE USER bob", "CREATE ROLE makers", "GRANT makers TO USER bob",
                "GRANT USAGE ON SCHEMA s TO makers", "GRANT CREATE TABLE ON SCHEMA s TO makers"]:
        admin_a.execute(sql=sql)
    session(a, "bob").execute(sql="CREATE TABLE memory.s.t (x INT)")
    port = a.port
    a.stop()
    a2 = launcher.start(env=env, port=port)  # the same holder (host and port)
    admin2 = a2.admin()
    row = holders(admin2, "t")["memory.s.t"]  # on record, bob's, held by nobody
    assert (row["owner"], row["holders"], row["on_this_server"]) == ("bob", "", "")
    admin2.execute(sql="DROP TABLE IF EXISTS memory.s.t")  # nobody holds it: freed
    assert grants(admin2, "t") == []


@pytest.mark.services
def test_a_database_files_objects_keep_their_holder_across_restarts(launcher, pg_store, tmp_path):
    """With a database file the holder is an id kept next to it: after a restart on another
    port bob's table is still held there, his and readable by carol, not a conflict."""
    env = rbac_env(store_uri=pg_store.new_database())
    db = tmp_path / "srv.duckdb"
    a = launcher.start(env=env, args=["--database", str(db)])
    admin_a = a.admin()
    for sql in ["CREATE SCHEMA s", "CREATE USER bob", "CREATE USER carol", "CREATE ROLE makers", "CREATE ROLE readers",
                "GRANT makers TO USER bob", "GRANT readers TO USER carol", "GRANT USAGE ON SCHEMA s TO makers",
                "GRANT USAGE ON SCHEMA s TO readers", "GRANT CREATE TABLE ON SCHEMA s TO makers"]:
        admin_a.execute(sql=sql)
    bob = session(a, "bob")
    bob.execute(sql="CREATE TABLE s.t AS SELECT 'kept' AS x")
    bob.execute(sql="GRANT SELECT ON s.t TO readers")
    a.stop()
    a2 = launcher.start(env=env, args=["--database", str(db)])
    assert attempt(session(a2, "carol"), "SELECT x FROM s.t") == ("ok", [{"x": "kept"}])
    assert all(r["on_this_server"] == "held" for r in holders(a2.admin(), "t").values())


@pytest.mark.services
def test_a_store_from_before_holders_marks_every_name_held_by_servers_not_on_record(launcher, pg_store):
    """A store a 2.14 server wrote has no holders: every name with an owner is held by servers
    not on record. A server alone on it works as 2.14 did; while two run, the administrator's
    DROP IF EXISTS on a server without the object is refused (RELEASE NAME frees it)."""
    uri = pg_store.new_database()
    env = rbac_env(store_uri=uri)
    a = launcher.start(env=env)
    admin_a = a.admin()
    for sql in ["CREATE SCHEMA s", "CREATE USER bob", "CREATE USER mallory", "CREATE ROLE makers",
                "GRANT makers TO USER bob", "GRANT makers TO USER mallory",
                "GRANT USAGE ON SCHEMA s TO makers", "GRANT CREATE TABLE ON SCHEMA s TO makers"]:
        admin_a.execute(sql=sql)
    session(a, "bob").execute(sql="CREATE TABLE memory.s.t (x INT)")
    session(a, "bob").execute(sql="CREATE TABLE memory.s.u (x INT)")
    a.stop()
    with psycopg.connect(conninfo=uri) as conn:  # as a 2.14 store: no holders, no marker
        conn.execute(query="DROP TABLE hardcharger_rbac.name_holders")
        conn.execute(query="DROP TABLE hardcharger_rbac.name_holder_servers")
        conn.execute(query="DELETE FROM hardcharger_rbac.meta WHERE key = 'name_holders'")
    b = launcher.start(env=env)
    admin_b = b.admin()
    admin_b.execute(sql="CREATE SCHEMA s")  # the administrator's schema, held by servers not on record too
    assert holders(admin_b, "t")["memory.s.t"]["holders"] == "*"
    # Alone on the store: as 2.14.
    assert attempt(session(b, "bob"), "CREATE TABLE memory.s.t (x INT)")[0] == "ok"
    session(b, "bob").execute(sql="DROP TABLE memory.s.t")
    assert grants(admin_b, "t") == []
    assert attempt(session(b, "mallory"), "CREATE TABLE memory.s.t (x INT)")[0] == "ok"
    # With a second server running: a name only servers not on record hold is refused to
    # DROP IF EXISTS where it is not, and RELEASE NAME frees it.
    c = launcher.start(env=env)
    admin_c = c.admin()
    admin_c.execute(sql="CREATE SCHEMA s")
    assert ("bob", "OWNERSHIP") in grants(admin_c, "u")
    refused = attempt(admin_c, "DROP TABLE IF EXISTS memory.s.u")
    assert refused[0] == "error" and "servers not on record" in refused[1], refused
    assert attempt(admin_c, "RELEASE NAME TABLE memory.s.u")[0] == "ok"
    assert grants(admin_c, "u") == []
    assert attempt(admin_c, "CREATE TABLE memory.s.u (x INT)")[0] == "ok"


@pytest.mark.services
def test_a_server_with_a_large_attached_postgresql_database_starts_in_seconds(launcher, pg_store):
    """A server on a shared store attaches, by init SQL, a PostgreSQL database with a thousand
    tables: it takes up their names in a few statements, not one round trip per object, and
    starts in seconds, the first time and again. The database's system schemas (pg_catalog,
    information_schema) get no records, nor does the server's own instrumentation catalog
    (here a PostgreSQL database with two thousand other tables): they are nobody's objects."""
    import time
    store_uri = pg_store.new_database()
    target = pg_store.new_database()
    own = pg_store.new_database()  # where the server keeps its instrumentation, among many other tables
    with psycopg.connect(conninfo=target) as conn:
        conn.execute(query="CREATE SCHEMA app")
        conn.execute(query="".join(f"CREATE TABLE app.t{i} (x INTEGER);" for i in range(1000)))
    with psycopg.connect(conninfo=own) as conn:
        for s in range(20):
            conn.execute(query=f"CREATE SCHEMA other{s}" + "".join(f"; CREATE TABLE other{s}.t{i} (x INTEGER)"
                                                                  for i in range(100)))
    env = rbac_env(store_uri=store_uri, HARDCHARGER_ENABLE_INSTRUMENTATION="true",
                   HARDCHARGER_INSTRUMENTATION_CATALOG="_instr", HARDCHARGER_INSTRUMENTATION_SCHEMA="hc_instr")
    args = ["--init-sql-commands",
            f"LOAD postgres; ATTACH '{target}' AS pgc (TYPE postgres); ATTACH '{own}' AS _instr (TYPE postgres)"]
    for start in ("first", "again"):
        began = time.monotonic()
        server = launcher.start(env=env, args=args)
        took = time.monotonic() - began
        assert took < 10, (start, took)
        if start == "first":
            server.stop()
    with psycopg.connect(conninfo=store_uri) as conn:
        by_schema = dict(conn.execute(query="SELECT schema_path, count(*) FROM hardcharger_rbac.owners "
                                            "WHERE catalog_name = 'pgc' GROUP BY schema_path").fetchall())
        own_records = conn.execute(query="SELECT count(*) FROM hardcharger_rbac.owners "
                                         "WHERE catalog_name = '_instr'").fetchone()[0]
        assert not any("pg_catalog" in k or "information_schema" in k for k in by_schema), by_schema
        assert own_records == 0  # the server's own catalog: nobody's objects
        assert by_schema.get('["app"]') == 1001, by_schema  # the schema and its thousand tables
        held = conn.execute(query="SELECT count(DISTINCT object_key) FROM hardcharger_rbac.name_holders "
                                  "WHERE catalog_name = 'pgc'").fetchone()[0]
    assert held == sum(by_schema.values()), (held, by_schema)
