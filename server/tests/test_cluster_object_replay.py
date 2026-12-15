"""How a node replays the views, macros and types another node made (cluster objects):
as the user who made them, with that user's catalog, schema and search path, and with every
name of the object written as it resolved where it was made. A user's statement never runs
on another node with more rights than the user has, and a name never lands in another
schema than the one it landed in first."""

import time
import uuid

import duckdb
import pyarrow as pa
import pytest

from rbac import mint, rbac_env
from test_cluster import alive_names, eventually, pki, start_node  # noqa: F401


def attempt(session, sql: str):
    try:
        return ("ok", session.rows(sql=sql))
    except Exception as e:  # noqa: BLE001
        return ("error", str(e))


def settled(admin, user: str, count: int) -> bool:
    """Whether `admin`'s node has read (and tried) at least `count` records `user` made."""
    got = attempt(admin, f"SELECT count(*) AS n FROM hardcharger_cluster_objects() WHERE created_by = '{user}'")
    return got[0] == "ok" and got[1][0]["n"] >= count


def records(admin, user: str) -> list[dict]:
    return admin.rows(sql=f"SELECT seq, kind, name, applied, error FROM hardcharger_cluster_objects() "
                          f"WHERE created_by = '{user}' ORDER BY seq")


def cluster_of_two(launcher, pg_store, pki):
    cluster_id = str(uuid.uuid4())
    env = rbac_env(store_uri=pg_store.new_database())
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, env=env)
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, env=env)
    assert eventually(check=lambda: alive_names(a) == alive_names(b) == {"node-a", "node-b"}, timeout=30)
    return a, b, cluster_id, env


def sandbox_user(a, b, user: str) -> None:
    """A table only the administrator reads, an admin view and macro over it in main, and a
    schema `sandbox` on both nodes where `user` makes views, macros and types."""
    admin_a, admin_b = a.running.admin(), b.running.admin()
    for admin in (admin_a, admin_b):  # tables and schemas of a local catalog are each node's own
        admin.execute(sql="CREATE TABLE payroll (name VARCHAR, salary INTEGER)")
        admin.execute(sql="INSERT INTO payroll VALUES ('ceo', 999000), ('cfo', 555000)")
        admin.execute(sql="CREATE SCHEMA sandbox")
    for sql in ["CREATE VIEW public_report AS SELECT 'nothing secret' AS note",
                "CREATE MACRO fee(x) AS x * 2",
                f"CREATE USER {user}", "CREATE ROLE readers", "CREATE ROLE makers",
                "GRANT SELECT ON public_report TO readers", f"GRANT readers TO USER {user}", f"GRANT makers TO USER {user}",
                "GRANT USAGE ON SCHEMA sandbox TO makers",
                "GRANT CREATE TABLE, CREATE VIEW, DROP VIEW, CREATE MACRO, DROP MACRO, CREATE TYPE, DROP TYPE "
                "ON SCHEMA sandbox TO makers"]:
        admin_a.execute(sql=sql)
    assert eventually(check=lambda: attempt(admin_b, "SELECT main.fee(10) AS f") == ("ok", [{"f": 20}]), timeout=30)
    assert eventually(check=lambda: attempt(admin_b, "SELECT note FROM main.public_report")[0] == "ok", timeout=30)


@pytest.mark.services
def test_a_users_objects_land_in_the_users_schema_and_read_only_what_the_user_may(launcher, pg_store, pki):
    """The user works in their own schema (USE): the view, macro and type they make there
    reach the other node in that schema, never over the administrator's objects of the same
    name in main, and an ENUM made from a query carries the labels the user's own rows gave
    on the node that ran it, never rows the user may not read elsewhere."""
    a, b, _, _ = cluster_of_two(launcher, pg_store, pki)
    sandbox_user(a, b, user="maya")
    admin_a, admin_b = a.running.admin(), b.running.admin()
    token = mint(user="maya")
    # Tables are each node's own and not replayed: only the administrator makes one there; this
    # one is maya's.
    admin_a.execute(sql="CREATE TABLE memory.sandbox.payroll (name VARCHAR, salary INTEGER)")
    admin_a.execute(sql="ALTER TABLE memory.sandbox.payroll OWNER TO maya")
    m_a = a.running.client(token=token).new_session()
    for sql in ["USE memory.sandbox",
                "INSERT INTO payroll VALUES ('mine', 1)",
                "CREATE OR REPLACE VIEW public_report AS SELECT 'maya''s report' AS note",
                "CREATE OR REPLACE MACRO fee(x) AS 0",
                "CREATE TYPE leak AS ENUM (SELECT name || '=' || salary::VARCHAR FROM payroll)"]:
        m_a.execute(sql=sql)
    # On node-a every object is in sandbox, and main keeps the administrator's.
    assert admin_a.rows(sql="SELECT note FROM main.public_report") == [{"note": "nothing secret"}]
    assert admin_a.scalar(sql="SELECT main.fee(10)") == 20
    assert eventually(check=lambda: settled(admin_b, user="maya", count=3), timeout=30), records(admin_b, user="maya")
    assert eventually(check=lambda: all(r["applied"] for r in records(admin_b, user="maya")), timeout=30), \
        records(admin_b, user="maya")
    # node-b: the same, in the same schema.
    assert admin_b.rows(sql="SELECT note FROM main.public_report") == [{"note": "nothing secret"}]
    assert admin_b.scalar(sql="SELECT main.fee(10)") == 20
    assert admin_b.rows(sql="SELECT note FROM sandbox.public_report") == [{"note": "maya's report"}]
    assert admin_b.scalar(sql="SELECT sandbox.fee(10)") == 0
    types = admin_b.rows(sql="SELECT schema_name, labels FROM duckdb_types() WHERE type_name = 'leak'")
    assert types == [{"schema_name": "sandbox", "labels": ["mine=1"]}], types
    m_b = b.running.client(token=token).new_session()
    assert attempt(m_b, "SELECT enum_range(NULL::sandbox.leak) AS v") == ("ok", [{"v": ["mine=1"]}])
    assert "999000" not in str(admin_b.rows(sql="SELECT labels FROM duckdb_types() WHERE type_name = 'leak'"))
    # The ownership records stay the user's.
    owners = admin_b.rows(sql="SELECT object_name, grantee FROM hardcharger_grants() WHERE privilege = 'OWNERSHIP' "
                              "AND object_name IN ('public_report', 'fee', 'leak') ORDER BY object_name")
    assert all(o["grantee"] == "maya" for o in owners), owners


