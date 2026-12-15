"""Port of GizmoSQL 1.x tests/integration/test_statement_queue.cpp (8 cases).

The statement queue: max_concurrent_statements
(--max-concurrent-statements) statements run at once, the rest wait their turn; admins
skip it unless they SET SESSION hardcharger.bypass_queue = false. A queued statement can
be killed (KILL SESSION) or time out (Chargewire-Statement-Timeout, 1.x: a gRPC deadline),
and then never runs once a slot frees.

A queued statement is in instrumentation while it waits (status 'queued'), with its
enqueue_time; QueuedExecutionRecordsEnqueueTime also checks the queue-wait metric, and
KilledWhileQueuedRecordsCancelled also that the victim fails with session_ended.
"""

import threading
import time

import httpx
import pytest

from chargewire_client import read_table
from conftest import TIMEOUT_SCALE, free_port


@pytest.fixture(scope="module")
def server(module_launcher):
    return module_launcher.start(args=["--max-concurrent-statements", "2", "--enable-metrics", "--metrics-port", "0",
                                       "--enable-instrumentation"])


def queued_session(server):
    session = server.admin()
    session.execute(sql="SET SESSION hardcharger.bypass_queue = false")
    return session


class Holders:
    """`count` statements that hold the queue's slots until release(), however slow the
    build: a hold of fixed length can end before a slow (sanitizer) build has set up the
    rest of the test (TSan CI: the first holder's 1.5 s ran out before the second had a
    slot, and both were never seen active at once)."""

    def __init__(self, server, count: int):
        self.held = []
        for _ in range(count):
            session = queued_session(server=server)
            doc = session.submit(sql="SELECT sleep_ms(600000)", headers={"Prefer": "respond-async"}).json()
            self.held.append((session, doc["statement_id"]))

    def release(self) -> None:
        for session, statement_id in self.held:
            response = session.http.post(url=f"{session.url}/statements/{statement_id}/cancel", headers=session.headers())
            assert response.status_code in (200, 202), response.text
        for session, statement_id in self.held:
            assert session.wait_done(statement_id=statement_id, timeout=60 * TIMEOUT_SCALE)["state"] == "cancelled"


def wait_until(predicate, timeout: float = 10 * TIMEOUT_SCALE) -> bool:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return True
        time.sleep(0.02)
    return False


def depth(server, state: str) -> float:
    return server.admin().scalar(sql="SELECT value FROM hardcharger_metrics() WHERE name = 'hardcharger_queue_depth' "
                                     "AND labels['state'] = ?", parameters=[state])


def active(server) -> float:
    return depth(server=server, state="active")


def test_admin_can_toggle_bypass_queue(server):
    session = server.admin()
    for value in ("true", "false", "1"):
        session.execute(sql=f"SET SESSION hardcharger.bypass_queue = {value}")


def test_bypass_queue_rejects_invalid_value(server):
    assert "bypass_queue" in server.admin().error(sql="SET SESSION hardcharger.bypass_queue = 'maybe'")["detail"]


def test_non_admins_cannot_lift_their_own_queueing(server):
    user = server.as_role(role="user", subject="queued-user")
    problem = user.error(sql="SET SESSION hardcharger.bypass_queue = true")
    assert problem["code"] == "permission_denied" and "Only admin users" in problem["detail"], problem


def test_queries_execute_through_the_queue(server):
    session = queued_session(server=server)
    assert session.scalar(sql="SELECT 42") == 42
    assert session.query(sql="SELECT * FROM range(10)").num_rows == 10


def test_settings_table_is_composable(server):
    table = server.admin().query(sql="SELECT name, value, settable FROM hardcharger_settings() WHERE name LIKE 'hardcharger.max%'")
    # (Nine settings begin with max: max_sql_nesting and max_joined_tables joined them in 2.14.0.)
    assert table.num_rows == 9 and table.num_columns == 3, table.to_pylist()


def test_queue_serializes_concurrent_statements(server):
    # The holders keep their slots until released, however slow the build (a hold of fixed
    # length counted from the holders' start, not from the probe's, could end first).
    holders = Holders(server=server, count=2)
    assert wait_until(lambda: active(server) == 2, timeout=30 * TIMEOUT_SCALE)
    probe = queued_session(server=server)
    outcome = {}
    worker = threading.Thread(target=lambda: outcome.setdefault("value", probe.scalar(sql="SELECT 1")))
    worker.start()
    assert wait_until(lambda: depth(server=server, state="queued") == 1), "the probe should have queued for a slot"
    time.sleep(0.8)
    assert worker.is_alive() and depth(server=server, state="queued") == 1, "the probe ran without a slot"
    holders.release()
    worker.join(timeout=30 * TIMEOUT_SCALE)
    assert outcome == {"value": 1}


