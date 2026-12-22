"""The plan-based planner for users who are not administrators.

A statement is planned on the caller's own connection (bound and checked as the caller) and every
stage runs on every node as the caller, where access control applies again. Every user gets on
the cluster exactly what they get on one node: the rows, the masked values, the same refusal.
Where the stages run as the caller would not give that (row or masking policies, which a node
would apply a second time; a view read with its owner's rights), the statement runs on one node,
and EXPLAIN DISTRIBUTED says why without naming any object, policy or value."""

import json
import shutil
import threading
import time
import uuid
from concurrent.futures import ThreadPoolExecutor

import pytest

from rbac import mint, rbac_env
from test_cluster import alive_names, eventually, pki, start_node  # noqa: F401 (pki is a fixture)

pytestmark = pytest.mark.services

FILES = 4
ROWS_PER_FILE = 2500


def make_lake(launcher, directory) -> None:
    """A DuckLake with two tables of FILES files each, written by a server of its own and closed,
    so every node can attach it read-only."""
    (directory / "files").mkdir(parents=True)
    writer = launcher.start(args=["--init-sql-commands", "SET threads=2"], startup_seconds=60)
    s = writer.admin()
    s.execute(sql="INSTALL ducklake; LOAD ducklake")
    s.execute(sql=f"ATTACH 'ducklake:{directory}/lake.ducklake' AS lake (DATA_PATH '{directory}/files/')")
    s.execute(sql="CREATE TABLE lake.main.t (k BIGINT, g INTEGER, region VARCHAR, secret BIGINT)")
    s.execute(sql="CREATE TABLE lake.main.u (k BIGINT, label VARCHAR)")
    # One file of several row groups.
    s.execute(sql="CREATE TABLE lake.main.big AS SELECT i AS k, i % 7 AS g FROM range(1200000) r(i)")
    for f in range(FILES):
        lo, hi = f * ROWS_PER_FILE, (f + 1) * ROWS_PER_FILE
        s.execute(sql=f"INSERT INTO lake.main.t SELECT i, i % 7, CASE WHEN i % 3 = 0 THEN 'EU' ELSE 'US' END, i * 10 "
                      f"FROM range({lo}, {hi}) r(i)")
        s.execute(sql=f"INSERT INTO lake.main.u SELECT i, 'l' || (i % 11) FROM range({lo}, {hi}) r(i) WHERE i % 2 = 0")
    s.execute(sql="DETACH lake")
    s.close()
    writer.stop()


@pytest.fixture
def lake_cluster(launcher, pg_store, pki, tmp_path):
    directory = tmp_path / "lake"
    make_lake(launcher=launcher, directory=directory)
    cluster_id = str(uuid.uuid4())
    env = rbac_env(store_uri=pg_store.new_database())
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, env=env,
                   args=["--init-sql-commands", "SET threads=2"])
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, env=env,
                   args=["--init-sql-commands", "SET threads=2"])
    assert eventually(check=lambda: alive_names(a) == alive_names(b) == {"node-a", "node-b"}, timeout=30)
    for node in (a, b):
        s = node.running.admin()
        s.execute(sql="INSTALL ducklake; LOAD ducklake")
        # The cluster replays an ATTACH to the other nodes too: whichever comes first attaches it.
        attach = f"ATTACH IF NOT EXISTS 'ducklake:{directory}/lake.ducklake' AS lake (READ_ONLY, DATA_PATH '{directory}/files/')"
        try:
            s.execute(sql=attach)
        except Exception as error:  # noqa: BLE001
            assert "already exists" in str(error), error
        assert eventually(check=lambda: s.scalar(sql="SELECT count(*) FROM duckdb_databases() WHERE database_name = 'lake'") == 1)
    admin = a.running.admin()
    for sql in ["CREATE ROLE analysts", "CREATE ROLE eu_team",
                "CREATE USER pat", "CREATE USER eve", "CREATE USER sam", "CREATE USER vic",
                "GRANT analysts TO USER pat", "GRANT analysts TO USER eve", "GRANT eu_team TO USER eve",
                "GRANT SELECT ON lake.main.t TO analysts", "GRANT SELECT ON lake.main.u TO analysts",
                "GRANT SELECT ON lake.main.big TO analysts"]:
        admin.execute(sql=sql)
    return a, b, admin


