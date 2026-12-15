"""Opt-in paired RSS and DuckDB memory samples for repeated scans. See bench/cluster-progress.md."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import tempfile
import time

import pytest

import cluster_harness as h
from conftest import Launcher
from test_cluster_memory import (FACT_ROWS, MEMORY_LIMIT_MB, MIB, NODES, SPILLING_STATEMENT_SECONDS,
                                 instrumented, process_memory_bytes)
from test_cluster_tpcds import run_query


def sample(*, monitor, pid):
    # Use the engine's own total. Tag counters are read separately and need
    # not sum to the total when the pool reuses memory under another tag.
    usage = monitor.rows(sql="""
        SELECT * FROM (
            SELECT max(value) FILTER (WHERE name='process_resident_memory_bytes')::BIGINT AS rss_bytes,
                   max(value) FILTER (WHERE name='hardcharger_duckdb_memory_usage_bytes')::BIGINT AS engine_bytes,
                   max(value) FILTER (WHERE name='hardcharger_duckdb_memory_limit_bytes')::BIGINT AS engine_limit_bytes
            FROM hardcharger_metrics()
        ) CROSS JOIN (
            SELECT sum(memory_usage_bytes) FILTER (WHERE tag='EXTERNAL_FILE_CACHE')::BIGINT AS cache_bytes,
                   sum(memory_usage_bytes) FILTER (WHERE tag='EXTENSION')::BIGINT AS extension_bytes
            FROM duckdb_memory()
        )
    """)[0]
    counters = {k: int(usage[k]) for k in ("rss_bytes", "engine_bytes", "engine_limit_bytes", "cache_bytes", "extension_bytes")}
    if counters["rss_bytes"] <= 0 or counters["engine_bytes"] < 0:
        raise ValueError("unavailable memory counters")
    return {**counters, **process_memory_bytes(pid=pid),
            "rss_minus_engine_bytes": counters["rss_bytes"] - counters["engine_bytes"]}


def generate(*, launcher, data, rows):
    # Three independent, poorly compressible columns. Generate and check the
    # files outside both clusters so neither starts with a primed DuckDB cache.
    writer = launcher.start(args=["--memory-limit", "1GiB", "--init-sql-commands", "SET threads=2"])
    client = writer.admin()
    try:
        client.execute(sql=f"COPY (SELECT hash(i) AS a, hash(i+{rows}) AS b, hash(i+{2 * rows}) AS c, "
                           f"i % 6 AS part FROM range({rows}) r(i)) TO {h.sql_literal(value=data)} "
                           "(FORMAT parquet, PARTITION_BY part)")
        files = h.sql_literal(value=data / "**" / "*.parquet")
        sql = (f"SELECT count(*) AS n, bit_xor(hash(a,b,c)) AS checksum "
               f"FROM read_parquet({files}, hive_partitioning=false)")
        expected = client.rows(sql=sql)
        if expected[0]["n"] != rows:
            raise ValueError("incomplete reference scan")
        return sql, expected
    finally:
        client.close()
        writer.stop()


def profile(*, launcher, report, sql, expected, enabled, limit_mib, threads):
    cluster = h.start_cluster(launcher=launcher, count=NODES, threads=threads, memory=f"{limit_mib}MiB",
                              args=["--enable-metrics", "--metrics-port", "0"])
    monitors = [node.running.admin() for node in cluster.nodes]
    session = cluster.coordinator.running.admin()
    try:
        # By default DuckDB bypasses its external file cache on local reads.
        # Use the remote block size for this local stand-in.
        size = int(monitors[0].scalar(sql="SELECT current_setting('external_file_cache_remote_max_block_size')"))
        for monitor in monitors:
            monitor.execute(sql="SET hardcharger.distribution='off'; SET GLOBAL cache_local_files=true; "
                                f"SET GLOBAL external_file_cache_local_max_block_size={size}; "
                                f"SET GLOBAL enable_external_file_cache={enabled}")
        session.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1; "
                            "SET hardcharger.ndv_estimates=false; SET hardcharger.ndv_background=false")
        began = time.monotonic()

        def record(*, phase, iteration):
            for monitor, node in zip(monitors, cluster.nodes, strict=True):
                counters = sample(monitor=monitor, pid=node.running.process.pid)
                row = {"node": node.node_name, "cache_at_start": enabled, "phase": phase,
                       "iteration": iteration, "elapsed_ms": round(number=1000 * (time.monotonic() - began)),
                       "node_limit_bytes": limit_mib * MIB, "rows": expected[0]["n"], "threads": threads,
                       "cache_block_bytes": size, **counters}
                report.write(json.dumps(obj=row) + "\n")
            report.flush()

        record(phase="idle", iteration=0)
        with ThreadPoolExecutor(max_workers=1) as pool:
            for iteration in range(1, 4):
                future = pool.submit(run_query, session=session, sql=sql, timeout_seconds=SPILLING_STATEMENT_SECONDS)
                while not future.done():
                    record(phase="scan", iteration=iteration)
                    time.sleep(0.05)
                answer, document = future.result()
                if answer.to_pylist() != expected:
                    raise ValueError("distributed checksum mismatch")
                if {f["node"] for f in document["distribution"]["fragments"]} != {n.node_name for n in cluster.nodes}:
                    raise ValueError("incomplete distributed scan")
                record(phase="finished", iteration=iteration)
        time.sleep(2)
        record(phase="steady", iteration=iteration)
        for monitor in monitors:
            monitor.execute(sql="SET GLOBAL enable_external_file_cache=false")
        time.sleep(2)
        record(phase="cache_off", iteration=iteration)
    finally:
        for monitor in monitors:
            monitor.close()
        session.close()
        cluster.stop()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True, help="New JSONL file for per-node counters")
    parser.add_argument("--rows", type=int, default=FACT_ROWS)
    parser.add_argument("--limit-mib", type=int, default=MEMORY_LIMIT_MB)
    parser.add_argument("--threads", type=int, default=2)
    args = parser.parse_args()
    if min(args.rows, args.limit_mib, args.threads) < 1:
        parser.error(message="rows, limit and thread count must be positive")
    if instrumented():
        parser.error(message="use an unsanitized server for memory measurements")
    with args.out.open(mode="x", encoding="utf-8") as report, tempfile.TemporaryDirectory() as tmp:
        launcher = Launcher(tmp_path=Path(tmp))
        try:
            sql, expected = generate(launcher=launcher, data=Path(tmp) / "scan", rows=args.rows)
            for enabled in (True, False):
                profile(launcher=launcher, report=report, sql=sql, expected=expected,
                        enabled=enabled, limit_mib=args.limit_mib, threads=args.threads)
        finally:
            launcher.stop_all()


if __name__ == "__main__":
    try:
        main()
    except (Exception, pytest.fail.Exception) as failure:
        # A failed launch or statement may contain SQL, server logs or access details.
        raise SystemExit(f"Scan profile failed ({type(failure).__name__}). Check the arguments and server build.") from None