@pytest.mark.services
def test_a_users_drop_reaches_only_the_users_object(launcher, pg_store, pki):
    """A DROP the user makes in their own schema drops that object on the other node too,
    never the administrator's object of the same name in main."""
    a, b, _, _ = cluster_of_two(launcher, pg_store, pki)
    sandbox_user(a, b, user="maya")
    admin_b = b.running.admin()
    m_a = a.running.client(token=mint(user="maya")).new_session()
    m_a.execute(sql="USE memory.sandbox")
    m_a.execute(sql="CREATE VIEW public_report AS SELECT 'maya''s report' AS note")
    assert eventually(check=lambda: attempt(admin_b, "SELECT note FROM sandbox.public_report")[0] == "ok", timeout=30), \
        records(admin_b, user="maya")
    m_a.execute(sql="DROP VIEW public_report")
    assert eventually(check=lambda: attempt(admin_b, "SELECT note FROM sandbox.public_report")[0] == "error", timeout=30), \
        records(admin_b, user="maya")
    assert eventually(check=lambda: settled(admin_b, user="maya", count=2), timeout=30)
    assert admin_b.rows(sql="SELECT note FROM main.public_report") == [{"note": "nothing secret"}], records(admin_b, user="maya")
    # A DROP of a name that resolves to nothing of the user's on the other node drops nothing
    # there: maya's view is gone from node-b already, and main's stays.
    m_a.execute(sql="CREATE MACRO fee(x) AS 0")
    m_a.execute(sql="DROP MACRO fee")
    assert eventually(check=lambda: settled(admin_b, user="maya", count=4), timeout=30)
    assert admin_b.scalar(sql="SELECT main.fee(10)") == 20


@pytest.mark.services
def test_a_replay_has_no_more_rights_than_its_user(launcher, pg_store, pki):
    """Each node checks the replayed statement as its user: a user who lost a privilege
    since (here: SELECT on what her view reads) gets nothing made on a node that replays
    later, and the log says why. (Her view's name stays hers in access control: as its owner
    she may make it again, as long as she may read what it reads.)"""
    a, b, cluster_id, env = cluster_of_two(launcher, pg_store, pki)
    sandbox_user(a, b, user="maya")
    admin_a = a.running.admin()
    m_a = a.running.client(token=mint(user="maya")).new_session()
    m_a.execute(sql="CREATE VIEW sandbox.early AS SELECT note AS x FROM main.public_report")
    admin_b = b.running.admin()
    assert eventually(check=lambda: attempt(admin_b, "SELECT x FROM sandbox.early")[0] == "ok", timeout=30), \
        records(admin_b, user="maya")
    # A third node joins after maya lost SELECT on what her view reads: refused there, as her.
    admin_a.execute(sql="REVOKE SELECT ON public_report FROM readers")
    c = start_node(launcher, cluster_id=cluster_id, node_name="node-c", pki=pki, env=env)
    admin_c = c.running.admin()
    admin_c.execute(sql="CREATE SCHEMA IF NOT EXISTS sandbox")
    assert eventually(check=lambda: settled(admin_c, user="maya", count=1), timeout=30)
    # (The schema may arrive after the first try: the record is tried again, and then refused for the privilege.)
    assert eventually(check=lambda: "select" in (records(admin_c, user="maya")[0]["error"] or "").lower(), timeout=60), \
        records(admin_c, user="maya")
    assert attempt(admin_c, "SELECT x FROM sandbox.early")[0] == "error"


@pytest.mark.services
def test_an_administrators_objects_follow_the_schema_they_were_made_in(launcher, pg_store, pki):
    """The administrator's objects still reach every node, in the schema the administrator's
    session was in (USE), with the names of the statement resolved as they were there."""
    a, b, _, _ = cluster_of_two(launcher, pg_store, pki)
    admin_a, admin_b = a.running.admin(), b.running.admin()
    for admin in (admin_a, admin_b):
        admin.execute(sql="CREATE SCHEMA work")
    admin_a.execute(sql="CREATE MACRO main.twice(x) AS 2 * x")
    admin_a.execute(sql="USE memory.work")
    admin_a.execute(sql="CREATE VIEW answers AS SELECT 42 AS answer")
    admin_a.execute(sql="CREATE MACRO thrice(x) AS 3 * x")
    admin_a.execute(sql="CREATE TYPE mood AS ENUM ('ok', 'great')")
    admin_a.execute(sql="CREATE TYPE level AS ENUM (SELECT unnest(['low', 'high']))")
    user = a.running.username
    assert eventually(check=lambda: settled(admin_b, user=user, count=5), timeout=30)
    assert eventually(check=lambda: all(r["applied"] for r in records(admin_b, user=user)), timeout=30), records(admin_b, user=user)
    assert admin_b.scalar(sql="SELECT answer FROM work.answers") == 42
    assert admin_b.scalar(sql="SELECT work.thrice(2)") == 6
    assert admin_b.scalar(sql="SELECT main.twice(2)") == 4
    assert admin_b.rows(sql="SELECT schema_name, type_name, labels FROM duckdb_types() WHERE type_name IN ('mood', 'level') "
                            "ORDER BY type_name") == [
        {"schema_name": "work", "type_name": "level", "labels": ["low", "high"]},
        {"schema_name": "work", "type_name": "mood", "labels": ["ok", "great"]}]
    assert admin_b.scalar(sql="SELECT count(*) FROM duckdb_views() WHERE view_name = 'answers' AND schema_name = 'main'") == 0
    # The drop, from the same schema, reaches the same object.
    admin_a.execute(sql="DROP VIEW answers")
    assert eventually(check=lambda: admin_b.scalar(
        sql="SELECT count(*) FROM duckdb_views() WHERE view_name = 'answers'") == 0, timeout=30), records(admin_b, user=user)


