"""Spill configuration entry points, runtime validation, isolation and cleanup."""

import os
import pytest


def configured(session):
    return session.scalar(sql="SELECT value FROM hardcharger_settings() WHERE name = 'hardcharger.cluster_spill_directory'")


@pytest.mark.parametrize("source", ["yaml", "env", "cli"])
def test_spill_configuration_precedence_metadata_and_cleanup(launcher, tmp_path, source):
    roots = {name: tmp_path / name for name in ("yaml", "env", "cli")}
    config = tmp_path / "config.yaml"
    config.write_text(data=f"cluster_spill_directory: {roots['yaml']}\n", encoding="utf-8")
    env = {} if source == "yaml" else {"HARDCHARGER_CLUSTER_SPILL_DIRECTORY": str(roots["env"])}
    args = ["--config", str(config)] + (["--cluster-spill-directory", str(roots["cli"])] if source == "cli" else [])
    server = launcher.start(args=args, env=env)
    admin = server.admin()
    parent = roots[source]
    assert configured(session=admin) == str(parent)
    row = admin.rows(sql="SELECT scope, settable, cli_flag, env_var FROM hardcharger_settings() WHERE name = 'hardcharger.cluster_spill_directory'")[0]
    assert row == {"scope": "GLOBAL", "settable": True, "cli_flag": "--cluster-spill-directory",
                   "env_var": "HARDCHARGER_CLUSTER_SPILL_DIRECTORY"}
    children = list(parent.glob(pattern="hardcharger-spill-*"))
    assert len(children) == 1
    if os.name != "nt":
        assert children[0].stat().st_mode & 0o777 == 0o700
    sentinel = parent / "operator-file"
    sentinel.write_text(data="keep me", encoding="utf-8")
    assert admin.error(sql=f"SELECT * FROM glob('{children[0]}/*')")["code"] == "permission_denied"
    server.stop()
    assert not children[0].exists()
    assert sentinel.read_text(encoding="utf-8") == "keep me"


def test_runtime_spill_change_validation_and_reset(launcher, tmp_path):
    original, changed = tmp_path / "original", tmp_path / "changed"
    server = launcher.start(env={"HARDCHARGER_CLUSTER_SPILL_DIRECTORY": str(original)})
    admin = server.admin()
    admin.execute(sql=f"SET hardcharger.cluster_spill_directory = '{changed}'")
    assert configured(session=admin) == str(changed)
    blocked = tmp_path / "file-not-directory"
    blocked.write_text(data="operator data", encoding="utf-8")
    assert admin.error(sql=f"SET GLOBAL hardcharger.cluster_spill_directory = '{blocked}'")
    assert configured(session=admin) == str(changed)
    assert admin.error(sql=f"SET SESSION hardcharger.cluster_spill_directory = '{original}'")
    admin.execute(sql="RESET GLOBAL hardcharger.cluster_spill_directory")
    assert configured(session=admin) == str(original)
    admin.execute(sql="SET GLOBAL hardcharger.cluster_spill_directory = ''")
    assert configured(session=admin) == ""
    for root in (original, changed):
        for child in root.iterdir():
            assert admin.error(sql=f"SELECT * FROM glob('{child}/*')")["code"] == "permission_denied"
    server.stop()
    assert not list(original.iterdir()) and not list(changed.iterdir())
    assert blocked.read_text(encoding="utf-8") == "operator data"


def test_spill_set_requires_unrestricted_admin(launcher, tmp_path):
    server = launcher.start()
    for user in (server.as_role(role="readonly"), server.as_role(role="admin", catalog_access=[{"catalog": "*", "access": "read"}])):
        assert user.error(sql=f"SET GLOBAL hardcharger.cluster_spill_directory = '{tmp_path}'")["code"] == "permission_denied"
    assert configured(session=server.admin()) == ""


def test_invalid_startup_spill_parent_fails(launcher, tmp_path):
    path = tmp_path / "not-a-directory"
    path.write_text(data="keep", encoding="utf-8")
    server = launcher.start(args=["--cluster-spill-directory", str(path)], expect_up=False)
    assert server.process.wait(timeout=20) != 0
    assert path.read_text(encoding="utf-8") == "keep"