@pytest.mark.serial
@pytest.mark.native_speed
def test_queued_parquet_aggregates_share_a_memory_limit(launcher):
    """ClickBench Q33 (#74), with a tie breaker so every session has an exact answer."""
    port = free_port()
    server = launcher.start(args=["--max-concurrent-statements", "2", "--memory-limit", "256MiB",
                                  "--enable-metrics", "--metrics-port", str(object=port),
                                  "--metrics-bind-address", "127.0.0.1"])
    admin = server.admin()
    admin.execute(sql="SET threads = 8")
    # A million groups, each with two rows a million positions apart in different files.
    for part in range(10):
        admin.execute(sql=f"""COPY (
            SELECT i % 1000000 AS WatchID, (i % 20000)::INTEGER - 10000 AS ClientIP,
                   (i % 5 = 0)::SMALLINT AS IsRefresh, (800 + i % 1200)::SMALLINT AS ResolutionWidth
            FROM range({part * 200000}, {(part + 1) * 200000}) AS t(i)
        ) TO 'hits_{part}.parquet' (FORMAT PARQUET)""")
    sql = """SELECT WatchID, ClientIP, count(*) AS c, sum(IsRefresh) AS refreshes, avg(ResolutionWidth) AS width
             FROM read_parquet('hits_*.parquet')
             GROUP BY WatchID, ClientIP ORDER BY c DESC, WatchID LIMIT 10"""
    sessions = [queued_session(server=server) for _ in range(10)]

    def queue_depth(state: str) -> int:
        # A new admin session or a SQL probe needs an engine thread. The holders
        # and admission waiters can occupy every one on a small runner.
        response = httpx.get(url=f"http://127.0.0.1:{port}/metrics", timeout=10 * TIMEOUT_SCALE)
        response.raise_for_status()
        prefix = f'hardcharger_queue_depth{{state="{state}"}} '
        for line in response.text.splitlines():
            if line.startswith(prefix):
                return int(line.removeprefix(prefix))
        pytest.fail(reason=f"Missing queue depth for {state}")

    def all_waiting() -> bool:
        # Chargewire marks a statement running when it gets an engine thread,
        # before it waits for a Hardcharger slot. Count both queues.
        states = [s.status(statement_id=sid)["state"] for s, sid in zip(sessions, statements, strict=True)]
        assert set(states) <= {"queued", "running"}, states
        return states.count("queued") + queue_depth(state="queued") == len(sessions)

    # Occupy both slots until the entire burst is waiting, independent of query speed.
    holders = Holders(server=server, count=2)
    try:
        assert wait_until(predicate=lambda: queue_depth(state="active") == 2)
        statements = [s.submit(sql=sql, headers={"Prefer": "respond-async"}).json()["statement_id"] for s in sessions]
        assert wait_until(predicate=all_waiting)
    finally:
        holders.release()

    # For the first ten groups the two widths are 800+i and 1200+i (1000000 % 1200 = 400).
    expected = [{"WatchID": i, "ClientIP": i - 10000, "c": 2, "refreshes": 2 if i % 5 == 0 else 0,
                 "width": 1000 + i} for i in range(10)]
    for session, statement in zip(sessions, statements, strict=True):
        doc = session.wait_done(statement_id=statement)
        assert doc["state"] == "succeeded", doc
        assert read_table(content=session.result(statement_id=statement).content).to_pylist() == expected


def recorded(server, sql: str, timeout: float = 10):
    """The first row of `sql` (an admin's read of instrumentation), once there is one."""
    admin = server.admin()
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        rows = admin.rows(sql=sql)
        if rows:
            return rows[0]
        time.sleep(0.1)
    raise AssertionError(f"nothing recorded: {sql}")