@pytest.mark.services
def test_a_system_admins_objects_replay_as_system_admin(launcher, pg_store, pki):
    """A store user acting as System Admin (SET ROLE SYSTEM ADMIN) makes a macro in main,
    which they could not as themselves: the other node replays it acting as System Admin too,
    checked there as their own SET ROLE SYSTEM ADMIN is. Once they no longer hold SYSTEM
    ADMIN, a node that replays later makes nothing."""
    a, b, cluster_id, env = cluster_of_two(launcher, pg_store, pki)
    admin_a, admin_b = a.running.admin(), b.running.admin()
    admin_a.execute(sql="CREATE USER sam")
    admin_a.execute(sql="GRANT SYSTEM ADMIN TO sam")
    sam = a.running.client(token=mint(user="sam")).new_session()
    assert "permission_denied" in str(attempt(sam, "CREATE MACRO main.as_sam() AS 0"))
    sam.execute(sql="SET ROLE SYSTEM ADMIN")
    sam.execute(sql="CREATE MACRO main.sam_m() AS 7")
    assert eventually(check=lambda: attempt(admin_b, "SELECT main.sam_m() AS v") == ("ok", [{"v": 7}]), timeout=30), \
        records(admin_b, user="sam")
    admin_a.execute(sql="REVOKE SYSTEM ADMIN FROM sam")
    c = start_node(launcher, cluster_id=cluster_id, node_name="node-c", pki=pki, env=env)
    admin_c = c.running.admin()
    assert eventually(check=lambda: settled(admin_c, user="sam", count=1), timeout=30)
    assert eventually(check=lambda: (records(admin_c, user="sam")[0]["error"] or "") != "", timeout=30), records(admin_c, user="sam")
    assert attempt(admin_c, "SELECT main.sam_m() AS v")[0] == "error"


def synced(admin):
    """`admin`'s node with the store's latest access-control records (a write reads them back)."""
    admin.execute(sql=f"CREATE ROLE sync_{uuid.uuid4().hex[:12]}")
    return admin


@pytest.mark.services
def test_a_users_table_in_a_nodes_own_catalog_is_refused(launcher, pg_store, pki):
    """Tables are each node's own (the object log does not replay them), access control is the
    cluster's: a user's table, or a rename making a name, in a node's own catalog is refused on
    every node; the administrator's is not, and one given to bob stays his and his readers'."""
    a, b, _, _ = cluster_of_two(launcher, pg_store, pki)
    admin_a, admin_b = a.running.admin(), b.running.admin()
    for admin in (admin_a, admin_b):
        admin.execute(sql="CREATE SCHEMA s")
    for sql in ["CREATE USER mallory", "CREATE USER bob", "CREATE USER carol", "CREATE ROLE makers", "CREATE ROLE readers",
                "GRANT makers TO USER mallory", "GRANT makers TO USER bob", "GRANT readers TO USER carol",
                "GRANT USAGE ON SCHEMA s TO makers", "GRANT USAGE ON SCHEMA s TO readers",
                "GRANT CREATE TABLE, CREATE VIEW, ALTER TABLE ON SCHEMA s TO makers"]:
        admin_a.execute(sql=sql)
    synced(admin_b)
    rule = "Use a shared catalog (DuckLake or Iceberg) or ask an administrator"
    bob_a = a.running.client(token=mint(user="bob")).new_session()
    mallory_b = b.running.client(token=mint(user="mallory")).new_session()
    for who, sql in [(bob_a, "CREATE TABLE memory.s.t AS SELECT 'bob-secret' AS s"),
                     (mallory_b, "CREATE TABLE memory.s.t (x INTEGER)"),
                     (mallory_b, "CREATE OR REPLACE TABLE memory.s.t (x INTEGER)")]:
        outcome = attempt(who, sql)
        assert outcome[0] == "error" and rule in outcome[1], (sql, outcome)
    admin_a.execute(sql="CREATE TABLE memory.s.t AS SELECT 'bob-secret' AS s")
    admin_a.execute(sql="ALTER TABLE memory.s.t OWNER TO bob")
    bob_a.execute(sql="GRANT SELECT ON memory.s.t TO readers")
    outcome = attempt(bob_a, "ALTER TABLE memory.s.t RENAME TO t2")
    assert outcome[0] == "error" and rule in outcome[1], outcome
    query = "SELECT grantee, privilege FROM hardcharger_grants() WHERE object_name = 't' ORDER BY ALL"
    assert synced(admin_a).rows(sql=query) == [{"grantee": "bob", "privilege": "OWNERSHIP"},
                                               {"grantee": "readers", "privilege": "SELECT"}]
    carol_a = a.running.client(token=mint(user="carol")).new_session()
    assert attempt(carol_a, "SELECT s FROM memory.s.t") == ("ok", [{"s": "bob-secret"}])
    mallory_a = a.running.client(token=mint(user="mallory")).new_session()
    assert attempt(mallory_a, "SELECT s FROM memory.s.t")[0] == "error"


