"""Measure coordinator CPU during stable fragment progress and cancellation.

From server/tests, select a test-hook server and run

    .venv/bin/python -m pytest -q -s bench_fragment_progress.py

All workers stop at a stage boundary, before DuckDB runs any fragment SQL.
The coordinator still receives Chargewire progress reports on every link.
No client reads the statement document during the measurement window.
"""

import json
import shutil
import time

import duckdb
import pytest

import cluster_harness as h
from test_cluster import eventually
from test_cluster_plan_resilience import STAGE_FILE, close_all, plan_cluster, watchers, worker_reached
from test_introspection import cpu_used


def parquet_files(*, tmp_path, count):
    template = tmp_path / "seed.parquet"
    with duckdb.connect() as db:
        db.execute(query=f"COPY (SELECT range AS i FROM range(4096)) TO {h.sql_literal(value=template)} (FORMAT PARQUET)")
    files = tmp_path / "parts"
    files.mkdir()
    for n in range(count):
        shutil.copyfile(src=template, dst=files / f"part-{n:06d}-{'x' * 128}.parquet")
    return files / "*.parquet"


@pytest.mark.test_hooks
@pytest.mark.native_speed
@pytest.mark.serial
def test_held_progress(launcher, tmp_path):
    h.assert_test_hooks()
    files = parquet_files(tmp_path=tmp_path, count=1200)
    control = tmp_path / "hold-stage"
    nodes = plan_cluster(launcher=launcher, count=12, env={STAGE_FILE: str(object=control), **h.PLAN_AS_LARGE})
    client = nodes[0].running.admin()
    monitors = watchers(nodes=nodes)
    pid = nodes[0].running.process.pid
    try:
        client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1")
        held = [f"{node.node_name}:s0:hold" for node in nodes]
        control.write_text(data="\n".join(held))
        sql = f"SELECT sum(length(md5(i::VARCHAR))) AS n FROM read_parquet({h.sql_literal(value=files)})"
        statement = client.submit(sql=sql, headers={"Prefer": "respond-async"}).json()["statement_id"]
        assert eventually(check=lambda: all(worker_reached(node=node, stage="s0") for node in nodes), timeout=30)

        def progress():
            doc = client.status(statement_id=statement)
            assert doc["state"] == "running"
            return doc["distribution"]

        def states(distribution):
            return {part["node"]: part["state"] for part in distribution["fragments"]}

        running = {node.node_name: "running" for node in nodes}
        assert eventually(check=lambda: states(distribution=progress()) == running)
        distribution = progress()
        fragments = distribution["fragments"]
        size = len(json.dumps(obj=distribution).encode(encoding="utf-8"))
        assert size > 1_000_000 and distribution["internal_sql"]
        assert all(len(part["parameters"]) > 100 for part in fragments)
        cpu = cpu_used(pid=pid, seconds=3)
        assert states(distribution=progress()) == running
        # Releasing a single worker must publish its transition even though
        # the remaining workers keep reporting identical status.
        update = tmp_path / "release-one"
        update.write_text(data="\n".join(held[1:]))
        update.replace(target=control)
        running[nodes[0].node_name] = "succeeded"
        assert eventually(check=lambda: states(distribution=progress()) == running)
        changed = progress()
        assert all(left["parameters"] == right["parameters"] and left["sql"] == right["sql"]
                   for left, right in zip(fragments, changed["fragments"], strict=True))
        assert changed["internal_sql"] == distribution["internal_sql"]
        started = time.monotonic()
        response = client.http.post(url=f"{client.url}/statements/{statement}/cancel", headers=client.headers())
        assert response.status_code == 202
        terminal = client.wait_done(statement_id=statement)
        cancel_s = time.monotonic() - started
        assert terminal["state"] == "cancelled"
        reservations = "SELECT running_fragments FROM hardcharger_cluster_members() WHERE this_node"
        assert eventually(check=lambda: all(monitor.scalar(sql=reservations) == 0 for monitor in monitors))
        after = cpu_used(pid=pid, seconds=1)
        print(f"PROGRESS bytes={size} cpu_3s={cpu:.3f} cancel_s={cancel_s:.3f} after_1s={after:.3f}", flush=True)
    finally:
        control.unlink(missing_ok=True)
        close_all(sessions=[client, *monitors])