def session_of(node, user: str):
    return node.running.client(token=mint(user=user)).new_session()


def wait_for_grants_on(node, user: str, sql: str) -> None:
    """The store's users and grants reach another node with its next look at the store."""
    last = []

    def ready() -> bool:
        try:
            session_of(node=node, user=user).rows(sql=sql)
            return True
        except Exception as error:  # noqa: BLE001
            last[:] = [str(error)[:400]]
            return False

    assert eventually(check=ready, timeout=30), f"{user}'s grants never reached {node.node_name}: {last}"


def explain(session, sql: str) -> dict:
    """EXPLAIN DISTRIBUTED under force: whether the planner would put stages on the nodes at all."""
    session.execute(sql="SET hardcharger.distribution = 'force'")
    try:
        return {r["item"]: r["value"] for r in session.rows(sql=f"EXPLAIN DISTRIBUTED {sql}")}
    finally:
        session.execute(sql="SET hardcharger.distribution = 'off'")


def rows_both_ways(session, sql: str, mode: str) -> tuple[list, list]:
    session.execute(sql=f"SET hardcharger.distribution = '{mode}'")
    distributed = session.rows(sql=sql)
    session.execute(sql="SET hardcharger.distribution = 'off'")
    alone = session.rows(sql=sql)
    return distributed, alone


STATEMENTS = {
    "scan": "SELECT k, region, secret FROM lake.main.t WHERE g = 3 ORDER BY k",
    "aggregate": "SELECT g, count(*) AS n, sum(secret) AS s, max(region) AS r FROM lake.main.t GROUP BY g ORDER BY g",
    "join": "SELECT u.label, count(*) AS n, sum(t.secret) AS s FROM lake.main.t AS t JOIN lake.main.u AS u ON t.k = u.k "
            "GROUP BY u.label ORDER BY u.label",
}


def test_a_user_with_plain_grants_runs_distributed_and_gets_the_one_node_answer(lake_cluster):
    a, b, _ = lake_cluster
    # Both grants: the join reads u on node-b too, and each grant reaches it on its own.
    wait_for_grants_on(node=b, user="pat", sql="SELECT count(*) FROM lake.main.t JOIN lake.main.u USING (k)")
    pat = session_of(node=a, user="pat")
    for name, sql in STATEMENTS.items():
        plan = explain(session=pat, sql=sql)
        assert plan.get("planner") == "plan", (name, plan)
        assert plan.get("eligible") == "true", (name, plan)
        distributed, alone = rows_both_ways(session=pat, sql=sql, mode="force")
        assert alone and distributed == alone, name
    # The lake's catalog (the server's to read, not pat's) gives the join's key ranges: the
    # cuts are values of a key pat reads, of a table no policy applies to for pat.
    plan = explain(session=pat, sql=STATEMENTS["join"])
    assert "can be read in key ranges cut at" in (plan.get("placement") or ""), plan
    # The stages ran on node-b as pat (a token of pat's), never as the administrator.
    validated = [r.get("user") for r in b.running.log_records() if r.get("message") == "Bearer Token was validated successfully"]
    assert "pat" in validated, validated


