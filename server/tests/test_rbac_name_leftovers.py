"""A server alone on a PostgreSQL access-control store: once an object is gone, its name is
free, whoever dropped it (its owner, the administrator, or a user with the DROP privilege), and
the next object of that name starts with none of the old owner, grants, row policies or masks.
Names an earlier version left with records and no object can be made again too. A name another
server may still have (running, or stopped with its database file) stays its owner's."""

import psycopg
import pytest

from rbac import rbac_env
from test_rbac_name_holders import holders
from test_rbac_shared_store_names import ELSEWHERE, attempt, grants, refused_by_rule, session, synced

SETUP = ["CREATE SCHEMA s", "CREATE USER bob", "CREATE USER mallory", "CREATE USER carol",
         "CREATE ROLE makers", "CREATE ROLE readers", "GRANT makers TO USER bob", "GRANT makers TO USER mallory",
         "GRANT readers TO USER carol", "GRANT USAGE ON SCHEMA s TO readers",
         "GRANT USAGE, CREATE TABLE, CREATE VIEW, DROP TABLE, DROP VIEW, ALTER TABLE ON SCHEMA s TO makers"]
KINDS = ["TABLE", "VIEW"]


def alone(launcher, uri: str, tmp_path, setup: bool = True):
    """A server alone on the store at `uri`, with a database file (catalog v)."""
    server = launcher.start(env=rbac_env(store_uri=uri), args=["--database", str(tmp_path / "v.duckdb")])
    admin = server.admin()
    if setup:
        for sql in SETUP + ["GRANT CREATE SCHEMA ON CATALOG v TO makers"]:
            admin.execute(sql=sql)
    return server, admin


def as_2_14_wrote_it(uri: str) -> None:
    """The store without holders, as a version before 2.15 left it."""
    with psycopg.connect(conninfo=uri) as conn:
        conn.execute(query="DROP TABLE hardcharger_rbac.name_holders")
        conn.execute(query="DROP TABLE hardcharger_rbac.name_holder_servers")
        conn.execute(query="DELETE FROM hardcharger_rbac.meta WHERE key = 'name_holders'")


def leave_records(uri: str, name: str, unknown_holder: bool) -> None:
    """What 2.15.1 left of a name a non-owner dropped: its owner and grants, no holder, or on an
    upgraded store the one that stands for servers not on record. (Written while no server runs.)"""
    with psycopg.connect(conninfo=uri) as conn:
        rows = conn.execute(query="DELETE FROM hardcharger_rbac.name_holders WHERE object_name = %s "
                                  "RETURNING object_key, catalog_name, schema_path, object_name, object_type",
                            params=[name]).fetchall()
        assert len(rows) == 1, rows
        if unknown_holder:
            conn.execute(query="INSERT INTO hardcharger_rbac.name_holders (object_key, catalog_name, schema_path, "
                               "object_name, object_type, server) VALUES (%s, %s, %s, %s, %s, '*')", params=rows[0])


def drop_outside_access_control(launcher, tmp_path) -> None:
    """s.t goes from the database file, by a server with no access-control store."""
    server = launcher.start(args=["--database", str(tmp_path / "v.duckdb")])
    ok(server.admin(), "DROP TABLE s.t")
    server.stop()


def ok(session_, sql: str):
    outcome = attempt(session_, sql)
    assert outcome[0] == "ok", (sql, outcome)
    return outcome[1]


def refused(session_, sql: str, *why: str) -> str:
    outcome = attempt(session_, sql)
    assert outcome[0] == "error" and "permission_denied" in outcome[1], (sql, outcome)
    for text in why:
        assert text in outcome[1], (sql, outcome)
    return outcome[1]


