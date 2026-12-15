"""DuckDB instance options at server startup, including the local cluster."""

import json
import secrets
import subprocess
from pathlib import Path

import pytest

from conftest import BINARY, clean_environment
from test_cluster import eventually
from test_local_cluster import alive, engines


def test_setting_precedence_and_effective_values(launcher, tmp_path):
    config = tmp_path / "server.yaml"
    config.write_text(data="""duckdb:
  threads: 1
  preserve_insertion_order: true
  temp_directory: scratch=space
  max_memory: 512MiB
""", encoding="utf-8")
    running = launcher.start(args=["--config", str(object=config), "--duckdb", "worker_threads=3",
                                   "--duckdb=default_order=DESC", "--duckdb", "threads=4"],
                             env={"HARDCHARGER_DUCKDB_THREADS": "2",
                                  "HARDCHARGER_DUCKDB_PRESERVE_INSERTION_ORDER": "false"})
    session = running.admin()
    expected = {"threads": "4", "preserve_insertion_order": "false", "temp_directory": "scratch=space",
                "memory_limit": "512.0 MiB", "default_order": "DESC"}
    rows = session.rows(sql="SELECT name, value, scope, settable, env_var, cli_flag FROM hardcharger_settings() "
                            "WHERE name LIKE 'hardcharger.duckdb.%'")
    assert {r["name"].split(sep=".")[-1]: r["value"] for r in rows} == expected
    for row in rows:
        name = row["name"].split(sep=".")[-1]
        assert row["scope"] == "STARTUP" and not row["settable"]
        assert row["env_var"] == "HARDCHARGER_DUCKDB_" + name.upper() and row["cli_flag"] == "--duckdb"
        assert session.scalar(sql=f"SELECT current_setting('{name}')::VARCHAR") == expected[name]
    assert "duckdb.threads" in running.log()
    viewer = running.as_role(role="readonly")
    assert not viewer.rows(sql="SELECT name FROM hardcharger_settings() WHERE name LIKE 'hardcharger.duckdb.%'")


def test_desktop_list_and_init_sql(launcher, tmp_path):
    config = tmp_path / "server.yaml"
    config.write_text(data=json.dumps(obj={"duckdb": ["threads=2", "preserve_insertion_order=false"]}), encoding="utf-8")
    server = launcher.start(args=["--config", str(object=config), "--init-sql-commands", "SET GLOBAL threads=3"])
    assert server.admin().scalar(sql="SELECT value FROM hardcharger_settings() WHERE name='hardcharger.duckdb.threads'") == "3"
    schema = json.loads(s=subprocess.run(args=[str(object=BINARY), "--print-options-json"], check=True,
                                         capture_output=True, text=True, timeout=30).stdout)
    option = next(o for o in schema["options"] if o["name"] == "duckdb")
    assert option["repeatable"] and option["type"] == "list" and option["yaml_mapping"]
    assert option["env_prefix"] == "HARDCHARGER_DUCKDB_"
    assert {"threads", "worker_threads", "memory_limit"} <= set(option["setting_names"])
    assert not {"user", "password", "profile_output", "allow_unsigned_extensions"}.intersection(option["setting_names"])
    assert not {"http_proxy", "http_proxy_username", "http_proxy_password"}.intersection(option["setting_names"])


def refused(*, args, message, env=None):
    result = subprocess.run(args=[str(object=BINARY), *args], capture_output=True, text=True, timeout=15,
                            env={**clean_environment(), **(env or {})})
    if "private-canary" in result.stderr + result.stdout:
        pytest.fail(reason="Startup diagnostic exposed a rejected setting value", pytrace=False)
    assert result.returncode == 2
    assert result.stderr.splitlines()[0] == "hardcharger-server: " + message


