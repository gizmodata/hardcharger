"""Compare concurrent distributed TPC-H and TPC-DS statements to a single-node reference."""

from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import os
import threading
import time

import pytest

import cluster_harness as h
from conftest import TIMEOUT_SCALE
from test_cluster_tpcds import assert_same_result, ordered_query, run_query


pytestmark = [pytest.mark.serial, pytest.mark.test_hooks, pytest.mark.native_speed]

# The six SF1 TPC-DS statements with the most distributed fragments in the planner sweep.
TPCDS_QUERIES = (88, 83, 58, 60, 56, 33)
LOST_MESSAGES = {"a lost node's session here was ended", "distributed statement lost a node: planned again without it"}
MEMBERS = "SELECT node_name FROM hardcharger_cluster_members() WHERE alive"


def open_session(stack, node):
    client = node.running.client()
    stack.callback(client.close)
    session = client.new_session()
    stack.callback(session.close)
    return session


def run_suite(launcher, suite, data, numbers, clients, record_property):
    h.assert_test_hooks()
    cluster = h.start_cluster(launcher=launcher, count=3, threads=2, memory="2GiB", env_for=lambda name: h.PLAN_AS_LARGE)
    with ExitStack() as stack:
        stack.callback(cluster.stop)
        h.attach_data(cluster=cluster, data=data, source="parquet")
        watchers = [open_session(stack=stack, node=node) for node in cluster.nodes]
        expected_names = {"node-a", "node-b", "node-c"}
        if os.environ.get("HARDCHARGER_TEST_FOUR_CPUS"):
            for node in cluster.nodes:
                ready = next(r for r in node.running.log_records() if r.get("message") == "Hardcharger is ready")
                print(f"{ready['cluster_node']}: "
                      f"detected_cpus={ready['detected_cpus']} cluster_port_engine_threads={ready['cluster_port_engine_threads']}",
                      flush=True)
                assert int(ready["detected_cpus"]) == 4
                assert int(ready["cluster_port_engine_threads"]) == 128

        reference = watchers[0]
        reference.execute(sql="SET hardcharger.distribution = 'off'")
        answers = {}
        for number in numbers:
            sql = ordered_query(session=reference, sql=data["queries"][number])
            expected, _ = run_query(session=reference, sql=sql)
            answers[number] = (sql, expected)

        sessions = [open_session(stack=stack, node=cluster.coordinator) for _ in range(clients)]
        for session in sessions:
            session.execute(sql="SET hardcharger.race_delay_ms=-1; SET hardcharger.ndv_background=false; "
                                "SET hardcharger.distribution='force'")
        start = threading.Barrier(parties=clients)
        done = threading.Event()

        def run_client(index):
            session = sessions[index]
            start.wait(timeout=30 * TIMEOUT_SCALE)
            for offset in range(len(numbers)):
                number = numbers[(index + offset) % len(numbers)]
                sql, expected = answers[number]
                try:
                    actual, document = run_query(session=session, sql=sql)
                    parts = (document.get("distribution") or {}).get("fragments", [])
                    nodes = {part["node"] for part in parts if part.get("state") == "succeeded"}
                    assert len(nodes) >= 2, (index, number, document["statement_id"], nodes)
                    assert_same_result(expected=expected, actual=actual)
                except Exception as error:
                    error.add_note(f"{suite} Q{number}, client {index + 1}/{clients}, statement {offset + 1}/{len(numbers)}")
                    raise

        def monitor():
            samples = 0
            while True:
                for watcher in watchers:
                    assert {r["node_name"] for r in watcher.rows(sql=MEMBERS)} == expected_names
                    samples += 1
                if done.wait(timeout=0.25):
                    return samples

        failures = []
        started = time.monotonic()
        with ThreadPoolExecutor(max_workers=clients + 1) as pool:
            health = pool.submit(monitor)
            try:
                futures = [pool.submit(run_client, index=index) for index in range(clients)]
                for future in futures:
                    try:
                        future.result()
                    except Exception as error:
                        failures.append(error)
            finally:
                done.set()
            try:
                assert health.result() >= len(watchers)
            except Exception as error:
                error.add_note(f"{suite} membership monitor")
                failures.append(error)
        if failures:
            raise ExceptionGroup(f"{suite} distributed concurrency failures", failures)
        elapsed = time.monotonic() - started
        record_property(name="concurrent_seconds", value=round(number=elapsed, ndigits=2))
        assert elapsed < 300 * TIMEOUT_SCALE, (clients, numbers, elapsed)
        for node in cluster.nodes:
            assert not [r for r in node.running.log_records() if r.get("message") in LOST_MESSAGES]


def test_ten_clients_run_every_tpch_query_across_the_nodes(launcher, record_property):
    run_suite(launcher=launcher, suite="TPC-H", data=h.tpch_data(scale=1, files=32), numbers=tuple(range(1, 23)),
              clients=10, record_property=record_property)


def test_eight_clients_run_the_heaviest_tpcds_queries_across_the_nodes(launcher, record_property):
    run_suite(launcher=launcher, suite="TPC-DS", data=h.tpcds_data(scale=1, files=8), numbers=TPCDS_QUERIES,
              clients=8, record_property=record_property)
