"""hardcharger_settings()'s default_value column against the server itself.

The defaults come from the configuration's own defaults, so on a server started with no
options, every setting's live value is its reported default. The few without a fixed
default (the version, this process's id) are named, and checked for what they are.
"""

import re
import json
import subprocess
import pytest
import yaml

from conftest import BINARY, LENIENT_SIGN_IN, free_port

# Settings whose value on a fresh server is not a fixed default.
NO_FIXED_DEFAULT = {
    "hardcharger.version",      # the build's version
    "hardcharger.instance_id",  # a new UUID for every process
}


def settings(server) -> dict[str, dict]:
    rows = server.admin().rows(sql="SELECT name, value, global_value, default_value, scope FROM hardcharger_settings()")
    assert rows, "hardcharger_settings() returned no rows"
    return {row["name"]: row for row in rows}


def test_every_reported_default_is_the_live_value_on_a_fresh_server(launcher):
    server = launcher.start()
    by_name = settings(server=server)
    fixture_overrides = {"hardcharger.host": "127.0.0.1", "hardcharger.port": str(server.port),
                         # The launcher's (conftest.LENIENT_SIGN_IN).
                         **{"hardcharger." + name.removeprefix("HARDCHARGER_").lower(): value
                            for name, value in LENIENT_SIGN_IN.items()}}
    checked = []
    for name, row in by_name.items():
        if name in NO_FIXED_DEFAULT:
            continue
        assert row["value"] == fixture_overrides.get(name, row["default_value"]), row
        if row["global_value"] is not None:
            assert row["global_value"] == row["value"], row
        checked.append(name)
    # Every setting but the named few was compared, and the named ones exist.
    assert len(checked) == len(by_name) - len(NO_FIXED_DEFAULT), (checked, sorted(by_name))
    assert by_name["hardcharger.exchange_bloom_max_bytes"]["default_value"] == str(64 << 20)
    assert "hardcharger.max_queued_statements" in checked
    assert re.fullmatch(r"[0-9a-f-]{36}", by_name["hardcharger.instance_id"]["value"]), by_name["hardcharger.instance_id"]


def test_max_queued_statements_defaults_to_eight_times_concurrency(launcher):
    # The documented default (-1: 8 x max_concurrent_statements), as the option has it.
    row = settings(server=launcher.start())["hardcharger.max_queued_statements"]
    assert row["default_value"] == "-1", row
    assert row["value"] == "-1", row
    usage = __import__("subprocess").run(args=[str(BINARY), "--help"], capture_output=True, text=True,
                                         check=True).stdout
    assert "-1: 8 x concurrency" in usage, usage


def test_a_changed_setting_differs_from_its_default(launcher):
    # The positive twin: the comparison above sees a value that isn't the default.
    server = launcher.start(args=["--max-queued-statements", "5", "--max-queue-wait", "60"])
    by_name = settings(server=server)
    assert by_name["hardcharger.max_queued_statements"]["value"] == "5", by_name["hardcharger.max_queued_statements"]
    assert by_name["hardcharger.max_queued_statements"]["default_value"] == "-1"
    assert by_name["hardcharger.max_queue_wait"]["value"] == "60", by_name["hardcharger.max_queue_wait"]
    assert by_name["hardcharger.max_queue_wait"]["default_value"] == "300"
    # RESET goes back to the startup value, not to the built-in default.
    admin = server.admin()
    admin.execute(sql="SET GLOBAL hardcharger.max_queued_statements = 9")
    assert settings(server=server)["hardcharger.max_queued_statements"]["value"] == "9"
    admin.execute(sql="RESET GLOBAL hardcharger.max_queued_statements")
    assert settings(server=server)["hardcharger.max_queued_statements"]["value"] == "5"
    admin.execute(sql="SET GLOBAL hardcharger.max_queued_statements = -1")
    assert settings(server=server)["hardcharger.max_queued_statements"]["value"] == "-1"


