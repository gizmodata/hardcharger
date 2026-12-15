"""A cluster node's memory while it exchanges rows: what a distributed statement keeps
between its parts (its staged rows) lives in the engine's buffer pool, under
the node's memory_limit, and is evicted to the engine's temporary directory like the
engine's own blocks. It is not memory beside the limit.

An 8-node SF1000 run lost its coordinator to the kernel's OOM killer with 100 GB of
memory_limit on 128 GiB hosts: the shares were Arrow buffers on the process heap under a
budget of their own (a quarter of the limit), which DuckDB's limit never saw.

The test joins two tables and ranks the groups of the join key, so the joined rows, a few
times the nodes' memory limit, are sent between the nodes by key, and checks on every node:

- the node divides its limit: DuckDB gets it less the part set aside for batches between
  nodes, and never accounts for more than that while the statement runs;
- the shares went through the buffer pool: DuckDB evicted them to its temporary storage
  (they cannot all fit), and they are gone from it when the statement is;
- the process: the most memory it ever took (the kernel's own peak counter, so no sample
  misses it) stays under idle + memory_limit + ALLOWANCE;
- the answer is the single node's.

What the allowance is for: the batches inside the streams between nodes, which no pool
covers yet. Each stream holds up to 32 MiB at its sender plus a few batches at each end,
whatever the data's size, and a node of this test serves and reads eight at a time (about
0.7 GiB with these rows); the rest is what DuckDB takes beyond its own limit and the
allocator's slack. Measured on macOS arm64 (120M rows, limit 1024 MiB), most over idle on
any node: 2566-2759 MiB before the fix, 1850-2050 MiB with it.

The size fits the smallest runner (3 CPUs, 7 GB, no swap: three nodes of 1024 MiB over 120M
rows peaked at about 1.5 GB each and thrashed it past the statement's timeout), and a laptop
runs the same: 512 MiB a node, and rows enough that each node evicts over three times its
engine's limit (72M rows: about 3.4 times, under 1 GB at the peak on each node).

Serial: other tests' servers would be measured with these.
"""

import ctypes
import os
import sys
import threading
import time
import uuid

import pytest

from conftest import BINARY, TIMEOUT_SCALE, free_port
from test_cluster import alive_names, eventually, start_node
from test_cluster_exchange_keys import exchanged
from test_cluster_tpcds import run_query
from chargewire_client import read_table

MIB = 1024 * 1024
# A statement here spills several times the memory limit: its time is the runner's disk, not
# what the test proves (memory). Windows CI's runner took over 180 s for one (Linux: ~60 s), as
# the one-node reference answer did on macOS (one_node_answer): the same bound for both.
SPILLING_STATEMENT_SECONDS = 600
MEMORY_LIMIT_MB = int(os.environ.get("HARDCHARGER_TEST_MEMORY_LIMIT_MB", "512"))
ALLOWANCE_MB = int(os.environ.get("HARDCHARGER_TEST_MEMORY_ALLOWANCE_MB", "1280"))
FACT_ROWS = int(os.environ.get("HARDCHARGER_TEST_MEMORY_FACT_ROWS", "72000000"))
DIM_ROWS = FACT_ROWS // 4
NODES = 3


class _RusageInfoV4(ctypes.Structure):
    """<libproc.h> rusage_info_v4 (macOS): the fields up to the lifetime peak footprint."""
    _fields_ = [("ri_uuid", ctypes.c_uint8 * 16)] + [(name, ctypes.c_uint64) for name in (
        "ri_user_time", "ri_system_time", "ri_pkg_idle_wkups", "ri_interrupt_wkups", "ri_pageins", "ri_wired_size",
        "ri_resident_size", "ri_phys_footprint", "ri_proc_start_abstime", "ri_proc_exit_abstime",
        "ri_child_user_time", "ri_child_system_time", "ri_child_pkg_idle_wkups", "ri_child_interrupt_wkups",
        "ri_child_pageins", "ri_child_elapsed_abstime", "ri_diskio_bytesread", "ri_diskio_byteswritten",
        "ri_cpu_time_qos_default", "ri_cpu_time_qos_maintenance", "ri_cpu_time_qos_background",
        "ri_cpu_time_qos_utility", "ri_cpu_time_qos_legacy", "ri_cpu_time_qos_user_initiated",
        "ri_cpu_time_qos_user_interactive", "ri_billed_system_time", "ri_serviced_system_time",
        "ri_logical_writes", "ri_lifetime_max_phys_footprint", "ri_instructions", "ri_cycles",
        "ri_billed_energy", "ri_serviced_energy", "ri_interval_max_phys_footprint", "ri_runnable_time")]