@pytest.mark.services
def test_an_administrators_schema_on_a_joining_node_keeps_every_grant_under_it(launcher, pg_store, pki):
    """A joining node needs the local catalog's schemas before the views in them can be replayed
    there: its administrator's CREATE SCHEMA keeps the schema's grants, and every grant and
    owner under it, on every node."""
    a, b, cluster_id, env = cluster_of_two(launcher, pg_store, pki)
    admin_a, admin_b = a.running.admin(), b.running.admin()
    for admin in (admin_a, admin_b):
        admin.execute(sql="CREATE SCHEMA shared")
    for sql in ["CREATE TABLE shared.t AS SELECT 'data' AS d", "CREATE USER bob", "CREATE USER carol",
                "CREATE ROLE makers", "CREATE ROLE readers", "GRANT makers TO USER bob", "GRANT readers TO USER carol",
                "GRANT USAGE ON SCHEMA shared TO makers", "GRANT USAGE ON SCHEMA shared TO readers",
                "GRANT CREATE VIEW ON SCHEMA shared TO makers", "GRANT SELECT ON shared.t TO readers"]:
        admin_a.execute(sql=sql)
    bob_a = a.running.client(token=mint(user="bob")).new_session()
    bob_a.execute(sql="CREATE VIEW memory.shared.v AS SELECT 'bob' AS who")
    bob_a.execute(sql="GRANT SELECT ON memory.shared.v TO readers")
    query = ("SELECT grantee, privilege, object_type, object_name FROM hardcharger_grants() "
             "WHERE schema_name = 'shared' OR object_name = 'shared' ORDER BY ALL")
    before = admin_a.rows(sql=query)
    assert len(before) >= 6, before
    c = start_node(launcher, cluster_id=cluster_id, node_name="node-c", pki=pki, env=env)
    admin_c = c.running.admin()
    admin_c.execute(sql="CREATE SCHEMA shared")
    assert synced(admin_a).rows(sql=query) == before
    carol_a = a.running.client(token=mint(user="carol")).new_session()
    assert attempt(carol_a, "SELECT d FROM memory.shared.t") == ("ok", [{"d": "data"}])
    assert attempt(carol_a, "SELECT who FROM memory.shared.v") == ("ok", [{"who": "bob"}])
    # The replayed view lands on node-c under bob's records, which stay his.
    assert eventually(check=lambda: attempt(admin_c, "SELECT who FROM memory.shared.v") == ("ok", [{"who": "bob"}]),
                      timeout=60), records(admin_c, user="bob")
    carol_c = c.running.client(token=mint(user="carol")).new_session()
    assert attempt(carol_c, "SELECT who FROM memory.shared.v") == ("ok", [{"who": "bob"}])


def shared_schema_cluster(launcher, pg_store, pki):
    """Two nodes, a schema `shared` on both (init SQL, as a node needs its local schemas
    before replay), and users mallory and bob who make views there, carol who reads them."""
    cluster_id = str(uuid.uuid4())
    env = {**rbac_env(store_uri=pg_store.new_database()), "HARDCHARGER_INIT_SQL_COMMANDS": "CREATE SCHEMA IF NOT EXISTS shared"}
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, env=env)
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, env=env)
    assert eventually(check=lambda: alive_names(a) == alive_names(b) == {"node-a", "node-b"}, timeout=30)
    admin_a = a.running.admin()
    for sql in ["CREATE USER mallory", "CREATE USER bob", "CREATE USER carol", "CREATE ROLE makers", "CREATE ROLE readers",
                "GRANT makers TO USER mallory", "GRANT makers TO USER bob", "GRANT readers TO USER carol",
                "GRANT USAGE ON SCHEMA shared TO makers", "GRANT USAGE ON SCHEMA shared TO readers",
                "GRANT CREATE VIEW ON SCHEMA shared TO makers", "GRANT CREATE MACRO ON SCHEMA shared TO makers"]:
        admin_a.execute(sql=sql)
    synced(b.running.admin())
    return a, b, cluster_id, env


def all_rows(session, sql: str) -> list:
    """The rows of `sql`, an empty list when there are none."""
    try:
        return session.rows(sql=sql)
    except Exception as e:  # noqa: BLE001
        if "returned no rows" in str(e):
            return []
        raise


def view_sql(admin, name: str = "v") -> list:
    return all_rows(admin, f"SELECT sql FROM duckdb_views() WHERE NOT internal AND view_name = '{name}'")


def records_of(admin, user: str) -> list:
    return all_rows(admin, f"SELECT seq, kind, name, applied, error FROM hardcharger_cluster_objects() "
                           f"WHERE created_by = '{user}' ORDER BY seq")