@pytest.mark.parametrize("enabled", [True, False])
def test_cluster_enabled_reports_membership_and_requires_restart(launcher, tmp_path, enabled):
    # Without a cluster_port the server is in no cluster, whatever the option says: false
    # (test_cluster.py's disable/re-enable test sees true on a member).
    config = tmp_path / "cluster.yaml"
    config.write_text(f"cluster_enabled: {'true' if enabled else 'false'}\n", encoding="utf-8")
    admin = launcher.start(args=["--config", str(config)]).admin()
    value = "false"
    rows = admin.rows(sql="SELECT name, value, global_value, default_value, scope, settable, input_type, cli_flag, env_var "
                          "FROM hardcharger_settings() WHERE name = 'hardcharger.cluster_enabled'")
    assert rows == [{"name": "hardcharger.cluster_enabled", "value": value, "global_value": value,
                     "default_value": "false", "scope": "STARTUP", "settable": False, "input_type": "BOOLEAN",
                     "cli_flag": "--cluster-enabled", "env_var": "HARDCHARGER_CLUSTER_ENABLED"}]
    for command in ("SET hardcharger.cluster_enabled = false", "SET GLOBAL hardcharger.cluster_enabled = true",
                    "RESET hardcharger.cluster_enabled"):
        error = admin.error(sql=command)
        assert "fixed at server startup" in error["detail"] and "--cluster-enabled" in error["detail"]
    assert admin.scalar(sql="SELECT value FROM hardcharger_settings() WHERE name = 'hardcharger.cluster_enabled'") == value


@pytest.mark.parametrize("role", ["coordinator", "worker", "both"])
def test_cluster_role_reports_yaml_value_and_requires_restart(launcher, tmp_path, role):
    config = tmp_path / "cluster.yaml"
    config.write_text(f"cluster_role: {role}\n", encoding="utf-8")
    admin = launcher.start(args=["--config", str(config)]).admin()
    rows = admin.rows(sql="SELECT name, value, global_value, default_value, scope, settable, cli_flag, env_var "
                          "FROM hardcharger_settings() WHERE name = 'hardcharger.cluster_role'")
    assert rows == [{"name": "hardcharger.cluster_role", "value": role, "global_value": role,
                     "default_value": "both", "scope": "STARTUP", "settable": False,
                     "cli_flag": "--cluster-role", "env_var": "HARDCHARGER_CLUSTER_ROLE"}]
    for command in ("SET hardcharger.cluster_role = 'worker'", "RESET GLOBAL hardcharger.cluster_role"):
        error = admin.error(sql=command)
        assert "fixed at server startup" in error["detail"] and "--cluster-role" in error["detail"]
    assert admin.scalar(sql="SELECT value FROM hardcharger_settings() WHERE name = 'hardcharger.cluster_role'") == role


def test_operational_settings_report_configuration_and_visibility(launcher, tmp_path):
    config = {
        "cluster_node_name": "configured-node", "cluster_port": 31438,
        "cluster_advertise_url": "https://node.example:31438",
        "cluster_client_url": "https://node.example:31437/chargewire",
        "cluster_peers": ["https://peer-a.example:31438", "https://peer-b.example:31438"],
        "cluster_heartbeat_seconds": 7, "cluster_stage_memory_bytes": 1048576,
        "cluster_stream_idle_seconds": 45, "cluster_node_timeout_seconds": 20, "cluster_exchange_port": 31439,
        "cluster_identity_source": "subject_cn", "cluster_insecure_peers": True,
        "max_result_partitions": 4, "result_batch_rows": 4096, "result_retention_seconds": 120,
        "default_catalog": "settings_catalog", "default_schema": "reports",
        "host": "127.0.0.1", "port": free_port(), "health_port": free_port(),
        "web_ui": False, "web_ui_remote_servers": False,
        "metrics_port": 0, "metrics_bind_address": "127.0.0.1",
        "block_sensitive_paths": False, "block_unredacted_secrets": False,
    }
    # Saved cluster settings remain inspectable while disabled, with no outbound traffic.
    path = tmp_path / "operations.yaml"
    path.write_text(yaml.safe_dump({**config, "cluster_enabled": False, "enable_metrics": False,
                                   "init_sql_commands": "ATTACH ':memory:' AS settings_catalog; CREATE SCHEMA settings_catalog.reports"}),
                    encoding="utf-8")
    server = launcher.start(args=["--config", str(path)], port=config["port"])
    admin = server.admin()
    rows = {r["name"]: r for r in admin.rows(sql="SELECT * FROM hardcharger_settings()")}
    options = {o["name"]: o for o in json.loads(subprocess.check_output(args=[str(BINARY), "--print-options-json"]))["options"]}
    for name, value in config.items():
        row = rows[f"hardcharger.{name}"]
        expected = json.dumps(value, separators=(",", ":")) if isinstance(value, (list, bool)) else str(value)
        assert row["value"] == expected and row["global_value"] == expected, row
        assert row["scope"] == "STARTUP" and row["settable"] is False and row["session_value"] is None, row
        assert row["cli_flag"] == options[name]["flag"] and row["env_var"] == options[name]["env"], row
        expected_default = "[]" if name == "cluster_peers" else options[name]["default"]
        assert row["default_value"] == expected_default, row
        for command in (f"SET GLOBAL hardcharger.{name} = 'changed'", f"RESET hardcharger.{name}"):
            assert "fixed at server startup" in admin.error(sql=command)["detail"]
    public = {"max_result_partitions", "result_batch_rows", "result_retention_seconds", "web_ui", "web_ui_remote_servers"}
    user = server.as_role(role="readonly")
    visible = {r["name"] for r in user.rows(sql="SELECT name FROM hardcharger_settings()")}
    assert visible & {f"hardcharger.{name}" for name in config} == {f"hardcharger.{name}" for name in public}
    # Credentials are not introduced into the inventory, even for administrators.
    assert not {"hardcharger.admin_password", "hardcharger.secret_key", "hardcharger.oauth_client_secret",
                "hardcharger.audit_chain_key", "hardcharger.rbac_store_uri"} & rows.keys()