def test_queued_execution_records_enqueue_time(server):
    metric = "SELECT value FROM hardcharger_metrics() WHERE name = 'hardcharger_queue_wait_seconds_sum'"
    before = server.admin().scalar(sql=metric)
    holders = Holders(server=server, count=2)
    assert wait_until(lambda: active(server) == 2, timeout=30 * TIMEOUT_SCALE)
    probe = queued_session(server=server)
    outcome = {}
    worker = threading.Thread(target=lambda: outcome.setdefault("value", probe.scalar(sql="SELECT 4242 AS qprobe")))
    worker.start()
    # While it waits, a monitor sees it queued. (Spelled in two parts, so the
    # monitor's own statement doesn't match.)
    waiting = recorded(server=server, sql="SELECT status FROM _hardcharger_instr.execution_details "
                                          "WHERE sql_text LIKE '%qpr' || 'obe%' AND status = 'queued'",
                       timeout=30 * TIMEOUT_SCALE)
    assert waiting == {"status": "queued"}
    time.sleep(0.6)  # it has waited at least this long when the slots free
    holders.release()
    worker.join(timeout=30 * TIMEOUT_SCALE)
    assert outcome == {"value": 4242}
    row = recorded(server=server, sql="SELECT queue_wait_ms, status FROM _hardcharger_instr.execution_details "
                                      "WHERE sql_text LIKE '%qpr' || 'obe%' AND status = 'success' "
                                      "AND queue_wait_ms IS NOT NULL")
    assert row["queue_wait_ms"] >= 500, row
    assert server.admin().scalar(sql=metric) - before >= 0.5


def test_killed_while_queued_records_cancelled(server):
    # The slots stay held until after the kill, however slow the build (under TSan the
    # setup alone outlasted a fixed 3 s hold, and the victim then simply ran).
    holders = Holders(server=server, count=2)
    assert wait_until(lambda: active(server) == 2, timeout=30 * TIMEOUT_SCALE)
    victim = queued_session(server=server)
    victim_id = server.admin().scalar(sql="SELECT session_id FROM hardcharger_sessions() WHERE NOT is_current "
                                          "ORDER BY start_time DESC LIMIT 1")
    outcome = {}
    worker = threading.Thread(target=lambda: outcome.setdefault("problem", victim.error(sql="SELECT 'never' AS v")))
    worker.start()
    assert wait_until(lambda: depth(server=server, state="queued") == 1), "the victim never queued"
    started = time.monotonic()
    server.admin().execute(sql=f"KILL SESSION '{victim_id}'")
    worker.join(timeout=10)
    assert time.monotonic() - started < 2.5, "the killed queued statement should end at once"
    # KILL cancels what the session runs first (cancel_reason killed, Chargewire §6.2); its
    # next request gets session_ended.
    assert outcome["problem"]["code"] == "statement_cancelled", outcome
    assert outcome["problem"]["detail"] == "the statement was cancelled (killed)", outcome
    assert victim.error(sql="SELECT 1")["code"] == "session_ended"
    holders.release()
    # Instrumentation records the statement as queued first and its end later, on its own
    # writer: wait for the end, not the first row.
    row = recorded(server=server, sql="SELECT status, error_message, cancel_reason FROM "
                                      "_hardcharger_instr.execution_details WHERE sql_text LIKE '%''nev' || 'er'' AS v%' "
                                      "AND status <> 'queued'",
                   timeout=30 * TIMEOUT_SCALE)
    assert row == {"status": "cancelled", "error_message": "cancelled while queued", "cancel_reason": "killed"}, row


def test_expired_queued_write_never_executes_after_slot_release(server):
    writer = queued_session(server=server)
    writer.execute(sql="CREATE OR REPLACE TABLE queue_expired (n INTEGER)")
    holders = Holders(server=server, count=2)
    assert wait_until(lambda: active(server) == 2, timeout=30 * TIMEOUT_SCALE)
    response = writer.submit(sql="INSERT INTO queue_expired VALUES (1)", headers={"Chargewire-Statement-Timeout": "500"})
    if response.status_code == 409:
        # Timed out while the submit waited (Chargewire §6.1): the answer is the statement's error.
        problem = response.json()
        assert problem["code"] == "statement_timeout" and problem["cancel_reason"] == "timeout", problem
        doc = writer.wait_done(statement_id=response.headers["chargewire-statement-id"])
    else:
        doc = response.json()
        if doc.get("state") not in ("failed", "cancelled", "succeeded"):
            doc = writer.wait_done(statement_id=doc["statement_id"])
    assert doc["state"] == "cancelled" and doc["cancel_reason"] == "timeout", doc
    holders.release()
    time.sleep(0.5 * TIMEOUT_SCALE)  # time for the write to run, if it were going to
    assert writer.scalar(sql="SELECT count(*) FROM queue_expired") == 0, "the expired write ran after all"