def test_a_users_table_of_one_big_file_is_split_by_row_groups(lake_cluster, tmp_path):
    a, b, _ = lake_cluster
    # A directory of its own: on Linux /tmp holds the lake's files too, and a glob that reaches
    # them is refused for that reason before READ FILESYSTEM is asked.
    elsewhere = tmp_path / "not-the-lake"
    elsewhere.mkdir()
    sql = "SELECT g, count(*) AS n, sum(k) AS s FROM lake.main.big GROUP BY g ORDER BY g"
    wait_for_grants_on(node=b, user="pat", sql="SELECT count(*) FROM lake.main.big")
    pat = session_of(node=a, user="pat")
    # pat holds SELECT on the table and no right to read files: where the file's row groups
    # start is the server's to read, and says nothing of what is in the rows.
    with pytest.raises(Exception, match="READ FILESYSTEM"):
        pat.rows(sql=f"SELECT count(*) FROM glob('{elsewhere.as_posix()}/*')")
    plan = explain(session=pat, sql=sql)
    assert "lake.main.big: 1 file shared out by row numbers cut at " in (plan.get("placement") or ""), plan
    # A user can see the plan's share and slot counts but not engine settings.
    workers = json.loads(s=plan["worker_capacity"])
    assert set(workers) == {"node-a", "node-b"}
    assert all(set(worker) == {"base_slots", "replacement_slots"} for worker in workers.values())
    distributed, alone = rows_both_ways(session=pat, sql=sql, mode="force")
    assert alone and distributed == alone
    # sam holds no grant: the refusal of one node, and nothing about the table's files.
    sam = session_of(node=a, user="sam")
    refusals = []
    for mode in ("off", "force"):
        sam.execute(sql=f"SET hardcharger.distribution = '{mode}'")
        with pytest.raises(Exception) as refused:
            sam.rows(sql=sql)
        refusals.append(str(refused.value).split('"request_id"')[0])
    assert refusals[0] == refusals[1] and "row numbers" not in refusals[1], refusals


def test_a_user_without_a_grant_gets_the_one_node_refusal(lake_cluster):
    a, b, _ = lake_cluster
    wait_for_grants_on(node=b, user="pat", sql="SELECT count(*) FROM lake.main.t")
    sam = session_of(node=a, user="sam")
    for mode in ("force", "auto", "cluster"):
        for sql in STATEMENTS.values():
            sam.execute(sql=f"SET hardcharger.distribution = '{mode}'")
            distributed = sam.error(sql=sql)
            sam.execute(sql="SET hardcharger.distribution = 'off'")
            alone = sam.error(sql=sql)
            same = ("code", "detail", "sqlstate", "status")
            assert {k: distributed.get(k) for k in same} == {k: alone.get(k) for k in same}, (mode, sql, distributed, alone)
            assert alone["code"] == "permission_denied", alone


def policies(admin) -> None:
    for sql in ["CREATE ROW POLICY eu_rows ON lake.main.t TO eu_team USING (region = 'EU')",
                "CREATE ROW POLICY analysts_rows ON lake.main.t TO analysts USING (g <> 5)",
                # Not idempotent: applied twice, it would show secret + 2000000.
                "CREATE MASKING POLICY shift AS (v BIGINT) RETURNS BIGINT -> v + 1000000",
                "ALTER TABLE lake.main.t MODIFY COLUMN secret SET MASKING POLICY shift"]:
        admin.execute(sql=sql)


def test_policy_holders_get_the_one_node_rows_and_masks_and_see_no_plan_detail(lake_cluster):
    a, b, admin = lake_cluster
    policies(admin=admin)
    wait_for_grants_on(node=b, user="eve", sql="SELECT count(*) FROM lake.main.t")
    for user in ("pat", "eve"):
        session = session_of(node=a, user=user)
        assert session.scalar(sql="SELECT min(secret) FROM lake.main.t") >= 1_000_000  # the mask applies
        for name, sql in STATEMENTS.items():
            distributed, alone = rows_both_ways(session=session, sql=sql, mode="auto")
            assert alone and distributed == alone, (user, name)
            plan = explain(session=session, sql=sql)
            assert plan.get("eligible") != "true", (user, name, plan)
            text = str(plan)
            for hidden in ("1000000", "region", "EU", "eu_rows", "analysts_rows", "shift", "secret +", "g <> 5"):
                assert hidden not in text, (user, name, hidden, plan)
            assert "row or masking policies apply" in plan.get("reason", ""), plan
            # force: refused with that neutral reason, never run on the nodes.
            session.execute(sql="SET hardcharger.distribution = 'force'")
            problem = session.error(sql=sql)
            session.execute(sql="SET hardcharger.distribution = 'off'")
            assert "row or masking policies apply" in problem["detail"], problem
            for hidden in ("eu_rows", "shift", "1000000"):
                assert hidden not in problem["detail"], problem
    # A table no policy governs still runs distributed for the same users.
    eve = session_of(node=a, user="eve")
    plan = explain(session=eve, sql="SELECT label, count(*) FROM lake.main.u GROUP BY label")
    assert plan.get("eligible") == "true", plan