@pytest.mark.services
@pytest.mark.parametrize(argnames="upgraded", argvalues=[False, True], ids=["new store", "upgraded store"])
@pytest.mark.parametrize(argnames="again", argvalues=["mallory", "admin"])
@pytest.mark.parametrize(argnames="kind", argvalues=KINDS)
def test_a_non_owners_drop_frees_the_name(launcher, pg_store, tmp_path, kind, again, upgraded):
    uri = pg_store.new_database()
    server, admin = alone(launcher=launcher, uri=uri, tmp_path=tmp_path)
    ok(session(server, "bob"), f"CREATE {kind} s.t AS SELECT 1 AS x")
    ok(session(server, "bob"), "GRANT SELECT ON s.t TO readers")
    if upgraded:
        server.stop()
        as_2_14_wrote_it(uri=uri)
        server, admin = alone(launcher=launcher, uri=uri, tmp_path=tmp_path, setup=False)
        assert "*" in holders(admin, "t")["v.s.t"]["holders"]
    assert ok(session(server, "carol"), "SELECT x FROM s.t") == [{"x": 1}]
    ok(session(server, "mallory"), f"DROP {kind} s.t")
    maker = admin if again == "admin" else session(server, "mallory")
    if upgraded:
        # Recorded before the store kept holders: another server may have one of that name, so
        # the administrator says it is free.
        assert ("bob", "OWNERSHIP") in grants(admin, "t")
        said = refused(maker, f"CREATE {kind} s.t AS SELECT 2 AS x", "servers not on record")
        assert f"RELEASE NAME {kind} v.s.t" in said, said
        ok(admin, f"RELEASE NAME {kind} v.s.t")
    assert grants(admin, "t") == [] and holders(admin, "t") == {}
    ok(maker, f"CREATE OR REPLACE {kind} s.t AS SELECT 2 AS x" if again == "admin" else
       f"CREATE {kind} s.t AS SELECT 2 AS x")
    assert grants(admin, "t") == ([] if again == "admin" else [("mallory", "OWNERSHIP")])
    assert ok(maker, "SELECT x FROM s.t") == [{"x": 2}]
    refused(session(server, "carol"), "SELECT x FROM s.t", "SELECT")
    refused(session(server, "bob"), "SELECT x FROM s.t", "SELECT")


@pytest.mark.services
def test_the_new_object_has_none_of_the_old_policies(launcher, pg_store, tmp_path):
    server, admin = alone(launcher=launcher, uri=pg_store.new_database(), tmp_path=tmp_path)
    ok(session(server, "bob"), "CREATE TABLE s.t AS SELECT 'secret' AS x")
    for sql in ["GRANT SELECT ON s.t TO readers",
                "CREATE ROW POLICY none_at_all ON s.t TO readers USING (false)",
                "CREATE MASKING POLICY hide AS (val VARCHAR) RETURNS VARCHAR -> '***'",
                "ALTER TABLE s.t MODIFY COLUMN x SET MASKING POLICY hide"]:
        ok(admin, sql)
    assert ok(session(server, "carol"), "SELECT x FROM s.t") == []
    ok(session(server, "mallory"), "DROP TABLE s.t")
    ok(session(server, "mallory"), "CREATE TABLE s.t AS SELECT 'plain' AS x")
    ok(session(server, "mallory"), "GRANT SELECT ON s.t TO readers")
    assert ok(session(server, "carol"), "SELECT x FROM s.t") == [{"x": "plain"}]


@pytest.mark.services
@pytest.mark.parametrize(argnames="unknown_holder", argvalues=[False, True], ids=["no holder", "servers not on record"])
@pytest.mark.parametrize(argnames="again", argvalues=["mallory", "admin", "rename"])
def test_a_name_already_stuck_can_be_made_again(launcher, pg_store, tmp_path, again, unknown_holder):
    uri = pg_store.new_database()
    server, admin = alone(launcher=launcher, uri=uri, tmp_path=tmp_path)
    ok(session(server, "bob"), "CREATE TABLE s.t (x INTEGER)")
    ok(session(server, "bob"), "GRANT SELECT ON s.t TO readers")
    ok(admin, "DROP TABLE s.t")
    ok(session(server, "bob"), "CREATE TABLE s.t (x INTEGER)")
    ok(session(server, "bob"), "GRANT SELECT ON s.t TO readers")
    server.stop()
    leave_records(uri=uri, name="t", unknown_holder=unknown_holder)
    drop_outside_access_control(launcher=launcher, tmp_path=tmp_path)
    server, admin = alone(launcher=launcher, uri=uri, tmp_path=tmp_path, setup=False)
    assert grants(admin, "t") == [("bob", "OWNERSHIP"), ("readers", "SELECT")]
    row = holders(admin, "t")["v.s.t"]
    assert (row["owner"], row["holders"], row["on_this_server"]) == ("bob", "*" if unknown_holder else "", "")
    # Dropping nothing frees nothing for a user.
    attempt(session(server, "mallory"), "DROP TABLE IF EXISTS s.t")
    assert ("bob", "OWNERSHIP") in grants(admin, "t")
    maker = admin if again == "admin" else session(server, "mallory")
    if again == "rename":
        ok(maker, "CREATE TABLE s.tmp AS SELECT 2 AS x")
    if unknown_holder or again != "admin":
        # No holder on record is no proof that no server has the object: a user's new object
        # never takes the name, and the administrator's not one held by servers not on record.
        said = refused(maker, "ALTER TABLE s.tmp RENAME TO t" if again == "rename" else "CREATE TABLE s.t AS SELECT 2 AS x",
                       *(["servers not on record", "RELEASE NAME"] if unknown_holder else ["administrator"]))
        assert "another one" not in said or unknown_holder, said
        assert grants(admin, "t") == [("bob", "OWNERSHIP"), ("readers", "SELECT")]
        ok(admin, "RELEASE NAME TABLE v.s.t")
        assert grants(admin, "t") == []
    if again == "rename":
        ok(maker, "ALTER TABLE s.tmp RENAME TO t")
    else:
        ok(maker, "CREATE TABLE s.t AS SELECT 2 AS x")
    assert grants(admin, "t") == ([] if again == "admin" else [("mallory", "OWNERSHIP")])
    assert "*" not in holders(admin, "t")["v.s.t"]["holders"]
    refused(session(server, "carol"), "SELECT x FROM s.t", "SELECT")


