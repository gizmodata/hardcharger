"""Servers that share one access-control store (PostgreSQL) but each hold their own DuckDB
catalog (in memory, or a file): the store's records (owner, grants, policies) are keyed by
name, and the same name on two servers is one object to access control. While several servers
share the store, only the administrator creates objects in a server's own catalogs; what users
made there while their server ran alone on the store stays theirs. A name one server's catalog
lacks may be another server's object, so dropping or making it there never forgets that
object's records and never moves its ownership to another principal."""

import time
import uuid

import pytest

from rbac import mint, rbac_env

ELSEWHERE = "sharing this access-control store"
# Several servers share the store: a user's object in a server's own catalog is refused.
RULE = "Use a shared catalog (DuckLake or Iceberg) or ask an administrator"


def attempt(session, sql: str):
    try:
        return ("ok", session.rows(sql=sql))
    except Exception as e:  # noqa: BLE001
        message = str(e)
        return ("ok" if "returned no rows" in message else "error", message)


def synced(admin):
    """`admin`'s server with the store's latest records (a write reads them back), not the
    snapshot it last polled."""
    admin.execute(sql=f"CREATE ROLE sync_{uuid.uuid4().hex[:12]}")
    return admin


def grants(admin, name: str) -> list[tuple]:
    rows = synced(admin).rows(sql="SELECT grantee, privilege FROM hardcharger_grants() "
                          f"WHERE object_name = '{name}' ORDER BY grantee, privilege")
    return [(r["grantee"], r["privilege"]) for r in rows]


SETUP = ["CREATE USER mallory", "CREATE USER bob", "CREATE USER carol",
         "CREATE ROLE makers", "CREATE ROLE readers",
         "GRANT makers TO USER mallory", "GRANT makers TO USER bob", "GRANT readers TO USER carol",
         "GRANT USAGE ON SCHEMA s TO makers", "GRANT USAGE ON SCHEMA s TO readers",
         "GRANT CREATE TABLE, CREATE VIEW, CREATE MACRO, DROP MACRO, CREATE TYPE, DROP TYPE "
         "ON SCHEMA s TO makers",
         "GRANT CREATE SCHEMA ON CATALOG memory TO makers"]


def two_servers(launcher, pg_store, alone=None, b_alone=None, tmp_path=None):
    """Servers a and b on one store, each with schema s in its own catalog. Users make objects
    in a server's own catalog only while it runs alone on the store: `alone(a)` before b starts;
    `b_alone(b)` on b before a starts (b then stops and starts again after `alone`, keeping its
    objects in a database file under `tmp_path`)."""
    env = rbac_env(store_uri=pg_store.new_database())
    if b_alone:
        (tmp_path / "b").mkdir(exist_ok=True)
    b_args = ["--database", str(tmp_path / "b" / "memory.duckdb")] if b_alone else []  # catalog "memory", as a's
    if b_alone:
        b = launcher.start(env=env, args=b_args)
        b.admin().execute(sql="CREATE SCHEMA s")
        for sql in SETUP:
            b.admin().execute(sql=sql)
        b_alone(b)
        b.stop()
    a = launcher.start(env=env)
    admin_a = a.admin()
    admin_a.execute(sql="CREATE SCHEMA s")
    if not b_alone:
        for sql in SETUP:
            admin_a.execute(sql=sql)
    if alone:
        alone(a)
    b = launcher.start(env=env, args=b_args)
    admin_b = b.admin()
    if not b_alone:
        admin_b.execute(sql="CREATE SCHEMA s")
    synced(admin_b)
    return a, b, admin_a, admin_b


def session(server, user: str):
    return server.client(token=mint(user=user)).new_session()


def refused_by_rule(outcome):
    assert outcome[0] == "error" and "403" in outcome[1] and RULE in outcome[1], outcome


def eventually_ok(check, timeout: float = 15) -> bool:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if check():
            return True
        time.sleep(0.2)
    return check()


@pytest.mark.services
@pytest.mark.parametrize("statement", ["CREATE TABLE memory.s.t (x INTEGER)",
                                       "CREATE OR REPLACE TABLE memory.s.t (x INTEGER)",
                                       "CREATE TABLE memory.s.t AS SELECT 'mallory' AS s",
                                       "CREATE VIEW memory.s.t AS SELECT 'mallory' AS s",
                                       "CREATE OR REPLACE VIEW memory.s.t AS SELECT 'mallory' AS s"])
