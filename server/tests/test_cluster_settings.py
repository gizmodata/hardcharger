"""Explicit, administrator-only runtime SET/RESET propagation to known cluster nodes."""

import uuid

import pytest

import cluster_harness as h
from conftest import free_port
from test_cluster import alive_names, eventually, pki, start_node, two_nodes
from rbac import rbac_env


@pytest.fixture
def pair(launcher, pki):
    _, a, b = two_nodes(launcher=launcher, pki=pki)
    assert eventually(check=lambda: alive_names(a) == alive_names(b) == {"node-a", "node-b"})
    return a, b


def value(session, name):
    return session.scalar(sql=f"SELECT global_value FROM hardcharger_settings() WHERE name = 'hardcharger.{name}'")


def applied(session, sql):
    assert sorted(session.rows(sql=sql), key=lambda row: row["node_name"]) == [
        {"node_name": "node-a", "status": "applied"}, {"node_name": "node-b", "status": "applied"}]


def test_admission_timeout_has_local_global_and_cluster_scopes(pair):
    a, b = pair
    left, right = a.running.admin(), b.running.admin()
    name = "distribution_admission_timeout"
    effective = f"SELECT value FROM hardcharger_settings() WHERE name='hardcharger.{name}'"
    assert [value(session=s, name=name) for s in (left, right)] == ["300", "300"]
    left.execute(sql=f"SET GLOBAL hardcharger.{name}=60")
    assert [value(session=s, name=name) for s in (left, right)] == ["60", "300"]
    left.execute(sql=f"SET hardcharger.{name}=0")
    applied(session=right, sql=f"SET GLOBAL hardcharger.{name}=45 ON CLUSTER")
    assert [s.scalar(sql=effective) for s in (left, right)] == ["0", "45"]
    left.execute(sql=f"RESET hardcharger.{name}")
    assert left.scalar(sql=effective) == "45"
    for scope in ("SESSION", "GLOBAL"):
        for invalid in ("-1", "2147483648"):
            assert left.error(sql=f"SET {scope} hardcharger.{name}={invalid}")["sqlstate"] == "22023"
            assert left.scalar(sql=effective) == "45"
    applied(session=left, sql=f"RESET GLOBAL hardcharger.{name} ON CLUSTER")
    assert [s.scalar(sql=effective) for s in (left, right)] == ["300", "300"]


def test_hardcharger_global_is_local_unless_on_cluster_and_resets(pair):
    a, b = pair
    left, right = a.running.admin(), b.running.admin()
    initial = [value(session=s, name="query_timeout") for s in (left, right)]
    left.execute(sql="SET GLOBAL hardcharger.query_timeout = 31")
    assert value(session=right, name="query_timeout") == initial[1]
    applied(session=left, sql="SET GLOBAL hardcharger.query_timeout = 42 ON CLUSTER")
    assert [value(session=s, name="query_timeout") for s in (left, right)] == ["42", "42"]
    applied(session=right, sql="RESET GLOBAL hardcharger.query_timeout ON CLUSTER")
    assert [value(session=s, name="query_timeout") for s in (left, right)] == initial


def test_duckdb_global_is_local_unless_on_cluster_and_resets(pair):
    a, b = pair
    left, right = a.running.admin(), b.running.admin()
    initial = right.scalar(sql="SELECT current_setting('threads')")
    left.execute(sql="SET GLOBAL threads = 2")
    assert right.scalar(sql="SELECT current_setting('threads')") == initial
    applied(session=left, sql="SET GLOBAL threads TO 3 /* trailing clause */ ON CLUSTER")
    assert [s.scalar(sql="SELECT current_setting('threads')") for s in (left, right)] == [3, 3]
    applied(session=right, sql="RESET GLOBAL threads ON CLUSTER")
    assert left.scalar(sql="SELECT current_setting('threads')") == right.scalar(sql="SELECT current_setting('threads')")