@pytest.mark.services
def test_a_failed_create_puts_the_left_over_records_back(launcher, pg_store, tmp_path):
    uri = pg_store.new_database()
    server, admin = alone(launcher=launcher, uri=uri, tmp_path=tmp_path)
    ok(session(server, "bob"), "CREATE TABLE s.t (x INTEGER)")
    ok(session(server, "bob"), "GRANT SELECT ON s.t TO readers")
    server.stop()
    leave_records(uri=uri, name="t", unknown_holder=False)
    drop_outside_access_control(launcher=launcher, tmp_path=tmp_path)
    server, admin = alone(launcher=launcher, uri=uri, tmp_path=tmp_path, setup=False)
    before = grants(admin, "t")
    failed = attempt(admin, "CREATE TABLE s.t AS SELECT CAST(range::VARCHAR || 'x' AS INTEGER) AS x FROM range(3)")
    assert failed[0] == "error" and "permission_denied" not in failed[1], failed
    assert grants(admin, "t") == before and holders(admin, "t")["v.s.t"]["holders"] == ""
    ok(admin, "BEGIN")
    ok(admin, "CREATE TABLE s.t (x INTEGER)")
    ok(admin, "ROLLBACK")
    assert grants(admin, "t") == before and holders(admin, "t")["v.s.t"]["holders"] == ""


@pytest.mark.services
def test_a_schema_dropped_with_others_objects_in_it_is_free(launcher, pg_store, tmp_path):
    """bob owns the schema, mallory a table in it: bob's DROP SCHEMA ... CASCADE takes both
    records, and a schema carol makes of that name gives neither of them anything."""
    server, admin = alone(launcher=launcher, uri=pg_store.new_database(), tmp_path=tmp_path)
    ok(admin, "GRANT CREATE SCHEMA ON CATALOG v TO readers")
    bob = session(server, "bob")
    ok(bob, "CREATE SCHEMA v.bs")
    ok(bob, "GRANT USAGE, CREATE TABLE, DROP TABLE ON SCHEMA v.bs TO makers")
    ok(session(server, "mallory"), "CREATE TABLE v.bs.t AS SELECT 1 AS x")
    ok(bob, "DROP SCHEMA v.bs CASCADE")
    assert grants(admin, "t") == [] and holders(admin, "bs") == {} and holders(admin, "t") == {}
    carol = session(server, "carol")
    ok(carol, "CREATE SCHEMA v.bs")
    ok(carol, "CREATE TABLE v.bs.t AS SELECT 2 AS x")
    refused(session(server, "mallory"), "SELECT x FROM v.bs.t")
    refused(bob, "SELECT x FROM v.bs.t")


@pytest.mark.services
def test_a_non_owners_rename_frees_the_old_name(launcher, pg_store, tmp_path):
    server, admin = alone(launcher=launcher, uri=pg_store.new_database(), tmp_path=tmp_path)
    ok(session(server, "bob"), "CREATE TABLE s.t AS SELECT 1 AS x")
    ok(session(server, "mallory"), "ALTER TABLE s.t RENAME TO moved")
    assert grants(admin, "moved") == [("bob", "OWNERSHIP")] and grants(admin, "t") == []
    ok(session(server, "mallory"), "CREATE TABLE s.t AS SELECT 2 AS x")
    assert ok(session(server, "bob"), "SELECT x FROM s.moved") == [{"x": 1}]
    refused(session(server, "bob"), "SELECT x FROM s.t")
    refused(session(server, "mallory"), "SELECT x FROM s.moved")