def test_cluster_setting_urls_redact_credentials(launcher, tmp_path):
    import secrets
    password = secrets.token_urlsafe(nbytes=24)
    token = secrets.token_urlsafe(nbytes=24)
    authority = f"https://user:{password}@peer.example:31438"
    signed = f"https://peer.example:31438?token={token}"
    path = tmp_path / "urls.yaml"
    path.write_text(yaml.safe_dump({"cluster_enabled": False, "cluster_advertise_url": authority,
                                   "cluster_client_url": signed, "cluster_peers": [authority, signed]}), encoding="utf-8")
    rows = settings(server=launcher.start(args=["--config", str(path)]))
    assert rows["hardcharger.cluster_advertise_url"]["value"] == "https://***@peer.example:31438"
    assert rows["hardcharger.cluster_client_url"]["value"] == "https://peer.example:31438?token=***"
    peers = json.loads(rows["hardcharger.cluster_peers"]["value"])
    assert peers == [rows["hardcharger.cluster_advertise_url"]["value"], rows["hardcharger.cluster_client_url"]["value"]]
    assert password not in json.dumps(rows) and token not in json.dumps(rows)


def test_distribution_timeout_resets_to_startup_default(launcher):
    server = launcher.start(args=["--cluster-distribution-admission-timeout", "37"])
    admin = server.admin()
    sql = "SELECT value FROM hardcharger_settings() WHERE name='hardcharger.distribution_admission_timeout'"
    assert admin.scalar(sql=sql) == "37"
    admin.execute(sql="SET GLOBAL hardcharger.distribution_admission_timeout=0")
    assert admin.scalar(sql=sql) == "0"
    admin.execute(sql="RESET GLOBAL hardcharger.distribution_admission_timeout")
    assert admin.scalar(sql=sql) == "37"
    for invalid in ("-1", "2147483648"):
        refused = launcher.start(args=[f"--cluster-distribution-admission-timeout={invalid}"], expect_up=False)
        assert refused.process.wait(timeout=20) != 0
        assert "cluster_distribution_admission_timeout must be between" in refused.log()


def test_exchange_bloom_limit_uses_server_global_and_session_defaults(launcher):
    server = launcher.start(args=["--cluster-exchange-bloom-max-bytes", "16777216"])
    admin = server.admin()
    sql = "SELECT value FROM hardcharger_settings() WHERE name='hardcharger.exchange_bloom_max_bytes'"
    assert int(admin.scalar(sql=sql)) == 16777216
    admin.execute(sql="SET GLOBAL hardcharger.exchange_bloom_max_bytes=67108864")
    admin.execute(sql="SET hardcharger.exchange_bloom_max_bytes=8192")
    assert int(admin.scalar(sql=sql)) == 8192
    for value in (8191, 67108865):
        assert "between" in admin.error(sql=f"SET hardcharger.exchange_bloom_max_bytes={value}")["detail"]
    admin.execute(sql="RESET hardcharger.exchange_bloom_max_bytes")
    assert int(admin.scalar(sql=sql)) == 67108864
    admin.execute(sql="RESET GLOBAL hardcharger.exchange_bloom_max_bytes")
    assert int(admin.scalar(sql=sql)) == 16777216


def test_a_server_reads_the_tests_variables_only_as_a_test_build():
    """The variables that change what a server does for a test (a fault on one node, a placement
    costed as larger data's) are compiled into a test build only (-DHARDCHARGER_TEST_HOOKS=ON). A
    server has every one of them or none: the build that ships has no name that starts like
    theirs, so none can be set on it."""
    import cluster_harness as h

    names = {name.decode() for name in re.findall(rb"HARDCHARGER_(?:TEST|PLACEMENT)_[A-Z0-9_]+", BINARY.read_bytes())}
    assert names in (set(), set(h.TEST_HOOK_VARIABLES)), sorted(names)