@pytest.mark.parametrize(argnames="setting", argvalues=["http_proxy", "http_proxy_username", "http_proxy_password"])
def test_proxy_settings_never_reach_public_startup_values(setting, tmp_path):
    message = f"duckdb.{setting} is managed by Hardcharger and cannot be configured here"
    value = "http://test:private-canary@localhost" if setting == "http_proxy" else "private-canary"
    refused(args=["--duckdb", f"{setting}={value}"], message=message)
    refused(args=[], env={"HARDCHARGER_DUCKDB_" + setting.upper(): value}, message=message)
    config = tmp_path / "server.yaml"
    # The YAML mapping and Desktop's list both pass through the same policy.
    for settings in ({setting.upper(): value}, [f"{setting}={value}"]):
        config.write_text(data=json.dumps(obj={"duckdb": settings}), encoding="utf-8")
        refused(args=["--config", str(object=config)], message=message)


@pytest.mark.parametrize(argnames="setting", argvalues="""
    hardcharger_require_extension_repository_opt_in hardcharger_delay_query_progress
    active_grammar_extensions allow_parser_override_extension current_dialect dialect_compatibility_mode
    enable_external_access allowed_directories allowed_paths disabled_filesystems allowed_configs lock_configuration
    home_directory file_search_path allow_community_extensions allow_extension_repositories
    allow_extensions_metadata_mismatch allow_extensions_metadata_query custom_extension_repository
    autoinstall_extension_repository autoinstall_known_extensions autoload_known_extensions extension_directory
    extension_directories extension_repository_directory allow_persistent_secrets
    secret_directory default_secret_storage username password redact_http_logs log_query_path logging_sink
    logging_storage enable_logging enable_progress_bar enable_progress_bar_print
    enable_legacy_parser custom_profiling_settings enable_http_logging http_logging_output
""".split())
def test_server_managed_setting_refused(setting):
    refused(args=["--duckdb", setting.upper() + "=private-canary"],
            message=f"duckdb.{setting} is managed by Hardcharger and cannot be configured here")


@pytest.mark.parametrize(argnames="setting,option", argvalues=[
    ("access_mode", "read_only"), ("storage_compatibility_version", "storage_version"),
    ("max_expression_depth", "max_sql_nesting"), ("allow_unsigned_extensions", "allow_unsigned_extensions"),
    ("schema", "default_schema"), ("search_path", "default_schema"), ("enable_profiling", "capture_query_profile"),
    ("allow_unredacted_secrets", "block_unredacted_secrets"),
    ("profiling_mode", "capture_query_profile"), ("profiling_output", "capture_query_profile"),
])
def test_use_server_option(setting, option):
    refused(args=["--duckdb", setting + "=private-canary"],
            message=f"duckdb.{setting} is managed by Hardcharger. Use {option} instead")


def test_aliases_and_invalid_values_are_refused_without_echoing_values(tmp_path):
    config = tmp_path / "server.yaml"
    config.write_text(data="duckdb:\n  Profile_Output: private-canary\n", encoding="utf-8")
    refused(args=["--config", str(object=config)],
            message="duckdb.profiling_output is managed by Hardcharger. Use capture_query_profile instead")
    refused(args=[], env={"HARDCHARGER_DUCKDB_USER": "private-canary"},
            message="duckdb.username is managed by Hardcharger and cannot be configured here")
    refused(args=["--duckdb", "force_mbedtls_unsafe=private-canary"],
            message="duckdb.debug_force_mbedtls_unsafe is managed by Hardcharger and cannot be configured here")
    refused(args=["--memory-limit", "1GB"], env={"HARDCHARGER_DUCKDB_MAX_MEMORY": "private-canary"},
            message="set memory_limit or duckdb.memory_limit, not both")
    refused(args=[], env={"HARDCHARGER_DUCKDB_THRAEDS": "private-canary"}, message="unknown DuckDB setting 'thraeds'")
    refused(args=["--duckdb", "private-canary"], message="--duckdb needs setting=value")
    for name in ("threads", "memory_limit", "preserve_insertion_order", "default_order"):
        refused(args=["--duckdb", name + "=private-canary"], message="invalid value for duckdb." + name)
    refused(args=["--duckdb", "worker_threads=0"], message="invalid value for duckdb.threads")
    config.write_text(data="duckdb:\n  threads: [private-canary]\n", encoding="utf-8")
    refused(args=["--config", str(object=config)], message="duckdb.threads needs a scalar value")
    config.write_text(data="duckdb:\n  threads: 2\n  worker_threads: private-canary\n", encoding="utf-8")
    refused(args=["--config", str(object=config)], message="duplicate setting for duckdb.threads")