@pytest.mark.services
def test_a_view_made_in_a_rolled_back_transaction_reaches_no_node(launcher, pg_store, pki):
    """A CREATE VIEW in a transaction that is rolled back is recorded for no node: the other
    nodes never make it, and bob's later view of that name is his everywhere."""
    a, b, _, _ = shared_schema_cluster(launcher, pg_store, pki)
    admin_a, admin_b = a.running.admin(), b.running.admin()
    mallory_a = a.running.client(token=mint(user="mallory")).new_session()
    mallory_a.execute(sql="BEGIN")
    mallory_a.execute(sql="CREATE VIEW memory.shared.v AS SELECT 'mallory body' AS who")
    mallory_a.execute(sql="ROLLBACK")
    # Autocommit off ends the same way: what a ROLLBACK undoes is not recorded either.
    mallory_a.execute(sql="BEGIN; CREATE VIEW memory.shared.w AS SELECT 'mallory body' AS who; ROLLBACK")
    assert view_sql(admin_a) == [] and view_sql(admin_a, "w") == []
    bob_a = a.running.client(token=mint(user="bob")).new_session()
    bob_a.execute(sql="CREATE VIEW memory.shared.v AS SELECT 'bob body' AS who")
    bob_a.execute(sql="GRANT SELECT ON memory.shared.v TO readers")
    assert eventually(check=lambda: settled(admin_b, user="bob", count=1), timeout=30)
    assert eventually(check=lambda: all(r["applied"] for r in records(admin_b, user="bob")), timeout=30), records(admin_b, user="bob")
    assert records_of(admin_b, user="mallory") == []
    carol_b = b.running.client(token=mint(user="carol")).new_session()
    synced(admin_b)
    assert eventually(check=lambda: attempt(carol_b, "SELECT who FROM memory.shared.v") == ("ok", [{"who": "bob body"}]),
                      timeout=30), attempt(carol_b, "SELECT who FROM memory.shared.v")
    assert view_sql(admin_b, "w") == []


@pytest.mark.services
def test_a_view_made_in_a_committed_transaction_reaches_every_node(launcher, pg_store, pki):
    """The positive twin: what a transaction makes reaches the other nodes once it commits,
    and not before."""
    a, b, _, _ = shared_schema_cluster(launcher, pg_store, pki)
    admin_b = b.running.admin()
    bob_a = a.running.client(token=mint(user="bob")).new_session()
    bob_a.execute(sql="BEGIN")
    bob_a.execute(sql="CREATE VIEW memory.shared.v AS SELECT 'bob body' AS who")
    time.sleep(3)  # a heartbeat or more: nothing is recorded while the transaction is open
    assert records_of(admin_b, user="bob") == []
    bob_a.execute(sql="COMMIT")
    assert eventually(check=lambda: settled(admin_b, user="bob", count=1), timeout=30)
    assert eventually(check=lambda: view_sql(admin_b) != [], timeout=30), records(admin_b, user="bob")
    bob_a.execute(sql="BEGIN; CREATE MACRO memory.shared.twice(x) AS 2 * x; COMMIT")
    assert eventually(check=lambda: attempt(admin_b, "SELECT memory.shared.twice(4) AS v") == ("ok", [{"v": 8}]),
                      timeout=30), records(admin_b, user="bob")


@pytest.mark.services
def test_a_prepared_catalog_batch_replays_each_completed_row_after_a_later_row_fails(launcher, pg_store, pki, tmp_path):
    a, b, _, _ = cluster_of_two(launcher=launcher, pg_store=pg_store, pki=pki)
    writer, reader = a.running.admin(), b.running.admin()
    names = ("first_file", "second_file", "later_file")
    paths = [str(object=tmp_path / f"{name}.duckdb") for name in names]
    for value, path in enumerate(iterable=paths):
        with duckdb.connect(database=path) as db:
            db.execute(query="CREATE TABLE sample AS SELECT ?::INTEGER AS value", parameters=[value])
    missing = str(object=tmp_path / "absent_file.duckdb")
    try:
        prepared = writer.prepare(sql="ATTACH $path (READ_ONLY)")
        response = writer.execute_prepared(prepared_id=prepared["prepared_id"],
                                           arrow_parameters=pa.table(data={"path": [*paths[:2], missing]}), arrow=False)
        failed = response.json()
        assert failed.get("code") == "execution_error" and "absent_file" in failed["detail"], failed
        writer.execute(sql=f"ATTACH '{paths[2]}' (READ_ONLY)")

        def applied():
            return reader.rows(sql="SELECT name, applied FROM hardcharger_cluster_objects() WHERE kind = 'catalog' "
                                   "ORDER BY seq")

        assert eventually(check=lambda: applied() == [{"name": name, "applied": True} for name in names]), applied()
        for value, name in enumerate(iterable=names):
            assert reader.scalar(sql=f"SELECT value FROM {name}.main.sample") == value
    finally:
        writer.close()
        reader.close()


def history_cluster(launcher, pg_store, pki):
    """Node a, with a schema `shared` (init SQL), bob's private table there, and users
    mallory and bob who make views there, carol who reads them."""
    cluster_id = str(uuid.uuid4())
    env = {**rbac_env(store_uri=pg_store.new_database()),
           "HARDCHARGER_INIT_SQL_COMMANDS": "CREATE SCHEMA IF NOT EXISTS shared; "
                                            "CREATE TABLE IF NOT EXISTS shared.bob_private AS SELECT 'bob-secret' AS s"}
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, env=env)
    admin_a = a.running.admin()
    for sql in ["CREATE USER mallory", "CREATE USER bob", "CREATE USER carol", "CREATE ROLE makers", "CREATE ROLE readers",
                "CREATE ROLE bobs", "GRANT makers TO USER mallory", "GRANT makers TO USER bob", "GRANT readers TO USER carol",
                "GRANT bobs TO USER bob", "GRANT USAGE ON SCHEMA shared TO makers", "GRANT USAGE ON SCHEMA shared TO readers",
                "GRANT CREATE VIEW ON SCHEMA shared TO makers", "GRANT CREATE MACRO ON SCHEMA shared TO makers",
                "GRANT DROP MACRO ON SCHEMA shared TO makers", "GRANT SELECT ON shared.bob_private TO bobs"]:
        admin_a.execute(sql=sql)
    return a, cluster_id, env