def test_a_name_another_users_table_has_on_another_server_is_refused(launcher, pg_store, statement):
    """Bob's table on server a (made while a ran alone); mallory makes an object of that name on
    server b, where the catalog lacks it: refused, and on server a bob keeps the table and its
    readers."""
    def alone(a):
        bob_a = session(a, "bob")
        bob_a.execute(sql="CREATE TABLE memory.s.t AS SELECT 'bob-secret' AS s")
        bob_a.execute(sql="GRANT SELECT ON memory.s.t TO readers")
    a, b, admin_a, admin_b = two_servers(launcher, pg_store, alone=alone)
    before = grants(admin_a, "t")
    assert before == [("bob", "OWNERSHIP"), ("readers", "SELECT")], before
    refused_by_rule(attempt(session(b, "mallory"), statement))
    assert attempt(admin_b, "SELECT count(*) AS n FROM duckdb_tables() WHERE table_name = 't'")[1] == [{"n": 0}]
    assert attempt(admin_b, "SELECT count(*) AS n FROM duckdb_views() WHERE view_name = 't'")[1] == [{"n": 0}]
    assert grants(admin_a, "t") == before
    assert attempt(session(a, "carol"), "SELECT s FROM memory.s.t") == ("ok", [{"s": "bob-secret"}])
    refused = attempt(session(a, "mallory"), "SELECT s FROM memory.s.t")
    assert refused[0] == "error" and "SELECT" in refused[1], refused


@pytest.mark.services
def test_the_owner_may_not_make_the_name_on_another_server_and_keeps_its_grants(launcher, pg_store):
    """Bob makes his table's name on server b too: refused (only the administrator creates in a
    server's own catalog while servers share the store); his table on a keeps its grants."""
    def alone(a):
        bob_a = session(a, "bob")
        bob_a.execute(sql="CREATE TABLE memory.s.t AS SELECT 'on a' AS s")
        bob_a.execute(sql="GRANT SELECT ON memory.s.t TO readers")
    a, b, admin_a, admin_b = two_servers(launcher, pg_store, alone=alone)
    refused_by_rule(attempt(session(b, "bob"), "CREATE TABLE memory.s.t AS SELECT 'on b' AS s"))
    # ... on a too, now that b runs; the administrator still creates there.
    refused_by_rule(attempt(session(a, "bob"), "CREATE TABLE memory.s.t2 AS SELECT 'on a' AS s"))
    assert attempt(admin_a, "CREATE TABLE memory.s.t3 AS SELECT 'admin' AS s")[0] == "ok"
    assert grants(admin_a, "t") == [("bob", "OWNERSHIP"), ("readers", "SELECT")]
    assert attempt(session(a, "carol"), "SELECT s FROM memory.s.t") == ("ok", [{"s": "on a"}])
    assert attempt(session(a, "bob"), "SELECT s FROM memory.s.t") == ("ok", [{"s": "on a"}])


@pytest.mark.services
def test_an_administrators_schema_on_another_server_keeps_every_grant_under_it(launcher, pg_store):
    """A schema the administrator makes on server b under a name server a has (as a joining
    node of a cluster needs to) keeps the schema's grants and every grant under it."""
    env = rbac_env(store_uri=pg_store.new_database())
    a = launcher.start(env=env)
    admin_a = a.admin()
    for sql in ["CREATE SCHEMA shared", "CREATE TABLE shared.t AS SELECT 'data' AS d",
                "CREATE USER bob", "CREATE USER carol", "CREATE ROLE makers", "CREATE ROLE readers",
                "GRANT makers TO USER bob", "GRANT readers TO USER carol",
                "GRANT USAGE ON SCHEMA shared TO makers", "GRANT USAGE ON SCHEMA shared TO readers",
                "GRANT CREATE VIEW ON SCHEMA shared TO makers", "GRANT SELECT ON shared.t TO readers"]:
        admin_a.execute(sql=sql)
    session(a, "bob").execute(sql="CREATE VIEW memory.shared.v AS SELECT 'bob' AS who")
    session(a, "bob").execute(sql="GRANT SELECT ON memory.shared.v TO readers")
    query = ("SELECT grantee, privilege, object_type, object_name FROM hardcharger_grants() "
             "WHERE schema_name = 'shared' OR object_name = 'shared' ORDER BY ALL")
    before = admin_a.rows(sql=query)
    assert len(before) >= 6, before
    b = launcher.start(env=env)
    b.admin().execute(sql="CREATE SCHEMA shared")
    b.admin().execute(sql="CREATE TABLE shared.t AS SELECT 'data on b' AS d")
    assert synced(admin_a).rows(sql=query) == before
    assert attempt(session(a, "carol"), "SELECT d FROM memory.shared.t") == ("ok", [{"d": "data"}])
    assert attempt(session(a, "carol"), "SELECT who FROM memory.shared.v") == ("ok", [{"who": "bob"}])