def test_spill_parent_on_cluster_uses_private_children(pair, tmp_path):
    a, b = pair
    parent = tmp_path / "shared-nvme"
    applied(session=a.running.admin(), sql=f"SET GLOBAL hardcharger.cluster_spill_directory = '{parent}' ON CLUSTER")
    assert [value(session=n.running.admin(), name="cluster_spill_directory") for n in (a, b)] == [str(parent)] * 2
    children = list(parent.glob(pattern="hardcharger-spill-*"))
    assert len(children) == 2
    applied(session=b.running.admin(), sql="RESET GLOBAL hardcharger.cluster_spill_directory ON CLUSTER")
    assert [value(session=n.running.admin(), name="cluster_spill_directory") for n in (a, b)] == [""] * 2
    a.stop()
    b.stop()
    assert parent.is_dir() and not list(parent.iterdir())


@pytest.mark.parametrize("role,claims", [("readonly", {}), ("user", {}),
    ("admin", {"catalog_access": [{"catalog": "*", "access": "read"}]})])
def test_cluster_setting_requires_unrestricted_admin(pair, role, claims):
    a, _ = pair
    user = a.running.as_role(role=role, **claims)
    for sql in ("SET GLOBAL threads = 2 ON CLUSTER", "SET GLOBAL hardcharger.query_timeout = 42 ON CLUSTER",
                "RESET GLOBAL threads ON CLUSTER"):
        assert user.error(sql=sql)["code"] == "permission_denied"


def test_invalid_scopes_and_startup_settings_leave_values_alone(pair):
    a, b = pair
    admin = a.running.admin()
    initial = value(session=admin, name="query_timeout")
    for sql in ("SET hardcharger.query_timeout = 42 ON CLUSTER", "SET SESSION threads = 2 ON CLUSTER",
                "RESET threads ON CLUSTER", "SET GLOBAL hardcharger.cluster_enabled = false ON CLUSTER",
                "SET GLOBAL hardcharger.does_not_exist = 2 ON CLUSTER", "SET GLOBAL threads = ON CLUSTER"):
        assert admin.error(sql=sql)
    assert value(session=admin, name="query_timeout") == initial
    assert value(session=b.running.admin(), name="query_timeout") == initial


def test_offline_member_fails_before_any_settings_change(pair):
    a, b = pair
    admin = a.running.admin()
    initial = value(session=admin, name="query_timeout")
    b.stop()
    error = admin.error(sql="SET GLOBAL hardcharger.query_timeout = 42 ON CLUSTER")
    assert "preflight failed; no settings changed" in error["detail"]
    assert "node-b" in error["detail"]
    assert value(session=admin, name="query_timeout") == initial


def test_locked_native_node_fails_preflight_without_changes(pair):
    a, b = pair
    left, right = a.running.admin(), b.running.admin()
    left.execute(sql="SET GLOBAL threads = 4")
    right.execute(sql="SET GLOBAL threads = 2")
    right.execute(sql="SET GLOBAL lock_configuration = true")
    error = left.error(sql="SET GLOBAL threads = 3 ON CLUSTER")
    assert "preflight failed; no settings changed" in error["detail"] and "node-b" in error["detail"]
    assert left.scalar(sql="SELECT current_setting('threads')") == 4
    assert right.scalar(sql="SELECT current_setting('threads')") == 2


def test_on_cluster_requires_cluster(launcher):
    admin = launcher.start().admin()
    assert "requires a cluster" in admin.error(sql="SET GLOBAL threads = 2 ON CLUSTER")["detail"]


def test_held_stage_refuses_spill_change_and_reports_partial_application(launcher, tmp_path):
    parent = tmp_path / "new-spill"
    with h.held_stage(launcher=launcher, tmp_path=tmp_path) as held:
        left, right = (node.running.admin() for node in held.cluster.nodes)
        error = left.error(sql=f"SET GLOBAL hardcharger.cluster_spill_directory = '{parent}' ON CLUSTER")
        assert held.still_held()
    assert "changes may be partial" in error["detail"] and "staged data is retained" in error["detail"]
    assert '"node-a":"applied"' in error["detail"] and '"node-b":"error' in error["detail"]
    assert value(session=left, name="cluster_spill_directory") == str(parent)
    assert value(session=right, name="cluster_spill_directory") == ""
    # With the statement done, node-b holds nothing and takes the change.
    applied(session=left, sql=f"SET GLOBAL hardcharger.cluster_spill_directory = '{parent}' ON CLUSTER")
    assert value(session=right, name="cluster_spill_directory") == str(parent)