def replayed_everything(admin, users: tuple, count: int) -> bool:
    got = attempt(admin, "SELECT count(*) FILTER (WHERE applied) AS done, count(*) AS n FROM hardcharger_cluster_objects() "
                         f"WHERE created_by IN ({', '.join(repr(u) for u in users)})")
    return got[0] == "ok" and got[1][0]["n"] >= count and got[1][0]["done"] == got[1][0]["n"]


@pytest.mark.services
def test_a_joining_node_replays_a_name_reused_by_another_user_as_history(launcher, pg_store, pki):
    """mallory makes and drops shared.v; bob then makes his own shared.v and grants it to
    readers. A node that joins later replays the log as it happened: mallory's drop removes
    the view her own record made there (the store now names bob as the owner), and bob's
    view is the one every node serves."""
    a, cluster_id, env = history_cluster(launcher, pg_store, pki)
    mallory_a = a.running.client(token=mint(user="mallory")).new_session()
    bob_a = a.running.client(token=mint(user="bob")).new_session()
    mallory_a.execute(sql="CREATE VIEW memory.shared.v AS SELECT 'mallory body' AS who")
    # A one-part name too: the DROP's record names the object it dropped here.
    mallory_a.execute(sql="USE memory.shared")
    mallory_a.execute(sql="DROP VIEW v")
    mallory_a.execute(sql="CREATE MACRO memory.shared.m() AS 'mallory macro'")
    mallory_a.execute(sql="DROP MACRO memory.shared.m")
    bob_a.execute(sql="CREATE VIEW memory.shared.v AS SELECT 'bob body' AS who, count(*) AS n FROM memory.shared.bob_private")
    bob_a.execute(sql="GRANT SELECT ON memory.shared.v TO readers")
    bob_a.execute(sql="CREATE MACRO memory.shared.m() AS 'bob macro'")
    c = start_node(launcher, cluster_id=cluster_id, node_name="node-c", pki=pki, env=env)
    admin_c = c.running.admin()
    assert eventually(check=lambda: replayed_everything(admin_c, users=("mallory", "bob"), count=6), timeout=60), \
        attempt(admin_c, "SELECT seq, kind, name, created_by, applied, error FROM hardcharger_cluster_objects() ORDER BY seq")
    carol_c = c.running.client(token=mint(user="carol")).new_session()
    synced(admin_c)
    assert eventually(check=lambda: attempt(carol_c, "SELECT who, n FROM memory.shared.v") == ("ok", [{"who": "bob body", "n": 1}]),
                      timeout=30), (attempt(carol_c, "SELECT who, n FROM memory.shared.v"), view_sql(admin_c))
    assert attempt(admin_c, "SELECT memory.shared.m() AS m") == ("ok", [{"m": "bob macro"}])


@pytest.mark.services
def test_a_refused_create_is_superseded_by_its_own_drop_on_a_joining_node(launcher, pg_store, pki):
    """mallory loses CREATE VIEW before node c joins: her view is refused there, and her own
    later DROP of it supersedes it (it can never matter what it would have made); bob's view of
    the name is then made there, and is the one node c serves."""
    a, cluster_id, env = history_cluster(launcher, pg_store, pki)
    admin_a = a.running.admin()
    mallory_a = a.running.client(token=mint(user="mallory")).new_session()
    bob_a = a.running.client(token=mint(user="bob")).new_session()
    mallory_a.execute(sql="CREATE VIEW memory.shared.v AS SELECT 'mallory body' AS who")
    mallory_a.execute(sql="DROP VIEW memory.shared.v")
    bob_a.execute(sql="CREATE VIEW memory.shared.v AS SELECT 'bob body' AS who")
    admin_a.execute(sql="REVOKE makers FROM USER mallory")
    c = start_node(launcher, cluster_id=cluster_id, node_name="node-c", pki=pki, env=env)
    admin_c = c.running.admin()

    def outcome():
        return all_rows(admin_c, "SELECT seq, created_by, applied, error FROM hardcharger_cluster_objects() "
                                 "WHERE created_by IN ('mallory', 'bob') ORDER BY seq")

    assert eventually(check=lambda: replayed_everything(admin_c, users=("mallory", "bob"), count=3), timeout=60), outcome()
    got = outcome()
    assert "superseded by record" in (got[0]["error"] or ""), got
    assert attempt(admin_c, "SELECT who FROM memory.shared.v") == ("ok", [{"who": "bob body"}])