@pytest.mark.services
def test_a_users_schema_of_a_taken_name_is_refused(launcher, pg_store):
    """A schema bob made on server a: mallory's schema of that name on server b is refused,
    and bob's schema and what is under it keep their owner and grants."""
    def alone(a):
        bob_a = session(a, "bob")
        bob_a.execute(sql="CREATE SCHEMA memory.bobs")
        bob_a.execute(sql="CREATE TABLE memory.bobs.t AS SELECT 'bob' AS s")
        bob_a.execute(sql="GRANT USAGE ON SCHEMA memory.bobs TO readers")
        bob_a.execute(sql="GRANT SELECT ON memory.bobs.t TO readers")
    a, b, admin_a, _ = two_servers(launcher, pg_store, alone=alone)
    query = ("SELECT grantee, privilege, object_type, object_name FROM hardcharger_grants() "
             "WHERE schema_name = 'bobs' OR object_name = 'bobs' ORDER BY ALL")
    before = admin_a.rows(sql=query)
    refused_by_rule(attempt(session(b, "mallory"), "CREATE SCHEMA memory.bobs"))
    refused_by_rule(attempt(session(b, "mallory"), "CREATE SCHEMA memory.free_name"))
    assert synced(admin_a).rows(sql=query) == before
    assert attempt(session(a, "carol"), "SELECT s FROM memory.bobs.t") == ("ok", [{"s": "bob"}])


@pytest.mark.services
def test_a_rename_onto_a_taken_name_is_refused(launcher, pg_store):
    """Mallory's own table on server b (the administrator's, given to her) renamed to the name
    of bob's table on server a, or to any other name: refused (a rename makes a name in b's own
    catalog), and bob's records stay."""
    def alone(a):
        session(a, "bob").execute(sql="CREATE TABLE memory.s.t AS SELECT 'bob' AS s")
        session(a, "bob").execute(sql="GRANT SELECT ON memory.s.t TO readers")
    a, b, admin_a, admin_b = two_servers(launcher, pg_store, alone=alone)
    before = grants(admin_a, "t")
    admin_b.execute(sql="CREATE TABLE memory.s.mine (x INTEGER)")
    admin_b.execute(sql="ALTER TABLE memory.s.mine OWNER TO mallory")
    mallory_b = session(b, "mallory")
    refused_by_rule(attempt(mallory_b, "ALTER TABLE memory.s.mine RENAME TO t"))
    refused_by_rule(attempt(mallory_b, "ALTER TABLE memory.s.mine RENAME TO elsewhere"))
    assert attempt(mallory_b, "INSERT INTO memory.s.mine VALUES (1)")[0] == "ok"
    assert grants(admin_a, "t") == before
    assert attempt(session(a, "carol"), "SELECT s FROM memory.s.t") == ("ok", [{"s": "bob"}])


@pytest.mark.services
def test_macros_and_types_of_another_servers_name_change_nothing_there(launcher, pg_store):
    """Macros and types have no owner records: bob's, made on server a while it ran alone, stay as
    they are there. Servers that are no cluster don't copy them to each other, so mallory makes
    none on server b (nor bob on a) while they share the store."""
    def alone(a):
        bob = session(a, "bob")
        bob.execute(sql="CREATE MACRO memory.s.fee(x) AS x * 2")
        bob.execute(sql="CREATE TYPE memory.s.mood AS ENUM ('ok', 'great')")
    a, b, admin_a, _ = two_servers(launcher, pg_store, alone=alone)
    bob_a = session(a, "bob")
    store_before = admin_a.rows(sql="SELECT * FROM hardcharger_grants() ORDER BY ALL")
    mallory_b = session(b, "mallory")
    refused_by_rule(attempt(mallory_b, "CREATE MACRO memory.s.fee(x) AS 0"))
    refused_by_rule(attempt(mallory_b, "CREATE TYPE memory.s.mood AS ENUM ('bad')"))
    refused_by_rule(attempt(bob_a, "CREATE OR REPLACE MACRO memory.s.fee(x) AS 0"))
    refused_by_rule(attempt(mallory_b, "CREATE SEQUENCE memory.s.seq"))
    assert synced(admin_a).rows(sql="SELECT * FROM hardcharger_grants() ORDER BY ALL") == store_before
    assert attempt(bob_a, "SELECT memory.s.fee(10) AS f") == ("ok", [{"f": 20}])
    assert attempt(bob_a, "SELECT enum_range(NULL::memory.s.mood) AS v") == ("ok", [{"v": ["ok", "great"]}])