def test_thread_count_does_not_obscure_unrelated_startup_errors(tmp_path):
    database = tmp_path / "invalid-12345.duckdb"
    database.write_bytes(data=b"not a DuckDB file")
    env = {**clean_environment(), "HARDCHARGER_ADMIN_PASSWORD": secrets.token_hex(nbytes=24)}
    result = subprocess.run(args=[str(object=BINARY), "--duckdb", "threads=1", "--database", str(object=database)],
                            capture_output=True, text=True, timeout=30, env=env, cwd=tmp_path)
    assert result.returncode == 1
    if database.name not in result.stderr:
        pytest.fail(reason="The startup failure did not identify the invalid database file", pytrace=False)


def test_local_cluster_splits_machine_settings_before_open(launcher, tmp_path):
    running = launcher.start(args=["--local-cluster", "2", "--local-cluster-directory", str(object=tmp_path / "local"),
                                   "--duckdb", "threads=6", "--duckdb", "max_memory=2GiB",
                                   "--duckdb", "preserve_insertion_order=false"],
                             env={"HARDCHARGER_DUCKDB_WORKER_THREADS": "8",
                                  "HARDCHARGER_DUCKDB_PRESERVE_INSERTION_ORDER": "true"})
    session = running.admin()
    assert eventually(check=lambda: len(alive(session=session)) == 2, timeout=30)
    sizes = engines(session=session)
    assert len(sizes) == 2
    for threads, memory in sizes.values():
        assert threads == 3 and 0 < memory <= 1 << 30
    rows = session.rows(sql="SELECT node_name, preserve FROM hardcharger_cluster_query("
                            "'SELECT current_setting(''preserve_insertion_order'') AS preserve')")
    assert {r["node_name"]: r["preserve"] for r in rows} == {"node-1": False, "node-2": False}


@pytest.mark.parametrize(argnames="source", argvalues=["absolute", "relative", "empty", "default"])
def test_local_cluster_keeps_temp_directories_per_node(launcher, tmp_path, source):
    local = tmp_path / "local"
    base = tmp_path / "scratch space=1" / "nested"
    args = ["--local-cluster", "2", "--local-cluster-directory", str(object=local)]
    env = {}
    if source == "absolute":
        env["HARDCHARGER_DUCKDB_TEMP_DIRECTORY"] = "overridden"
        args.extend(["--duckdb", f"TEMP_DIRECTORY={base}"])
    elif source == "relative":
        env["HARDCHARGER_DUCKDB_TEMP_DIRECTORY"] = str(object=base.relative_to(tmp_path))
    elif source == "empty":
        args.extend(["--duckdb", "temp_directory="])

    session = launcher.start(args=args, env=env).admin()
    assert eventually(check=lambda: len(alive(session=session)) == 2, timeout=30)
    rows = session.rows(sql="SELECT node_name, spill_dir FROM hardcharger_cluster_query("
                            "'SELECT current_setting(''temp_directory'') AS spill_dir')")
    paths = {r["node_name"]: r["spill_dir"] for r in rows}
    assert set(paths) == {"node-1", "node-2"}
    if source == "empty":
        # An explicit empty path disables spilling in DuckDB.
        assert paths == {"node-1": "", "node-2": ""}
    elif source == "default":
        assert Path(paths["node-2"]) == local / "node-2" / "tmp"
        assert paths["node-1"] != paths["node-2"]
    else:
        for name, path in paths.items():
            assert Path(path).is_absolute()
            assert Path(path).resolve() == base.resolve() / name
        assert base.is_dir()