def test_prepared_cluster_command_does_not_apply(pair):
    a, b = pair
    admin = a.running.admin()
    response = admin.http.post(url=f"{admin.url}/prepared", headers=admin.headers(),
                               json={"sql": "SET GLOBAL hardcharger.query_timeout = 42 ON CLUSTER"})
    assert response.status_code >= 400 and "run them directly" in response.text
    assert value(session=admin, name="query_timeout") == value(session=b.running.admin(), name="query_timeout") != "42"


@pytest.mark.services
def test_store_restart_uses_live_replacement_and_reset_uses_each_startup_value(launcher, pg_store, pki):
    cluster_id = str(uuid.uuid4())
    env = rbac_env(store_uri=pg_store.new_database())
    a = start_node(launcher=launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, env=env,
                   args=["--query-timeout-seconds", "21"])
    b = start_node(launcher=launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, env=env,
                   args=["--query-timeout-seconds", "22"])
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"})
    old_instance = a.member(node_name="node-b")["instance_id"]
    left, right = a.running.admin(), b.running.admin()
    startup_threads = right.scalar(sql="SELECT current_setting('threads')")
    left.execute(sql="SET GLOBAL threads = 2")
    assert right.scalar(sql="SELECT current_setting('threads')") == startup_threads
    runtime_threads = 2 if startup_threads != 2 else 3
    applied(session=left, sql=f"SET GLOBAL threads = {runtime_threads} ON CLUSTER")
    assert [s.scalar(sql="SELECT current_setting('threads')") for s in (left, right)] == [runtime_threads, runtime_threads]
    assert left.scalar(sql="SELECT count(*) FROM hardcharger_cluster_objects() WHERE kind = 'setting'") == 0
    b.stop()
    b = start_node(launcher=launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, env=env,
                   args=["--query-timeout-seconds", "23"])
    assert eventually(check=lambda: any(m["node_name"] == "node-b" and m["instance_id"] != old_instance and m["alive"]
                                         for m in a.members()))
    assert any(m["instance_id"] == old_instance for m in a.members())
    left, right = a.running.admin(), b.running.admin()
    assert right.scalar(sql="SELECT current_setting('threads')") == startup_threads
    assert left.scalar(sql="SELECT current_setting('threads')") == runtime_threads
    applied(session=left, sql="SET GLOBAL hardcharger.query_timeout = 42 ON CLUSTER")
    assert [value(session=s, name="query_timeout") for s in (left, right)] == ["42", "42"]
    applied(session=left, sql="RESET GLOBAL hardcharger.query_timeout ON CLUSTER")
    assert [value(session=s, name="query_timeout") for s in (left, right)] == ["21", "23"]
    assert left.scalar(sql="SELECT count(*) FROM hardcharger_cluster_objects() WHERE kind = 'setting'") == 0


@pytest.mark.services
def test_a_second_live_node_of_one_name_never_starts(launcher, pg_store):
    """Node names are a node's identity in the access-control store: a second node-b while
    one runs refuses to start, and the cluster's settings change as before."""
    cluster_id = str(uuid.uuid4())
    env = rbac_env(store_uri=pg_store.new_database())
    a = start_node(launcher=launcher, cluster_id=cluster_id, node_name="node-a", env=env)
    start_node(launcher=launcher, cluster_id=cluster_id, node_name="node-b", env=env)
    with pytest.raises(pytest.fail.Exception):
        start_node(launcher=launcher, cluster_id=cluster_id, node_name="node-b", env=env)
    assert "another running server uses this server's identity" in launcher.started[-1].log()
    assert sum(m["node_name"] == "node-b" and m["alive"] for m in a.members()) == 1
    admin = a.running.admin()
    admin.execute(sql="SET GLOBAL hardcharger.query_timeout = 42 ON CLUSTER")
    assert value(session=admin, name="query_timeout") == "42"