@pytest.mark.services
def test_a_name_whose_drop_could_not_be_cleaned_up_here_is_cleaned_by_its_next_creation(launcher, pg_store):
    """On a shared store, a name this server dropped while the store did not answer still
    has its old records: they are known to be left over (this server dropped the object), so
    the next creation here forgets them first, as on a store no other server shares."""
    import psycopg

    env = rbac_env(store_uri=pg_store.new_database())
    a = launcher.start(env={**env, "HARDCHARGER_RBAC_STORE_TIMEOUT_SECONDS": "1"})
    admin_a = a.admin()
    for sql in ["CREATE SCHEMA s", "CREATE USER bob", "CREATE USER carol", "CREATE ROLE makers",
                "CREATE ROLE readers", "GRANT makers TO USER bob", "GRANT readers TO USER carol",
                "GRANT USAGE ON SCHEMA s TO makers", "GRANT USAGE ON SCHEMA s TO readers",
                "GRANT CREATE TABLE ON SCHEMA s TO makers"]:
        admin_a.execute(sql=sql)
    bob_a = session(a, "bob")
    bob_a.execute(sql="CREATE TABLE memory.s.t AS SELECT 'old' AS s")
    bob_a.execute(sql="GRANT SELECT ON memory.s.t TO readers")
    with psycopg.connect(conninfo=env["HARDCHARGER_RBAC_STORE_URI"]) as blocker:
        blocker.execute(query="LOCK TABLE hardcharger_rbac.meta IN ACCESS EXCLUSIVE MODE")
        bob_a.execute(sql="DROP TABLE memory.s.t")  # its records stay: the store did not answer
        blocker.rollback()
    deadline = time.monotonic() + 15
    while True:
        outcome = attempt(admin_a, "CREATE TABLE memory.s.t AS SELECT 'new' AS s")
        if outcome[0] == "ok" or "store unavailable" not in outcome[1] or time.monotonic() > deadline:
            break
        time.sleep(0.1)
    assert outcome[0] == "ok", outcome
    assert ("readers", "SELECT") not in grants(admin_a, "t"), grants(admin_a, "t")
    assert ("bob", "OWNERSHIP") not in grants(admin_a, "t"), grants(admin_a, "t")
    refused = attempt(session(a, "carol"), "SELECT s FROM memory.s.t")
    assert refused[0] == "error", refused


def owners_of(admin, name: str) -> list[tuple]:
    return [g for g in grants(admin, name) if g[1] == "OWNERSHIP"]


@pytest.mark.services
def test_an_administrators_create_of_a_name_another_user_holds_is_refused_until_freed(launcher, pg_store):
    """Mallory's table on server a (made while it ran alone); the administrator makes a table of
    that name on server b: refused (a permission error naming her and the way to free the name),
    never an object of the administrator's that she owns. A DROP TABLE IF EXISTS on server b
    would leave a's table without records: refused; the administrator drops it on a, then makes
    it on b: the administrator's, and mallory may not read or write it."""
    def alone(a):
        session(a, "mallory").execute(sql="CREATE TABLE memory.s.payroll (x INTEGER)")
    a, b, admin_a, admin_b = two_servers(launcher, pg_store, alone=alone)
    refused = attempt(admin_b, "CREATE TABLE memory.s.payroll (name VARCHAR, salary INTEGER)")
    assert refused[0] == "error" and "permission_denied" in refused[1] and "user mallory" in refused[1], refused
    assert "DROP TABLE IF EXISTS memory.s.payroll" in refused[1], refused
    assert owners_of(admin_b, "payroll") == [("mallory", "OWNERSHIP")]
    refused = attempt(admin_b, "DROP TABLE IF EXISTS s.payroll")  # two-part: the name in the session's catalog
    assert refused[0] == "error" and "RELEASE NAME TABLE memory.s.payroll" in refused[1], refused
    admin_a.execute(sql="DROP TABLE memory.s.payroll")  # where it is: frees the name
    synced(admin_b)
    admin_b.execute(sql="CREATE TABLE memory.s.payroll (name VARCHAR, salary INTEGER)")
    admin_b.execute(sql="INSERT INTO memory.s.payroll VALUES ('ceo', 999000)")
    assert owners_of(admin_b, "payroll") == []  # the administrator's: no user owns it
    mallory_b = session(b, "mallory")
    for sql in ["SELECT * FROM memory.s.payroll", "INSERT INTO memory.s.payroll VALUES ('m', 1)"]:
        got = attempt(mallory_b, sql)
        assert got[0] == "error" and "permission_denied" in got[1], (sql, got)