def instrumented() -> bool:
    """A sanitizer build (ASan, TSan): its memory is the sanitizer's, several times the
    server's own, and it runs this workload many times slower."""
    if TIMEOUT_SCALE > 1:
        return True
    with open(file=BINARY, mode="rb") as binary:
        image = binary.read()
    return b"__asan_init" in image or b"__tsan_init" in image


def process_memory_bytes(*, pid: int) -> dict:
    """Current and lifetime counters. macOS can still count pages the allocator
    returned in resident size, so keep physical footprint separate from RSS."""
    if sys.platform == "darwin":
        info = _RusageInfoV4()
        libproc = ctypes.CDLL(name="/usr/lib/libproc.dylib", use_errno=True)
        if libproc.proc_pid_rusage(pid, 4, ctypes.byref(info)) != 0:
            raise OSError(ctypes.get_errno(), f"proc_pid_rusage({pid})")
        return {"footprint_bytes": info.ri_phys_footprint, "peak_footprint_bytes": info.ri_lifetime_max_phys_footprint}
    if sys.platform == "linux":
        with open(file=f"/proc/{pid}/status", mode="r", encoding="utf-8") as status:
            fields = dict(line.split(sep=":", maxsplit=1) for line in status)
        names = {"RssAnon": "rss_anon_bytes", "RssFile": "rss_file_bytes"}
        return {"peak_rss_bytes": int(fields["VmHWM"].split()[0]) * 1024,
                **{label: int(fields[name].split()[0]) * 1024 for name, label in names.items() if name in fields}}
    return {}


def peak_memory_bytes(pid: int) -> int:
    counters = process_memory_bytes(pid=pid)
    return counters.get("peak_rss_bytes", counters.get("peak_footprint_bytes", 0))


class EngineMemoryWatch:
    """Sample the buffer manager's total charge while the statement runs. This includes
    pending reservations while blocks are evicted. The staged rows have their own EXTENSION
    tag in duckdb_memory(), whose tag counters are read at different times."""

    QUERY = ("SELECT (SELECT value::BIGINT FROM hardcharger_metrics() "
             "WHERE name = 'hardcharger_duckdb_memory_usage_bytes') AS held, "
             "coalesce(sum(memory_usage_bytes) FILTER (tag = 'EXTENSION'), 0)::BIGINT AS rows_held, "
             "coalesce(sum(temporary_storage_bytes) FILTER (tag = 'EXTENSION'), 0)::BIGINT AS rows_evicted "
             "FROM duckdb_memory()")

    def __init__(self, node):
        self.session = node.running.admin()
        self.most = {"held": 0, "rows_held": 0, "rows_evicted": 0}
        self.samples = 0
        self.failure = None
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._run, daemon=True)

    def read(self) -> dict:
        return self.session.rows(sql=self.QUERY)[0]

    def _run(self) -> None:
        try:
            while not self._stop.is_set():
                now = self.read()
                for name in self.most:
                    self.most[name] = max(self.most[name], int(now[name]))
                self.samples += 1
                self._stop.wait(timeout=0.1)
        except Exception as error:  # pylint: disable=broad-except
            self.failure = error

    def start(self) -> None:
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        self._thread.join(timeout=30)


def make_tables(launcher, directory) -> None:
    """fact(k, v, pad) and dim(k, pad) as Parquet, six files each, written by a server of
    their own (so no node starts the test with the generator's memory)."""
    writer = launcher.start(args=["--memory-limit", "4GB"])
    client = writer.admin()
    for name, rows, columns in (
            ("fact", FACT_ROWS, f"(i * 7919) % {DIM_ROWS} AS k, i AS v, lpad((i % 9973)::VARCHAR, 24, 'f') AS pad"),
            ("dim", DIM_ROWS, "i AS k, lpad((i % 7919)::VARCHAR, 40, 'd') AS pad")):
        (directory / name).mkdir(parents=True)
        client.execute(sql=f"COPY (SELECT {columns}, i % 6 AS __file FROM range({rows}) AS r(i)) "
                           f"TO '{directory / name}' (FORMAT parquet, PARTITION_BY __file, OVERWRITE_OR_IGNORE)")
    writer.stop()