@pytest.mark.services
def test_a_replayed_drop_cascade_takes_only_that_object_on_another_node(launcher, pg_store, pki):
    """maya's type reaches node-b, where the administrator's table uses it. Her DROP TYPE ...
    CASCADE on node-a (nothing depends on it there) drops only the type on node-b, never what
    depends on it there: the node's own drop is RESTRICT, so it is refused there and the table
    and its rows stay."""
    a, b, _, _ = cluster_of_two(launcher, pg_store, pki)
    sandbox_user(a, b, user="maya")
    admin_b = b.running.admin()
    maya_a = a.running.client(token=mint(user="maya")).new_session()
    maya_a.execute(sql="CREATE TYPE sandbox.mood AS ENUM ('ok', 'sad')")
    assert eventually(check=lambda: attempt(admin_b, "SELECT 'ok'::sandbox.mood AS m")[0] == "ok", timeout=30), \
        records(admin_b, user="maya")
    admin_b.execute(sql="CREATE TABLE main.audit_log (who VARCHAR, m sandbox.mood)")
    admin_b.execute(sql="INSERT INTO main.audit_log VALUES ('ceo', 'ok')")
    maya_a.execute(sql="DROP TYPE sandbox.mood CASCADE")
    assert eventually(check=lambda: settled(admin_b, user="maya", count=2), timeout=30)
    assert eventually(check=lambda: (records(admin_b, user="maya")[-1]["error"] or "") != "", timeout=30), \
        records(admin_b, user="maya")
    assert attempt(admin_b, "SELECT who, m::VARCHAR AS m FROM main.audit_log") == ("ok", [{"who": "ceo", "m": "ok"}])
    drop = records(admin_b, user="maya")[-1]
    assert not drop["applied"] and "depend" in drop["error"].lower(), drop
    # Her next type of that name waits there behind the refused drop (never lands beside the old one) ...
    maya_a.execute(sql="CREATE TYPE sandbox.mood AS ENUM ('fine')")
    assert eventually(check=lambda: "waits for record" in (records(admin_b, user="maya")[-1]["error"] or ""), timeout=30), \
        records(admin_b, user="maya")
    # ... until what blocks the drop there is gone: then both apply, in order.
    admin_b.execute(sql="DROP TABLE main.audit_log")
    assert eventually(check=lambda: all(r["applied"] for r in records(admin_b, user="maya")), timeout=120), \
        records(admin_b, user="maya")
    assert attempt(admin_b, "SELECT 'fine'::sandbox.mood::VARCHAR AS m") == ("ok", [{"m": "fine"}])


@pytest.mark.services
def test_a_drop_that_lands_on_a_temporary_view_is_not_recorded(launcher, pg_store, pki):
    """DuckDB finds a session's temporary view first: DROP VIEW pv drops maya's temporary pv,
    and nothing is recorded, so the persistent pv stays on every node."""
    a, b, _, _ = cluster_of_two(launcher, pg_store, pki)
    sandbox_user(a, b, user="maya")
    admin_a, admin_b = a.running.admin(), b.running.admin()
    maya = a.running.client(token=mint(user="maya")).new_session()
    maya.execute(sql="USE memory.sandbox")
    maya.execute(sql="CREATE VIEW pv AS SELECT 'persistent' AS x")
    assert eventually(check=lambda: attempt(admin_b, "SELECT x FROM sandbox.pv")[0] == "ok", timeout=30)
    maya.execute(sql="CREATE TEMP VIEW pv AS SELECT 'temp' AS x")
    maya.execute(sql="DROP VIEW pv")
    maya.execute(sql="DROP VIEW IF EXISTS temp.main.pv")  # a second, already gone: named temp, not recorded either
    maya.execute(sql="CREATE VIEW marker AS SELECT 1 AS x")  # recorded after the drops would be
    assert eventually(check=lambda: attempt(admin_b, "SELECT x FROM sandbox.marker")[0] == "ok", timeout=30)
    # Replay makes the view queryable before the registry publishes the batch.
    assert eventually(check=lambda: settled(admin=admin_b, user="maya", count=2), timeout=30)
    assert [r["name"] for r in records(admin_b, user="maya")] == ["pv", "marker"], \
        records(admin_b, user="maya")
    for admin in (admin_a, admin_b):
        assert attempt(admin, "SELECT x FROM memory.sandbox.pv") == ("ok", [{"x": "persistent"}])


@pytest.mark.services
def test_a_record_that_can_never_apply_here_holds_its_name_only_until_it_is_dropped(launcher, pg_store, pki):
    """maya's view over a table only node-a has can never be made on node-b. Her DROP of it
    supersedes it there (instead of waiting behind it), so bob's later view of the name reaches
    node-b; while it was there, the record said why it waited."""
    a, b, _, _ = cluster_of_two(launcher, pg_store, pki)
    sandbox_user(a, b, user="maya")
    admin_a, admin_b = a.running.admin(), b.running.admin()
    admin_a.execute(sql="CREATE USER bob")
    admin_a.execute(sql="GRANT makers TO USER bob")
    admin_a.execute(sql="CREATE TABLE sandbox.only_here (x VARCHAR)")  # tables: the administrator's to make
    admin_a.execute(sql="ALTER TABLE sandbox.only_here OWNER TO maya")
    maya = a.running.client(token=mint(user="maya")).new_session()
    maya.execute(sql="CREATE VIEW sandbox.v AS SELECT x FROM sandbox.only_here")
    assert eventually(check=lambda: settled(admin_b, user="maya", count=1), timeout=30)
    assert eventually(check=lambda: "only_here" in (records(admin_b, user="maya")[0]["error"] or ""), timeout=30), \
        records(admin_b, user="maya")
    maya.execute(sql="DROP VIEW sandbox.v")
    bob = a.running.client(token=mint(user="bob")).new_session()
    bob.execute(sql="CREATE VIEW sandbox.v AS SELECT 'bob' AS x")
    assert eventually(check=lambda: attempt(admin_b, "SELECT x FROM sandbox.v") == ("ok", [{"x": "bob"}]), timeout=60), \
        (records(admin_b, user="maya"), records(admin_b, user="bob"))
    first = records(admin_b, user="maya")[0]
    assert first["applied"] and "superseded by record" in first["error"], first


@pytest.mark.services
@pytest.mark.parametrize("other", ["CREATE OR REPLACE MACRO sandbox.v() AS 1",
                                   "CREATE MACRO sandbox.v() AS 1; DROP MACRO sandbox.v",
                                   "CREATE TYPE sandbox.v AS ENUM ('x'); DROP TYPE sandbox.v"],
                         ids=["replace_macro", "macro_then_drop", "type_then_drop"])