@pytest.mark.services
def test_names_left_by_a_lost_catalog_stay_theirs_until_an_administrator_frees_them(launcher, pg_store):
    """One server, a PostgreSQL store, an in-memory catalog: mallory's tables are lost at a
    restart. The administrator's own schema keeps its records; mallory's names are refused to
    the administrator and to bob, and to mallory once CREATE TABLE is revoked from her (owning
    a name's records is no right to make it); a one-part DROP TABLE IF EXISTS frees a name."""
    env = rbac_env(store_uri=pg_store.new_database())
    a = launcher.start(env=env)
    admin = a.admin()
    for sql in ["CREATE SCHEMA s", "CREATE USER mallory", "CREATE USER bob", "CREATE ROLE makers",
                "GRANT makers TO USER mallory", "GRANT makers TO USER bob",
                "GRANT USAGE ON SCHEMA s TO makers", "GRANT CREATE TABLE ON SCHEMA s TO makers"]:
        admin.execute(sql=sql)
    mallory = session(a, "mallory")
    for name in ("payroll", "orders", "mine"):
        mallory.execute(sql=f"CREATE TABLE memory.s.{name} (x INTEGER)")
    a.stop()
    a2 = launcher.start(env=env)
    admin2 = a2.admin()
    admin2.execute(sql="CREATE SCHEMA s")  # the administrator's schema: its grants stay
    assert attempt(session(a2, "bob"), "CREATE TABLE memory.s.other (x INTEGER)")[0] == "ok"
    refused = attempt(admin2, "CREATE TABLE memory.s.payroll (name VARCHAR, salary INTEGER)")
    assert refused[0] == "error" and "permission_denied" in refused[1] and "user mallory" in refused[1], refused
    refused = attempt(session(a2, "bob"), "CREATE TABLE memory.s.orders (x INTEGER)")
    assert refused[0] == "error" and "permission_denied" in refused[1] and "user mallory" in refused[1], refused
    admin2.execute(sql="USE memory.s")
    admin2.execute(sql="DROP TABLE IF EXISTS payroll")  # one-part
    admin2.execute(sql="CREATE TABLE memory.s.payroll (name VARCHAR, salary INTEGER)")
    assert owners_of(admin2, "payroll") == []
    assert attempt(session(a2, "mallory"), "SELECT * FROM memory.s.payroll")[0] == "error"
    # Her own name, while she may create tables: hers again; after the REVOKE: refused.
    admin2.execute(sql="REVOKE CREATE TABLE ON SCHEMA s FROM makers")
    refused = attempt(session(a2, "mallory"), "CREATE TABLE memory.s.mine (x INTEGER)")
    assert refused[0] == "error" and "CREATE TABLE" in refused[1], refused


def bob_keeps_t(a, admin_a, before, schema: str = "s"):
    assert grants(admin_a, "t") == before
    assert attempt(session(a, "mallory"), f"SELECT * FROM memory.{schema}.t")[0] == "error"
    assert attempt(session(a, "carol"), f"SELECT * FROM memory.{schema}.t") == ("ok", [{"x": "bob on a"}])


def grant_mallory(admin, *privileges: str, schema: str = "s"):
    admin.execute(sql="CREATE ROLE helpers")
    admin.execute(sql=f"GRANT {', '.join(privileges)} ON SCHEMA {schema} TO helpers")
    admin.execute(sql="GRANT helpers TO USER mallory")


def refused_as_held(outcome, owner: str = "user bob"):
    assert outcome[0] == "error" and "403" in outcome[1] and ELSEWHERE in outcome[1] and owner in outcome[1], outcome


@pytest.mark.services
@pytest.mark.parametrize("in_transaction", [False, True], ids=["autocommit", "transaction"])
def test_a_drop_by_someone_other_than_the_owner_keeps_the_names_records(launcher, pg_store, tmp_path, in_transaction):
    """mallory may drop tables in s (not own them): her DROP of bob's table on server b removes
    b's copy only; bob keeps the name's owner and grants (so his table on server a stays his,
    and carol still reads it). Making the name on b again is refused to her and to bob alike,
    also in one transaction."""
    def droppers(b):
        b.admin().execute(sql="CREATE ROLE droppers")
        b.admin().execute(sql="GRANT DROP TABLE ON SCHEMA s TO droppers")
        b.admin().execute(sql="GRANT droppers TO USER mallory")
    a, b, admin_a, admin_b, before = bobs_on_both(launcher, pg_store, tmp_path, extra_b=droppers)
    m = session(b, "mallory")
    if in_transaction:
        m.execute(sql="BEGIN")
    assert attempt(m, "DROP TABLE memory.s.t")[0] == "ok"
    refused_by_rule(attempt(m, "CREATE TABLE memory.s.t (x VARCHAR)"))
    if in_transaction:
        attempt(m, "ROLLBACK")
        assert attempt(m, "BEGIN")[0] == "ok"
        assert attempt(m, "DROP TABLE memory.s.t")[0] == "ok"
        assert attempt(m, "COMMIT")[0] == "ok"
    assert attempt(admin_b, "SELECT count(*) AS n FROM duckdb_tables() WHERE table_name = 't'") == ("ok", [{"n": 0}])
    assert grants(admin_a, "t") == before
    assert attempt(session(a, "mallory"), "SELECT * FROM memory.s.t")[0] == "error"
    assert attempt(session(a, "carol"), "SELECT * FROM memory.s.t") == ("ok", [{"x": "bob on a"}])
    synced(admin_b)
    refused_by_rule(attempt(session(b, "bob"), "CREATE TABLE memory.s.t (x VARCHAR)"))
    assert grants(admin_a, "t") == before