def test_two_live_static_peers_of_one_name_fail_preflight_without_changes(launcher):
    """Without a store nothing stops two servers calling themselves node-b. Peers listed by
    address can then name one node twice, and ON CLUSTER refuses before changing anything
    rather than pick one of them."""
    cluster_id = str(uuid.uuid4())
    port_a, port_b1, port_b2 = free_port(), free_port(), free_port()
    a = start_node(launcher=launcher, cluster_id=cluster_id, node_name="node-a", cluster_port=port_a,
                   peers=[f"http://127.0.0.1:{port_b1}", f"http://127.0.0.1:{port_b2}"])
    b1 = start_node(launcher=launcher, cluster_id=cluster_id, node_name="node-b", cluster_port=port_b1,
                    peers=[f"http://127.0.0.1:{port_a}"])
    b2 = start_node(launcher=launcher, cluster_id=cluster_id, node_name="node-b", cluster_port=port_b2,
                    peers=[f"http://127.0.0.1:{port_a}"])
    assert eventually(check=lambda: sum(m["node_name"] == "node-b" and m["alive"] for m in a.members()) == 2), a.members()
    sessions = [a.running.admin(), b1.running.admin(), b2.running.admin()]
    initial = [value(session=s, name="query_timeout") for s in sessions]
    error = a.running.admin().error(sql="SET GLOBAL hardcharger.query_timeout = 42 ON CLUSTER")
    assert "ON CLUSTER preflight failed; no settings changed: ambiguous live node name node-b" in error["detail"], error
    assert [value(session=s, name="query_timeout") for s in sessions] == initial
    b2.stop()
    assert eventually(check=lambda: sum(m["node_name"] == "node-b" and m["alive"] for m in a.members()) == 1), a.members()
    applied(session=sessions[0], sql="SET GLOBAL hardcharger.query_timeout = 42 ON CLUSTER")
    assert [value(session=s, name="query_timeout") for s in sessions[:2]] == ["42", "42"]


def test_read_only_session_stays_local_and_refuses_cluster_commands(pair):
    a, b = pair
    left, right = a.running.admin(), b.running.admin()
    initial = [value(session=s, name="query_timeout") for s in (left, right)]
    reader = a.running.client().new_session(options={"read_only": True})
    assert reader.options()["hardcharger_distribution"] == "off"
    assert reader.scalar(sql="SELECT 42") == 42
    for sql in (
        "SET GLOBAL hardcharger.query_timeout = 42 ON CLUSTER",
        "SET GLOBAL threads = 2 ON CLUSTER",
        "RESET GLOBAL threads ON CLUSTER",
        "EXPLAIN DISTRIBUTED SELECT 42",
        "CREATE TABLE readonly_cluster_write AS SELECT 1 AS n",
    ):
        problem = reader.error(sql=sql)
        assert problem["code"] == "read_only", problem
        assert problem["sqlstate"] == "25006", problem
    reader.execute(sql="SET hardcharger.query_timeout = 10")
    reader.execute(sql="SET hardcharger.distribution_admission_timeout = 23")
    assert reader.scalar(sql="SELECT value FROM hardcharger_settings() "
                             "WHERE name = 'hardcharger.distribution_admission_timeout'") == "23"
    assert reader.error(sql="SET GLOBAL hardcharger.distribution_admission_timeout=0")["sqlstate"] == "25006"
    reader.execute(sql="RESET hardcharger.distribution_admission_timeout")
    problem = reader.error(sql="SET hardcharger.query_timeout = 11; "
                               "SET GLOBAL hardcharger.query_timeout = 42 ON CLUSTER")
    assert problem["code"] == "read_only", problem
    assert reader.scalar(sql="SELECT value FROM hardcharger_settings() "
                             "WHERE name = 'hardcharger.query_timeout'") == "10"
    assert [value(session=s, name="query_timeout") for s in (left, right)] == initial
    # Transition also overrides a previously forced distribution mode.
    left.execute(sql="SET SESSION hardcharger.distribution = 'force'")
    response = left.set_options(options={"read_only": True})
    assert response.status_code == 200, response.text
    assert left.options()["hardcharger_distribution"] == "off"
    assert left.scalar(sql="SELECT 43") == 43
    reader.close()
    left.close()
    right.close()