def test_another_users_macro_or_type_of_the_name_leaves_a_waiting_view_waiting(launcher, pg_store, pki, other):
    """bob's view reads a column node-b's table doesn't have yet, so it waits there. maya's macro
    or type of the same name is another object, and hers: it never settles bob's view, which is
    made on node-b once the column is there. (Tables are each node's own: the administrator
    makes them, on both nodes while the name is still the administrator's, then gives them to bob.)"""
    a, b, _, _ = cluster_of_two(launcher, pg_store, pki)
    sandbox_user(a, b, user="maya")
    admin_a, admin_b = a.running.admin(), b.running.admin()
    admin_a.execute(sql="CREATE USER bob")
    admin_a.execute(sql="GRANT makers TO USER bob")
    admin_a.execute(sql="CREATE TABLE sandbox.later (x VARCHAR)")
    admin_b.execute(sql="CREATE TABLE sandbox.later (y VARCHAR)")
    admin_a.execute(sql="ALTER TABLE sandbox.later OWNER TO bob")
    bob = a.running.client(token=mint(user="bob")).new_session()
    bob.execute(sql="CREATE VIEW sandbox.v AS SELECT x FROM sandbox.later")
    assert eventually(check=lambda: any(r["kind"] == "view" and not r["applied"] for r in records(admin_b, user="bob")),
                      timeout=30), records(admin_b, user="bob")
    maya = a.running.client(token=mint(user="maya")).new_session()
    for sql in other.split("; "):
        maya.execute(sql=sql)
    count = len(other.split("; "))
    assert eventually(check=lambda: len(records(admin_b, user="maya")) >= count and
                      all(r["applied"] for r in records(admin_b, user="maya")[-count:]), timeout=60), \
        records(admin_b, user="maya")
    view = [r for r in records(admin_b, user="bob") if r["kind"] == "view"][0]
    assert not view["applied"] and "superseded" not in (view["error"] or ""), view
    admin_b.execute(sql="ALTER TABLE sandbox.later ADD COLUMN x VARCHAR")
    bob_b = b.running.client(token=mint(user="bob")).new_session()
    bob_b.execute(sql="INSERT INTO sandbox.later (x) VALUES ('b row')")
    assert eventually(check=lambda: attempt(admin_b, "SELECT x FROM sandbox.v") == ("ok", [{"x": "b row"}]), timeout=120), \
        records(admin_b, user="bob")


def record_in_the_log(store_uri: str, cluster_id: str, kind: str, name: str, record: dict, created_by: str) -> None:
    """A record as a node writes it to the cluster's object log (cluster_objects.cc
    EncryptClusterPayload), straight into the store."""
    import base64
    import hashlib
    import json
    import os

    import psycopg
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM

    from rbac import SECRET_KEY
    key = hashlib.sha256(("hardcharger cluster objects v1\n" + SECRET_KEY).encode()).digest()
    nonce = os.urandom(12)
    sealed = AESGCM(key=key).encrypt(nonce=nonce, data=json.dumps(record).encode(), associated_data=None)
    payload = "v1:" + base64.b64encode(nonce + sealed).decode()
    with psycopg.connect(conninfo=store_uri, autocommit=True) as conn:
        conn.execute(query="INSERT INTO hardcharger_cluster.objects (cluster_id, kind, name, payload, created_by, "
                           "origin_node, origin_instance) VALUES (%s, %s, %s, %s, %s, 'node-z', %s)",
                     params=(cluster_id, kind, name, payload, created_by, str(uuid.uuid4())))


@pytest.mark.services
def test_a_replay_makes_only_the_kinds_the_log_replays(launcher, pg_store, pki):
    """A record in the object log runs on every node as its user. One whose statement makes a
    table in a node's own catalog (which no node records: tables are each node's own) is
    refused like the user's own CREATE TABLE there; a view record of the same user is made."""
    a, b, cluster_id, env = cluster_of_two(launcher, pg_store, pki)
    admin_a, admin_b = a.running.admin(), b.running.admin()
    for admin in (admin_a, admin_b):
        admin.execute(sql="CREATE SCHEMA s")
    for sql in ["CREATE USER bob", "CREATE ROLE makers", "GRANT makers TO USER bob", "GRANT USAGE ON SCHEMA s TO makers",
                "GRANT CREATE TABLE, CREATE VIEW ON SCHEMA s TO makers"]:
        admin_a.execute(sql=sql)
    user = {"name": "bob", "role": "user", "auth_method": "token", "claims": {}}
    for kind, name, sql in [("view", "smuggled", 'CREATE TABLE "memory"."s"."smuggled" AS SELECT 1 AS x'),
                            ("view", "fair", 'CREATE VIEW "memory"."s"."fair" AS SELECT 1 AS x')]:
        record_in_the_log(store_uri=env["HARDCHARGER_RBAC_STORE_URI"], cluster_id=cluster_id, kind=kind, name=name,
                          record={"v": 2, "sql": sql, "target": ["memory", "s", name], "op": "create", "catalog": "memory",
                                  "schema": "s", "search_path": "", "user": user, "system_admin": False},
                          created_by="bob")
    assert eventually(check=lambda: settled(admin_b, user="bob", count=2), timeout=30), records(admin_b, user="bob")
    assert eventually(check=lambda: attempt(admin_b, "SELECT x FROM s.fair") == ("ok", [{"x": 1}]), timeout=30), \
        records(admin_b, user="bob")
    for admin in (admin_a, admin_b):
        assert admin.rows(sql="SELECT table_name FROM duckdb_tables() WHERE table_name = 'smuggled'") == []
    smuggled = [r for r in records(admin_b, user="bob") if r["name"] == "smuggled"]
    assert smuggled and "Use a shared catalog (DuckLake or Iceberg)" in (smuggled[0]["error"] or ""), smuggled
