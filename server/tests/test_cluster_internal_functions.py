"""The distributed planner's internal table functions (hardcharger_cluster_fragments, _stage)
that ordinary users may call, because a statement the planner wrote calls them as its user.
What they must never let a user do: read a stage no statement of theirs left, or do on the
other nodes what the user's own session may not do here."""

import pytest

import cluster_harness as h
from test_cluster import alive_names, eventually, pki, two_nodes  # noqa: F401 (pki is a fixture)


def literal(text: str) -> str:
    return "'" + text.replace("'", "''") + "'"


@pytest.fixture
def pair(launcher, pki):
    _, a, b = two_nodes(launcher=launcher, pki=pki)
    assert eventually(check=lambda: alive_names(a) == alive_names(b) == {"node-a", "node-b"})
    return a, b


def test_a_stage_a_running_statement_holds_is_read_by_its_principal_only(launcher, tmp_path):
    with h.held_stage(launcher=launcher, tmp_path=tmp_path) as held:
        a, b = (node.running for node in held.cluster.nodes)
        named = f"hardcharger_cluster_stage({literal(held.id)}, "
        # Its principal reads it, from another session too.
        assert len(b.admin().rows(sql=f"SELECT * FROM {named}NULL)")) == 1
        # Nobody else does, where it is held or through the other node: the answer of an id
        # that names nothing, without the holder's name.
        unused = held.id[:-1] + ("1" if held.id[-1] != "1" else "2")
        nothing = b.admin().error(sql=f"SELECT * FROM hardcharger_cluster_stage({literal(unused)}, NULL)")["detail"]
        for node in (b, a):
            for who in (node.as_role(role="admin", subject="someone-else"), node.as_role(role="user", subject="sam")):
                for where in ("NULL", literal("node-b")):
                    if node is a and where == "NULL":
                        continue  # node-a's own stages: it holds none
                    problem = who.error(sql=f"SELECT * FROM {named}{where})")["detail"]
                    assert f"no stage {held.id} on this node" in problem and "admin" not in problem, problem
                    if node is b and where == "NULL":
                        assert problem == nothing.replace(unused, held.id), (problem, nothing)
        # A stage is read whole, and listed as what it is: the function takes no partition, row
        # to start from or count of them, and the listing has no columns for them.
        for more in ("'0'", "'0', '0'", "'0', '0', 'counts'"):
            problem = b.admin().error(sql=f"SELECT * FROM {named}NULL, {more})")
            assert "No function matches" in problem["detail"] and "hardcharger_cluster_stage(" in problem["detail"], problem
        listed = b.admin().rows(sql=f"SELECT * FROM hardcharger_cluster_stages() WHERE id = {literal(held.id)}")
        assert [sorted(row) for row in listed] == [sorted(["id", "principal", "rows", "bytes", "declared_only", "spilled", "created_at"])], listed
        assert held.still_held()


def test_a_read_only_session_writes_nothing_through_the_cluster_functions(pair):
    a, b = pair
    admin = a.running.admin()
    admin.execute(sql="CREATE TABLE ro_target (n INTEGER)")
    b.running.admin().execute(sql="CREATE TABLE ro_target (n INTEGER)")
    reader = a.running.client().new_session(options={"read_only": True})
    writes = [
        "SELECT * FROM hardcharger_cluster_fragments('INSERT INTO ro_target VALUES (1)', 'node-a,node-b')",
        "SELECT * FROM hardcharger_cluster_fragments('INSERT INTO ro_target VALUES (2) RETURNING n', 'node-b')",
    ]
    for sql in writes:
        problem = reader.error(sql=sql)
        assert problem and problem["code"] == "read_only", (sql, problem)
    for node in (a, b):
        assert node.running.admin().scalar(sql="SELECT count(*) FROM ro_target") == 0


def test_a_token_limited_to_reading_writes_nothing_through_the_cluster_functions(pair):
    a, b = pair
    for node in (a, b):
        node.running.admin().execute(sql="CREATE TABLE limited_target (n INTEGER)")
    limited = a.running.as_role(role="admin", subject="lim", catalog_access=[{"catalog": "*", "access": "read"}])
    problem = limited.error(sql="SELECT * FROM hardcharger_cluster_fragments("
                                "'INSERT INTO limited_target VALUES (1)', 'node-a,node-b')")
    assert problem, "a read-only catalog_access token wrote through the fragments"
    for node in (a, b):
        assert node.running.admin().scalar(sql="SELECT count(*) FROM limited_target") == 0


def test_ordinary_users_cannot_drive_the_exchange_diagnostic(pair):
    a, _ = pair
    pat = a.running.as_role(role="user", subject="pat")
    for sql in ("SELECT * FROM hardcharger_cluster_exchange_run('SELECT 1 AS k', 'k', 'SELECT * FROM {exchange}')",
                "SELECT * FROM hardcharger_cluster_exchange_endpoint()",
                "SELECT * FROM hardcharger_cluster_stages()",
                "SELECT * FROM hardcharger_cluster_query('SELECT 1')"):
        problem = pat.error(sql=sql)
        assert problem and problem["code"] == "permission_denied", (sql, problem)