def bobs_on_both(launcher, pg_store, tmp_path, kind: str = "TABLE", schema: str = "s", extra_b=None, extra_a=None):
    """bob's `kind` t in `schema` on server a (a row, SELECT to readers) and on server b, each
    made while its server ran alone on the store; then both run."""
    def b_alone(b):
        if extra_b:
            extra_b(b)
        session(b, "bob").execute(sql=f"CREATE {kind} memory.{schema}.t AS SELECT 'bob on b' AS x")

    def alone(a):
        if extra_a:
            extra_a(a)
        bob_a = session(a, "bob")
        if kind == "TABLE":
            bob_a.execute(sql=f"CREATE TABLE memory.{schema}.t (x VARCHAR)")
            bob_a.execute(sql=f"INSERT INTO memory.{schema}.t VALUES ('bob on a')")
        else:
            bob_a.execute(sql=f"CREATE VIEW memory.{schema}.t AS SELECT 'bob on a' AS x")
        bob_a.execute(sql=f"GRANT SELECT ON memory.{schema}.t TO ROLE readers")
    a, b, admin_a, admin_b = two_servers(launcher, pg_store, alone=alone, b_alone=b_alone, tmp_path=tmp_path)
    before = grants(admin_a, "t")
    assert ("bob", "OWNERSHIP") in before and ("readers", "SELECT") in before, before
    return a, b, admin_a, admin_b, before


@pytest.mark.services
@pytest.mark.parametrize("kind", ["TABLE", "VIEW"])
def test_a_create_or_replace_by_someone_other_than_the_owner_is_refused(launcher, pg_store, tmp_path, kind):
    """mallory may drop and create tables and views in s: her CREATE OR REPLACE of bob's object
    on server b is refused, and bob's object there stays; bob's own is refused too while the
    servers share the store."""
    a, b, admin_a, admin_b, before = bobs_on_both(launcher, pg_store, tmp_path, kind=kind)
    grant_mallory(admin_a, "DROP TABLE", "DROP VIEW")
    synced(admin_b)
    m = session(b, "mallory")
    refused_by_rule(attempt(m, f"CREATE OR REPLACE {kind} memory.s.t AS SELECT 'mallory' AS x"))
    assert attempt(admin_b, "SELECT x FROM memory.s.t") == ("ok", [{"x": "bob on b"}])
    bob_keeps_t(a, admin_a, before)
    refused_by_rule(attempt(session(b, "bob"), f"CREATE OR REPLACE {kind} memory.s.t AS SELECT 'bob again' AS x"))
    bob_keeps_t(a, admin_a, before)


@pytest.mark.services
@pytest.mark.parametrize("kind", ["TABLE", "VIEW"])
@pytest.mark.parametrize("in_transaction", [False, True], ids=["autocommit", "transaction"])
def test_a_rename_by_someone_other_than_the_owner_is_refused(launcher, pg_store, tmp_path, kind, in_transaction):
    """mallory may alter tables and views in s: her RENAME of bob's object on server b would make
    a name in b's own catalog: refused, and bob keeps his object and its records."""
    a, b, admin_a, admin_b, before = bobs_on_both(launcher, pg_store, tmp_path, kind=kind)
    grant_mallory(admin_a, "ALTER TABLE", "ALTER VIEW")
    synced(admin_b)
    m = session(b, "mallory")
    if in_transaction:
        m.execute(sql="BEGIN")
    refused_by_rule(attempt(m, f"ALTER {kind} memory.s.t RENAME TO t_moved"))
    if in_transaction:
        attempt(m, "ROLLBACK")
    assert grants(admin_a, "t_moved") == []
    assert attempt(admin_b, "SELECT x FROM memory.s.t") == ("ok", [{"x": "bob on b"}])
    bob_keeps_t(a, admin_a, before)


@pytest.mark.services
def test_a_schema_owners_cascade_keeps_what_others_own_in_it(launcher, pg_store, tmp_path):
    """mallory owns schema ms on both servers and lets makers create in it; bob made ms.t on
    both. Her DROP SCHEMA ms CASCADE on server b forgets her own table there, but bob's t keeps
    his records; she makes the schema on b again no more."""
    def mallorys(where):
        def make(srv):
            m = session(srv, "mallory")
            m.execute(sql="CREATE SCHEMA memory.ms")
            m.execute(sql="GRANT USAGE, CREATE TABLE, CREATE VIEW ON SCHEMA memory.ms TO ROLE makers")
            m.execute(sql="GRANT USAGE ON SCHEMA memory.ms TO ROLE readers")
            if where == "b":
                m.execute(sql="CREATE TABLE memory.ms.own (x INT)")
        return make
    a, b, admin_a, admin_b, before = bobs_on_both(launcher, pg_store, tmp_path, schema="ms",
                                                  extra_b=mallorys("b"), extra_a=mallorys("a"))
    m = session(b, "mallory")
    assert attempt(m, "DROP SCHEMA memory.ms CASCADE")[0] == "ok"
    assert grants(admin_a, "own") == []
    refused_by_rule(attempt(m, "CREATE SCHEMA memory.ms"))
    bob_keeps_t(a, admin_a, before, schema="ms")