@pytest.mark.services
def test_a_name_the_administrator_owns_is_not_a_users_to_take(launcher, pg_store):
    """A catalog in memory loses the administrator's table at a restart; its grants wait for the
    administrator to make it again. A user doesn't take the name, and the message (no other
    server is involved) says how to free it."""
    env = rbac_env(store_uri=pg_store.new_database())
    server = launcher.start(env=env)
    for sql in SETUP + ["CREATE TABLE s.t AS SELECT 1 AS x", "GRANT SELECT ON s.t TO readers"]:
        ok(server.admin(), sql)
    port = server.port
    server.stop()
    server = launcher.start(env=env, port=port)
    admin = server.admin()
    ok(admin, "CREATE SCHEMA s")
    message = refused(session(server, "mallory"), "CREATE TABLE s.t (x INTEGER)", "the administrator owns",
                      "DROP TABLE IF EXISTS memory.s.t")
    assert ELSEWHERE not in message and "RELEASE NAME" not in message, message
    ok(admin, "CREATE TABLE s.t AS SELECT 2 AS x")
    assert ok(session(server, "carol"), "SELECT x FROM s.t") == [{"x": 2}]
    ok(admin, "DROP TABLE s.t")
    ok(session(server, "mallory"), "CREATE TABLE s.t (x INTEGER)")


@pytest.mark.services
def test_a_drop_and_create_in_one_transaction_waits_for_the_commit(launcher, pg_store, tmp_path):
    """Until the drop commits, others still see bob's table: its records stay."""
    server, admin = alone(launcher=launcher, uri=pg_store.new_database(), tmp_path=tmp_path)
    ok(session(server, "bob"), "CREATE TABLE s.t AS SELECT 'bob' AS x")
    mallory, other = session(server, "mallory"), session(server, "mallory")
    ok(mallory, "BEGIN")
    ok(mallory, "DROP TABLE s.t")
    message = refused(mallory, "CREATE TABLE s.t AS SELECT 'm' AS x", "user bob owns", "commit the drop")
    assert ELSEWHERE not in message, message
    refused(other, "SELECT x FROM s.t", "SELECT")
    attempt(mallory, "ROLLBACK")
    assert ok(session(server, "bob"), "SELECT x FROM s.t") == [{"x": "bob"}]
    ok(mallory, "BEGIN")
    ok(mallory, "DROP TABLE s.t")
    ok(mallory, "COMMIT")
    ok(mallory, "CREATE TABLE s.t AS SELECT 'm' AS x")


@pytest.mark.services
def test_another_files_table_of_the_same_catalog_name_keeps_its_records(launcher, pg_store, tmp_path):
    """bob's lite.main.t is in a file that is detached; another file takes the catalog's name.
    The table is not gone, so mallory doesn't get its name, and bob's records are still there
    when his file comes back."""
    server, admin = alone(launcher=launcher, uri=pg_store.new_database(), tmp_path=tmp_path)
    ok(admin, f"ATTACH '{tmp_path / 'one.duckdb'}' AS lite")
    ok(admin, "GRANT USAGE, CREATE TABLE ON SCHEMA lite.main TO makers")
    ok(session(server, "bob"), "CREATE TABLE lite.main.t AS SELECT 'bob' AS x")
    ok(admin, "DETACH lite")
    ok(admin, f"ATTACH '{tmp_path / 'two.duckdb'}' AS lite")
    refused(session(server, "mallory"), "CREATE TABLE lite.main.t (x VARCHAR)", "user bob owns")
    ok(admin, "DETACH lite")
    ok(admin, f"ATTACH '{tmp_path / 'one.duckdb'}' AS lite")
    assert ok(session(server, "bob"), "SELECT x FROM lite.main.t") == [{"x": "bob"}]
    refused(session(server, "mallory"), "SELECT x FROM lite.main.t")