def test_set_role_sessions_stay_on_one_node(lake_cluster):
    a, b, admin = lake_cluster
    admin.execute(sql="GRANT SELECT ON lake.main.u TO eu_team")
    wait_for_grants_on(node=b, user="eve", sql="SELECT count(*) FROM lake.main.u")
    eve = session_of(node=a, user="eve")
    eve.execute(sql="SET ROLE eu_team")
    sql = "SELECT label, count(*) AS n FROM lake.main.u GROUP BY label ORDER BY label"
    distributed, alone = rows_both_ways(session=eve, sql=sql, mode="auto")
    assert distributed == alone
    # eu_team alone may not read t: the narrower role holds on the cluster as on one node.
    assert eve.error(sql="SELECT count(*) FROM lake.main.t")["code"] == "permission_denied"
    eve.execute(sql="SET hardcharger.distribution = 'force'")
    assert "SET ROLE" in eve.error(sql=sql)["detail"]


def test_a_set_role_sessions_work_on_the_nodes_acts_with_that_role_only(lake_cluster):
    """What a session that said SET ROLE runs on the nodes (fragments, on another node and on this one)
    acts with that role only, as the session does: no grant of the user's other roles, and
    is_role_active() answers as in the session."""
    a, b, admin = lake_cluster
    admin.execute(sql="GRANT SELECT ON lake.main.u TO eu_team")

    def role_reads_u_on_b() -> bool:  # eu_team's own grant has reached node-b (every role of eve's reads u already)
        try:
            there = session_of(node=b, user="eve")
            there.execute(sql="SET ROLE eu_team")
            there.rows(sql="SELECT count(*) FROM lake.main.u")
            return True
        except Exception:  # noqa: BLE001
            return False

    assert eventually(check=role_reads_u_on_b, timeout=60)
    eve = session_of(node=a, user="eve")
    eve.execute(sql="SET ROLE eu_team")
    assert eve.error(sql="SELECT count(*) FROM lake.main.t")["code"] == "permission_denied"
    own = eve.scalar(sql="SELECT count(*) FROM lake.main.u")
    for node in ("node-b", "node-a"):
        error = eve.error(sql=f"SELECT * FROM hardcharger_cluster_fragments('SELECT count(*) AS n FROM lake.main.t', '{node}')")
        assert "lake.main.t" in error.get("detail", "") and "privilege" in error.get("detail", ""), (node, error)
        rows = eve.rows(sql=f"SELECT * FROM hardcharger_cluster_fragments('SELECT count(*) AS n FROM lake.main.u', '{node}')")
        assert rows == [{"n": own}], (node, rows)
        roles = eve.rows(sql="SELECT * FROM hardcharger_cluster_fragments("
                             f"'SELECT is_role_active(''analysts'') AS analysts, is_role_active(''eu_team'') AS eu_team', '{node}')")
        assert roles == [{"analysts": False, "eu_team": True}], (node, roles)
    # A fragment is a query: a statement that changes something is not sent to any node.
    error = eve.error(sql="SELECT * FROM hardcharger_cluster_fragments('CREATE TABLE lake.main.mine AS SELECT 1 AS i', 'node-b')")
    assert "runs one query (a SELECT)" in error.get("detail", ""), error
    # With every role again, the same fragments read t.
    eve.execute(sql="RESET ROLE")
    assert eve.rows(sql="SELECT * FROM hardcharger_cluster_fragments('SELECT count(*) AS n FROM lake.main.t', 'node-b')")[0]["n"] > 0