@pytest.mark.services
def test_set_schema_and_schema_rename_move_no_records(launcher, pg_store, tmp_path):
    """DuckDB has no ALTER ... SET SCHEMA nor ALTER SCHEMA ... RENAME: they fail and move no records."""
    a, b, admin_a, admin_b, before = bobs_on_both(launcher, pg_store, tmp_path)
    grant_mallory(admin_a, "ALTER TABLE")
    synced(admin_b)
    m = session(b, "mallory")
    for sql in ["ALTER TABLE memory.s.t SET SCHEMA main", "ALTER SCHEMA memory.s RENAME TO s2"]:
        for who in (m, admin_b):
            assert attempt(who, sql)[0] == "error", sql
    bob_keeps_t(a, admin_a, before)


@pytest.mark.services
def test_the_owner_and_the_administrator_still_free_a_name(launcher, pg_store, tmp_path):
    """bob's own drops free a name once no server holds it any more (each server's copy gone);
    the administrator's DROP ... IF EXISTS frees a name no other server holds, and the
    administrator drops it where it is."""
    def b_alone(b):
        session(b, "bob").execute(sql="CREATE TABLE memory.s.t (x VARCHAR)")

    def alone(a):
        for name in ("t", "v"):
            session(a, "bob").execute(sql=f"CREATE TABLE memory.s.{name} (x VARCHAR)")
    a, b, admin_a, admin_b = two_servers(launcher, pg_store, alone=alone, b_alone=b_alone, tmp_path=tmp_path)
    session(b, "bob").execute(sql="DROP TABLE memory.s.t")
    assert ("bob", "OWNERSHIP") in grants(admin_a, "t")  # a still holds t
    session(a, "bob").execute(sql="DROP TABLE memory.s.t")
    assert grants(admin_a, "t") == []
    synced(admin_b)
    assert attempt(admin_b, "CREATE TABLE memory.s.t (x VARCHAR)")[0] == "ok"
    assert owners_of(admin_b, "t") == []
    assert attempt(admin_b, "DROP TABLE IF EXISTS memory.s.v")[0] == "error"  # a holds v
    assert attempt(admin_b, "RELEASE NAME TABLE memory.s.v")[0] == "error"  # and runs
    admin_a.execute(sql="DROP TABLE memory.s.v")
    assert grants(admin_a, "v") == []
    synced(admin_b)
    assert attempt(admin_b, "CREATE TABLE memory.s.v (x VARCHAR)")[0] == "ok"


@pytest.mark.services
def test_a_schema_made_outside_access_control_cannot_be_claimed_from_another_server(launcher, pg_store, tmp_path):
    """Server a's init SQL makes schemas `shared` (bob makes a table in it later) and `quiet`
    (a table of the init SQL's in it) and a view main.iv, and server a attaches a DuckDB file holding schema
    `filed`, all without an owner on record. Each becomes the administrator's: she gets no
    schema owner's rights over what is in them on server a, and while server b runs she makes
    no schema of those names there (nor any other)."""
    import duckdb
    filed = tmp_path / "filed.duckdb"
    with duckdb.connect(str(filed)) as connection:
        connection.execute(query="CREATE SCHEMA filed.filed; CREATE TABLE filed.filed.t AS SELECT 'from the file' AS x")
    env = rbac_env(store_uri=pg_store.new_database())
    a = launcher.start(env=env, args=["--init-sql-commands",
                                      "CREATE SCHEMA shared; CREATE SCHEMA quiet; CREATE TABLE quiet.cfg AS SELECT 1 AS x; "
                                      "CREATE VIEW main.iv AS SELECT 1 AS x"])
    admin_a = a.admin()
    for sql in ["CREATE USER mallory", "CREATE USER bob", "CREATE USER carol", "CREATE ROLE makers", "CREATE ROLE readers",
                "GRANT makers TO USER mallory", "GRANT makers TO USER bob", "GRANT readers TO USER carol",
                "GRANT USAGE ON CATALOG memory TO makers", "GRANT USAGE ON CATALOG memory TO readers",
                "GRANT CREATE TABLE, CREATE VIEW, CREATE SCHEMA ON CATALOG memory TO makers"]:
        admin_a.execute(sql=sql)
    admin_a.execute(sql=f"ATTACH '{filed}' AS lake_file")
    for sql in ["GRANT USAGE ON CATALOG lake_file TO makers", "GRANT CREATE SCHEMA ON CATALOG lake_file TO makers"]:
        admin_a.execute(sql=sql)
    bob = session(a, "bob")
    bob.execute(sql="CREATE TABLE memory.shared.t (x VARCHAR)")
    bob.execute(sql="INSERT INTO memory.shared.t VALUES ('bob on a')")
    bob.execute(sql="GRANT SELECT ON memory.shared.t TO ROLE readers")
    b = launcher.start(env=env)
    admin_b = b.admin()
    admin_b.execute(sql=f"ATTACH '{tmp_path / 'empty.duckdb'}' AS lake_file")
    m_b = session(b, "mallory")
    for schema in ["memory.shared", "memory.quiet", "lake_file.filed", "memory.other"]:
        refused_by_rule(attempt(m_b, f"CREATE SCHEMA {schema}"))
    refused_by_rule(attempt(m_b, "CREATE VIEW memory.main.iv AS SELECT 2 AS x"))
    # The init SQL's view still reads with each reader's own rights (no owner's body on record).
    admin_a.execute(sql="GRANT SELECT ON memory.main.iv TO ROLE readers")
    assert attempt(session(a, "carol"), "SELECT x FROM memory.main.iv") == ("ok", [{"x": 1}])
    m_a = session(a, "mallory")
    assert attempt(m_a, "GRANT SELECT ON memory.shared.t TO ROLE makers")[0] == "error"
    assert attempt(m_a, "SELECT * FROM memory.shared.t")[0] == "error"
    assert attempt(m_a, "DROP TABLE memory.shared.t")[0] == "error"
    assert attempt(m_a, "DROP TABLE memory.quiet.cfg")[0] == "error"
    assert attempt(session(a, "carol"), "SELECT * FROM memory.shared.t") == ("ok", [{"x": "bob on a"}])
    # The administrator still frees such a name, where it is (server a holds it), and may then
    # make it on b.
    assert attempt(admin_b, "DROP SCHEMA IF EXISTS memory.quiet")[0] == "error"
    admin_a.execute(sql="DROP SCHEMA memory.quiet CASCADE")
    synced(admin_b)
    assert attempt(admin_b, "CREATE SCHEMA memory.quiet")[0] == "ok"