@pytest.mark.services
@pytest.mark.parametrize(argnames="stopped", argvalues=[False, True], ids=["running", "stopped"])
def test_a_name_another_server_has_is_not_free(launcher, pg_store, tmp_path, stopped):
    """bob's t is in server a's database file. b, alone while a is stopped or not, refuses the
    name to mallory and to the administrator, and names the other server."""
    uri = pg_store.new_database()
    a, admin_a = alone(launcher=launcher, uri=uri, tmp_path=tmp_path)
    ok(session(a, "bob"), "CREATE TABLE s.t AS SELECT 'bob' AS x")
    if stopped:
        a.stop()
    (tmp_path / "b").mkdir()
    b = launcher.start(env=rbac_env(store_uri=uri), args=["--database", str(tmp_path / "b" / "v.duckdb")])
    admin_b = synced(b.admin())
    ok(admin_b, "CREATE SCHEMA s")
    refused(admin_b, "CREATE TABLE s.t (x VARCHAR)", ELSEWHERE, "user bob")
    if stopped:
        refused(session(b, "mallory"), "CREATE TABLE s.t (x VARCHAR)", ELSEWHERE, "user bob")
        a, admin_a = alone(launcher=launcher, uri=uri, tmp_path=tmp_path, setup=False)
    else:
        refused_by_rule(attempt(session(b, "mallory"), "CREATE TABLE s.t (x VARCHAR)"))
    assert grants(admin_a, "t") == [("bob", "OWNERSHIP")]
    assert ok(session(a, "bob"), "SELECT x FROM s.t") == [{"x": "bob"}]


@pytest.mark.services
def test_an_unrecorded_servers_name_is_not_free(launcher, pg_store, tmp_path):
    """An upgraded store: a stopped server that never recorded what it holds still has bob's t.
    b, alone, gives the name to nobody, not when a table of that name was dropped there either;
    bob's table is his when the other server runs again, alone."""
    uri = pg_store.new_database()
    a, _ = alone(launcher=launcher, uri=uri, tmp_path=tmp_path)
    ok(session(a, "bob"), "CREATE TABLE s.t AS SELECT 'bob' AS x")
    a.stop()
    as_2_14_wrote_it(uri=uri)
    (tmp_path / "b").mkdir()
    b = launcher.start(env=rbac_env(store_uri=uri), args=["--database", str(tmp_path / "b" / "v.duckdb")])
    ok(b.admin(), "CREATE SCHEMA s")
    refused(session(b, "mallory"), "CREATE TABLE s.t AS SELECT 'mallory' AS x", "servers not on record")
    ok(session(b, "bob"), "CREATE TABLE s.t AS SELECT 'bob on b' AS x")
    ok(session(b, "mallory"), "DROP TABLE s.t")
    refused(session(b, "mallory"), "CREATE TABLE s.t AS SELECT 'mallory' AS x")
    b.stop()
    a, admin_a = alone(launcher=launcher, uri=uri, tmp_path=tmp_path, setup=False)
    assert grants(admin_a, "t") == [("bob", "OWNERSHIP")]
    refused(session(a, "mallory"), "SELECT x FROM s.t", "SELECT")
    assert ok(session(a, "bob"), "SELECT x FROM s.t") == [{"x": "bob"}]


@pytest.mark.services
def test_a_sequences_drop_leaves_the_table_of_its_name_on_record(launcher, pg_store, tmp_path):
    """A sequence and a table may share a name. Dropping the sequence says nothing about the
    table: this server still has it, and another server, alone, gives its name to nobody."""
    uri = pg_store.new_database()
    a, admin_a = alone(launcher=launcher, uri=uri, tmp_path=tmp_path)
    ok(admin_a, "GRANT CREATE SEQUENCE, DROP SEQUENCE ON SCHEMA s TO makers")
    ok(session(a, "bob"), "CREATE TABLE s.t AS SELECT 'bob' AS x")
    before = holders(admin_a, "t")
    assert before["v.s.t"]["holders"].startswith("db:"), before
    ok(session(a, "mallory"), "CREATE SEQUENCE s.t")
    ok(session(a, "mallory"), "DROP SEQUENCE s.t")
    assert holders(admin_a, "t") == before
    a.stop()
    (tmp_path / "b").mkdir()
    b = launcher.start(env=rbac_env(store_uri=uri), args=["--database", str(tmp_path / "b" / "v.duckdb")])
    ok(b.admin(), "CREATE SCHEMA s")
    refused(session(b, "mallory"), "CREATE TABLE s.t AS SELECT 'mallory' AS x", "db:")
    b.stop()
    a, _ = alone(launcher=launcher, uri=uri, tmp_path=tmp_path, setup=False)
    refused(session(a, "mallory"), "SELECT x FROM s.t", "SELECT")
    assert ok(session(a, "bob"), "SELECT x FROM s.t") == [{"x": "bob"}]