def test_a_view_read_with_its_owners_rights_stays_on_one_node_and_hides_what_it_reads(lake_cluster):
    a, b, admin = lake_cluster
    admin.execute(sql="CREATE VIEW lake_v AS SELECT g, count(*) AS n FROM lake.main.t GROUP BY g")
    admin.execute(sql="CREATE ROLE view_readers")
    admin.execute(sql="GRANT SELECT ON lake_v TO view_readers")
    admin.execute(sql="GRANT view_readers TO USER vic")
    wait_for_grants_on(node=a, user="vic", sql="SELECT * FROM lake_v")  # it runs on node-a alone
    vic = session_of(node=a, user="vic")  # no grant on lake.main.t
    assert vic.error(sql="SELECT count(*) FROM lake.main.t")["code"] == "permission_denied"
    sql = "SELECT * FROM lake_v ORDER BY g"
    distributed, alone = rows_both_ways(session=vic, sql=sql, mode="auto")
    assert alone and distributed == alone
    plan = explain(session=vic, sql=sql)
    assert plan.get("eligible") != "true", plan
    assert "lake.main" not in str(plan) and '"t"' not in str(plan), plan
    assert "view with its owner's rights" in plan.get("reason", ""), plan


def test_a_lake_attached_on_two_nodes_at_once_keeps_its_grants(lake_cluster, tmp_path):
    """Each node's own ATTACH meets the other's, replayed: one of the two fails ("already
    exists"). It left the attached catalog marked as one that could not be listed, and users
    were refused in it on that node until its next ATTACH."""
    a, b, _ = lake_cluster
    here = [node.running.admin() for node in (a, b, b)]
    wait_for_grants_on(node=b, user="pat", sql="SELECT count(*) FROM lake.main.t")
    pat = session_of(node=b, user="pat")
    last = {}

    def reads(name: str) -> bool:
        try:
            pat.rows(sql=f"SELECT count(*) FROM {name}.main.t")
            return True
        except Exception as error:  # noqa: BLE001
            last[name] = str(error)[:300]
            return False

    refused = []
    for n in range(60):  # each ATTACH lists every catalog again, so many more would be slow
        name = f"race{n}"
        shutil.copy(tmp_path / "lake" / "lake.ducklake", tmp_path / "lake" / f"{name}.ducklake")
        attach = (f"ATTACH IF NOT EXISTS 'ducklake:{tmp_path}/lake/{name}.ducklake' AS {name} "
                  f"(READ_ONLY, DATA_PATH '{tmp_path}/lake/files/')")
        together = threading.Barrier(len(here))

        def run(session, wait: float, sql: str = attach, start: threading.Barrier = together) -> None:
            start.wait()
            time.sleep(wait)  # the second and third meet the first at different points
            try:
                session.execute(sql=sql)
            except Exception as error:  # noqa: BLE001
                assert "already exists" in str(error), error

        with ThreadPoolExecutor(max_workers=len(here)) as pool:
            for done in [pool.submit(run, session=session, wait=0.0007 * k * (1 + n % 2)) for k, session in enumerate(here)]:
                done.result()
        # Granted on node-b, so the grant applies there at once; checked before the next ATTACH,
        # which lists the earlier catalogs again.
        here[1].execute(sql=f"GRANT SELECT ON {name}.main.t TO analysts")
        if not eventually(check=lambda of=name: reads(of), timeout=2):
            refused.append(last[name])
    assert not refused, (len(refused), refused[0])