@pytest.mark.services
def test_a_schema_owner_grants_nothing_on_another_users_object_in_it(launcher, pg_store):
    """As in PostgreSQL: mallory owns schema ms and lets makers create in it; she may drop
    bob's table there, but not hand out rights to it (nor read it)."""
    def alone(a):
        m = session(a, "mallory")
        m.execute(sql="CREATE SCHEMA memory.ms")
        m.execute(sql="GRANT USAGE, CREATE TABLE ON SCHEMA memory.ms TO ROLE makers")
        m.execute(sql="CREATE TABLE memory.ms.own (x INT)")
        session(a, "bob").execute(sql="CREATE TABLE memory.ms.t AS SELECT 'bob' AS x")
    a, b, admin_a, admin_b = two_servers(launcher, pg_store, alone=alone)
    m = session(a, "mallory")
    assert attempt(m, "GRANT SELECT ON memory.ms.t TO ROLE makers")[0] == "error"
    assert attempt(m, "SELECT * FROM memory.ms.t")[0] == "error"
    assert attempt(m, "GRANT SELECT ON memory.ms.own TO ROLE readers")[0] == "ok"
    assert attempt(m, "DROP TABLE memory.ms.t")[0] == "ok"


@pytest.mark.services
def test_a_sqlite_catalog_each_server_attaches_is_held_per_server(launcher, pg_store, tmp_path):
    """Each server attaches its own SQLite file as `lite`: a name there is one per server, like
    a DuckDB catalog's, so while both run mallory makes no table there (bob's name or another),
    and bob's table on server a stays his."""
    def alone(a):
        a.admin().execute(sql=f"ATTACH '{tmp_path / 'srv0.sqlite'}' AS lite (TYPE sqlite)")
        for sql in ["GRANT USAGE ON SCHEMA lite.main TO makers", "GRANT USAGE ON SCHEMA lite.main TO readers",
                    "GRANT CREATE TABLE ON SCHEMA lite.main TO makers"]:
            a.admin().execute(sql=sql)
        bob = session(a, "bob")
        bob.execute(sql="CREATE TABLE lite.main.t (x VARCHAR)")
        bob.execute(sql="INSERT INTO lite.main.t VALUES ('bob on a')")
        bob.execute(sql="GRANT SELECT ON lite.main.t TO ROLE readers")
    a, b, admin_a, admin_b = two_servers(launcher, pg_store, alone=alone)
    admin_b.execute(sql=f"ATTACH '{tmp_path / 'srv1.sqlite'}' AS lite (TYPE sqlite)")
    for name in ("t", "other"):
        refused_by_rule(attempt(session(b, "mallory"), f"CREATE TABLE lite.main.{name} (x VARCHAR)"))
    assert attempt(session(a, "mallory"), "SELECT * FROM lite.main.t")[0] == "error"
    assert attempt(session(a, "carol"), "SELECT * FROM lite.main.t") == ("ok", [{"x": "bob on a"}])