def one_node_answer(client, sql: str) -> list[dict]:
    """The reference answer on one node (distribution off), under the same memory limit: it spills, and on a
    slow runner takes longer than a streamed request waits (macOS CI: over 120 s, where the distributed run
    took 82 s). Asked without waiting on the request, bounded by the statement's own run."""
    timeout = SPILLING_STATEMENT_SECONDS * TIMEOUT_SCALE
    response = client.submit(sql=sql, headers={"Prefer": "respond-async"})
    assert response.status_code in (200, 201, 202), response.text
    statement_id = response.json()["statement_id"]
    document = client.wait_done(statement_id=statement_id, timeout=timeout)
    assert document["state"] == "succeeded", document
    result = client.result(statement_id=statement_id)
    assert result.status_code == 200, result.text[:1000]
    return read_table(content=result.content).to_pylist()


@pytest.mark.serial
def test_exchanged_rows_live_under_the_memory_limit(launcher, tmp_path, record_property):
    if instrumented():
        pytest.skip(reason="a sanitizer build's memory is not the server's (the unit tests cover the pool there)")
    data = tmp_path / "data"
    make_tables(launcher=launcher, directory=data)
    ports = [free_port() for _ in range(NODES)]
    cluster_id = str(uuid.uuid4())
    nodes = [start_node(launcher=launcher, cluster_id=cluster_id, node_name=f"n{i}", cluster_port=port,
                        peers=[f"http://127.0.0.1:{p}" for p in ports if p != port],
                        args=["--memory-limit", f"{MEMORY_LIMIT_MB}MiB", "--enable-metrics", "--metrics-port", "0",
                              "--init-sql-commands", "SET threads=2"])
             for i, port in enumerate(ports)]
    assert eventually(check=lambda: all(len(alive_names(node=node)) == NODES for node in nodes))
    pids = [node.running.process.pid for node in nodes]
    client = nodes[0].running.admin()

    # The limit is the node's: the engine has it less the part of the batches between nodes.
    engine_limit = []
    for node in nodes:
        divided = next(r for r in node.running.log_records() if r.get("message") == "cluster stages")
        assert "engine_memory_limit_bytes" in divided, f"the node did not divide its memory limit: {divided}"
        assert int(divided["node_memory_limit_bytes"]) == MEMORY_LIMIT_MB * MIB, divided
        assert int(divided["stream_memory_bytes"]) > 0, divided
        assert int(divided["engine_memory_limit_bytes"]) + int(divided["stream_memory_bytes"]) == MEMORY_LIMIT_MB * MIB
        engine_limit.append(int(divided["engine_memory_limit_bytes"]))

    def source(name: str) -> str:
        return f"read_parquet('{data / name}/**/*.parquet', hive_partitioning = false)"

    # Q18-shaped: the groups are ranked, so every joined row travels to the node of its key,
    # whole, with the text of both sides, and that node finishes the key's group.
    sql = (f"SELECT d.k, count(*) AS n, sum(f.v) AS s, sum(length(f.pad)) AS fp, "
           f"sum(length(d.pad)) AS dp, min(f.pad) AS first_pad, max(d.pad) AS last_pad "
           f"FROM {source('fact')} AS f JOIN {source('dim')} AS d ON f.k = d.k GROUP BY d.k ORDER BY n DESC, d.k LIMIT 1000")
    # No distinct-count sketches: the node that plans keeps them in the same pool under the
    # same tag as the rows, and they stay (a cache) when the statement's rows are gone.
    client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.exchange_bloom=false; "
                       "SET hardcharger.race_delay_ms=-1; SET hardcharger.ndv_estimates=false; "
                       "SET hardcharger.ndv_background=false")

    watches = [EngineMemoryWatch(node=node) for node in nodes]
    idle = {pid: peak_memory_bytes(pid=pid) for pid in pids}
    began = time.monotonic()
    for watch in watches:
        watch.start()
    try:
        statement_began = time.monotonic()
        table, document = run_query(session=client, sql=sql, timeout_seconds=SPILLING_STATEMENT_SECONDS)
        record_property("timing: distributed statement (s, bound %d)" % SPILLING_STATEMENT_SECONDS,
                        round(time.monotonic() - statement_began, 1))
        answer = table.to_pylist()
    finally:
        for watch in watches:
            watch.stop()
    took = time.monotonic() - began
    peak = {pid: peak_memory_bytes(pid=pid) for pid in pids}

    report = {f"n{i}": {"idle_mib": idle[pid] // MIB, "peak_mib": peak[pid] // MIB,
                        "over_idle_mib": (peak[pid] - idle[pid]) // MIB,
                        "engine_limit_mib": engine_limit[i] // MIB,
                        "engine_held_mib": watches[i].most["held"] // MIB,
                        "rows_in_pool_mib": watches[i].most["rows_held"] // MIB,
                        "rows_evicted_mib": watches[i].most["rows_evicted"] // MIB,
                        "samples": watches[i].samples}
              for i, pid in enumerate(pids)}
    line = (f"memory_limit {MEMORY_LIMIT_MB} MiB, allowance {ALLOWANCE_MB} MiB, fact rows {FACT_ROWS}, "
            f"{took:.1f} s: {report}")
    print(line, flush=True)
    if os.environ.get("HARDCHARGER_TEST_MEMORY_REPORT"):
        with open(file=os.environ["HARDCHARGER_TEST_MEMORY_REPORT"], mode="a", encoding="utf-8") as out:
            out.write(line + "\n")

    # Every node took part, and what the rows used is let go: nothing of them stays in the
    # nodes' registries or in the engine's memory or temporary storage.
    assert {f["node"] for f in document["distribution"]["fragments"]} == {f"n{i}" for i in range(NODES)}, document
    assert eventually(check=lambda: all(
        node.running.admin().scalar(sql="SELECT count(*) FROM hardcharger_cluster_stages()") == 0 for node in nodes))
    assert eventually(check=lambda: all(
        int(watch.read()["rows_held"]) == 0 and int(watch.read()["rows_evicted"]) == 0 for watch in watches)), \
        [watch.session.rows(sql="SELECT tag, memory_usage_bytes, temporary_storage_bytes FROM duckdb_memory() "
                                "WHERE memory_usage_bytes > 0 OR temporary_storage_bytes > 0") for watch in watches]

    client.execute(sql="SET hardcharger.distribution='off'")
    reference_began = time.monotonic()
    expected = one_node_answer(client=client, sql=sql)
    record_property("timing: one-node reference statement (s, bound %d)" % SPILLING_STATEMENT_SECONDS,
                    round(time.monotonic() - reference_began, 1))
    assert [(r["k"], r["n"]) for r in expected] == [(k, FACT_ROWS // DIM_ROWS) for k in range(1000)], expected[:2]
    assert answer == expected

    for i, pid in enumerate(pids):
        watch = watches[i]
        assert watch.failure is None and watch.samples >= 10, (watch.failure, watch.samples, took)
        # With the rows between the nodes, the engine still accounts for no more than its own limit.
        assert watch.most["held"] <= engine_limit[i] * 1.05, (
            f"n{i}'s engine held more than its limit: {report}")
        assert peak[pid] - idle[pid] <= (MEMORY_LIMIT_MB + ALLOWANCE_MB) * MIB, (
            f"n{i} took {(peak[pid] - idle[pid]) // MIB} MiB over idle: more than its memory_limit "
            f"({MEMORY_LIMIT_MB} MiB) + {ALLOWANCE_MB} MiB: {report}")
    # The joined rows were sent between the nodes, several times the limit: they went through
    # the engine's buffer pool, and DuckDB evicted them.
    assert exchanged(document), document["distribution"]["stages"]
    for i, watch in enumerate(watches):
        assert watch.most["rows_held"] > 0 and watch.most["rows_evicted"] > 0, (
            f"n{i}'s exchanged rows did not go through the engine's buffer pool: {report}")


@pytest.mark.serial
def test_gathered_rows_live_under_the_asking_nodes_memory_limit(launcher, tmp_path, record_property):
    """TPC-DS Q67's shape: the join's rows, several times the limit, go to the asking node
    (grouping sets are finished there), which groups them by ROLLUP and ranks the groups. The
    asking node takes no more than a single node running it would: its memory_limit plus
    the allowance."""
    if instrumented():
        pytest.skip(reason="a sanitizer build's memory is not the server's (the unit tests cover the pool there)")
    data = tmp_path / "data"
    make_tables(launcher=launcher, directory=data)
    ports = [free_port() for _ in range(NODES)]
    cluster_id = str(uuid.uuid4())
    nodes = [start_node(launcher=launcher, cluster_id=cluster_id, node_name=f"n{i}", cluster_port=port,
                        peers=[f"http://127.0.0.1:{p}" for p in ports if p != port],
                        args=["--memory-limit", f"{MEMORY_LIMIT_MB}MiB", "--enable-metrics", "--metrics-port", "0",
                              "--init-sql-commands", "SET threads=2"])
             for i, port in enumerate(ports)]
    assert eventually(check=lambda: all(len(alive_names(node=node)) == NODES for node in nodes))
    asking = nodes[0]
    pid = asking.running.process.pid
    client = asking.running.admin()

    def source(name: str) -> str:
        return f"read_parquet('{data / name}/**/*.parquet', hive_partitioning = false)"

    sql = (f"WITH r AS (SELECT d.k % 1000 AS g1, f.k AS g2, sum(f.v) AS s, max(f.pad) AS a, max(d.pad) AS b "
           f"FROM {source('fact')} AS f JOIN {source('dim')} AS d ON f.k = d.k GROUP BY ROLLUP (d.k % 1000, f.k)) "
           f"SELECT * FROM (SELECT *, rank() OVER (PARTITION BY g1 ORDER BY s DESC, g2) AS rk FROM r) "
           f"WHERE rk <= 3 ORDER BY g1 NULLS FIRST, rk, g2 NULLS FIRST")
    client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.exchange_bloom=false; "
                       "SET hardcharger.race_delay_ms=-1; SET hardcharger.ndv_estimates=false; "
                       "SET hardcharger.ndv_background=false")
    watch = EngineMemoryWatch(node=asking)
    idle = peak_memory_bytes(pid=pid)
    began = time.monotonic()
    watch.start()
    try:
        statement_began = time.monotonic()
        table, document = run_query(session=client, sql=sql, timeout_seconds=SPILLING_STATEMENT_SECONDS)
        record_property("timing: distributed statement (s, bound %d)" % SPILLING_STATEMENT_SECONDS,
                        round(time.monotonic() - statement_began, 1))
        answer = table.to_pylist()
    finally:
        watch.stop()
    took = time.monotonic() - began
    peak = peak_memory_bytes(pid=pid)
    line = (f"gather: memory_limit {MEMORY_LIMIT_MB} MiB, allowance {ALLOWANCE_MB} MiB, fact rows {FACT_ROWS}, "
            f"{took:.1f} s: asking node idle {idle // MIB} MiB, peak {peak // MIB} MiB, over idle "
            f"{(peak - idle) // MIB} MiB, engine held {watch.most['held'] // MIB} MiB, samples {watch.samples}")
    print(line, flush=True)
    if os.environ.get("HARDCHARGER_TEST_MEMORY_REPORT"):
        with open(file=os.environ["HARDCHARGER_TEST_MEMORY_REPORT"], mode="a", encoding="utf-8") as out:
            out.write(line + "\n")
    assert len({f["node"] for f in document["distribution"]["fragments"]}) == NODES, document
    # The rows came to the asking node: a stage of the plan gathers them there.
    assert any(stage.get("kind") == "gather" for stage in document["distribution"]["stages"]), document["distribution"]
    client.execute(sql="SET hardcharger.distribution='off'")
    assert answer == one_node_answer(client=client, sql=sql)
    assert watch.failure is None and watch.samples >= 10, (watch.failure, watch.samples, took)
    assert peak - idle <= (MEMORY_LIMIT_MB + ALLOWANCE_MB) * MIB, line
