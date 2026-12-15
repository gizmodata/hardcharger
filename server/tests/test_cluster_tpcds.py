"""TPC-DS SF1 correctness comparisons, not a certified TPC benchmark.

Run alone: .venv/bin/python -m pytest -q -s -n 0 test_cluster_tpcds.py
All 99 extension queries run with distribution off, then with default auto planning.
Unsupported queries must still return the right answer; fallback is reported separately
from actual distributed coverage.
HARDCHARGER_TEST_TPCDS_REPORT optionally selects the JSON summary's destination.
"""

import copy
import hashlib
import json
import math
import os
from pathlib import Path
import time
import uuid

import pytest

import cluster_harness as h
from chargewire_client import read_table
from conftest import TIMEOUT_SCALE, free_port
from test_cluster import MEMBER_PATH, ClusterPki, alive_names, eventually, member_token, start_node

pytestmark = pytest.mark.serial
# Established SF1 coverage. Correct answers through a new fallback must
# not hide a distributed planner regression (including the formerly failing queries).
DISTRIBUTED_QUERIES = {
    1, 2, 3, 6, 7, 8, 9, 13, 15, 16, 17, 19, 21, 23, 24, 25, 26, 27, 28, 29, 30, 31,
    32, 33, 34, 36, 39, 40, 41, 42, 43, 44, 45, 46, 48, 50, 52, 54, 55, 56, 58, 59,
    60, 61, 62, 64, 68, 71, 72, 78, 81, 83, 85, 87, 88, 90, 91, 92, 93, 94, 95, 96, 99,
}


class QueryFailure(RuntimeError):
    def __init__(self, *, document):
        self.document = document
        super().__init__(json.dumps(obj={key: document.get(key) for key in ("statement_id", "state", "error")},
                                    default=str))


def sql_literal(*, value):
    return "'" + str(value).replace("'", "''") + "'"


def ordered_query(*, session, sql):
    """Keep the query and its LIMIT; break top-level ORDER BY ties by all result columns.

    Without this, two valid plans can select different rows at a LIMIT boundary.
    Ordinals also handle duplicate output names. Existing sort directions/NULL ordering
    remain first, so only previously unspecified ordering changes.
    """
    columns = session.query(sql="DESCRIBE " + sql.rstrip().rstrip(";")).num_rows
    document = json.loads(session.scalar(sql="SELECT json_serialize_sql($sql)", parameters={"sql": sql}))
    assert document["error"] is False and len(document["statements"]) == 1, document
    node = document["statements"][0]["node"]
    template = json.loads(session.scalar(sql="SELECT json_serialize_sql('SELECT 1 ORDER BY 1')"))
    order = template["statements"][0]["node"]["modifiers"][0]
    modifier = next((m for m in node["modifiers"] if m["type"] == "ORDER_MODIFIER"), None)
    if modifier is None:
        modifier = {"type": "ORDER_MODIFIER", "orders": []}
        node["modifiers"].insert(0, modifier)
    for index in range(1, columns + 1):
        term = copy.deepcopy(x=order["orders"][0])
        term["expression"]["literal"]["text"] = str(index)
        modifier["orders"].append(term)
    return session.scalar(sql="SELECT json_deserialize_sql($tree::JSON)",
                          parameters={"tree": json.dumps(obj=document)})


def assert_same_result(*, expected, actual):
    """Exact columns/types/NULLs/decimals; tolerate only floating reduction roundoff."""
    assert actual.schema.names == expected.schema.names, (actual.schema, expected.schema)
    assert actual.schema.types == expected.schema.types, (actual.schema, expected.schema)
    assert actual.num_rows == expected.num_rows, f"row counts: actual={actual.num_rows}, expected={expected.num_rows}"
    for column, (left, right) in enumerate(zip(actual.columns, expected.columns, strict=True)):
        for row, (a, e) in enumerate(zip(left.to_pylist(), right.to_pylist(), strict=True)):
            if isinstance(a, float) and isinstance(e, float):
                equal = (math.isnan(a) and math.isnan(e)) or math.isclose(a=a, b=e, rel_tol=1e-9, abs_tol=1e-10)
            else:
                equal = a == e
            assert equal, f"row {row}, column {column} ({expected.schema.names[column]}): actual={a!r}, expected={e!r}"


def run_query(*, session, sql, timeout_seconds: float = 180):
    """Bounded execution with an inspectable document, and release stages after every query."""
    timeout = timeout_seconds * TIMEOUT_SCALE
    response = session.submit(sql=sql, headers={"Prefer": "respond-async",
                                               "Chargewire-Statement-Timeout": str(int(timeout * 1000))})
    assert response.status_code in (200, 201, 202), response.text
    document = response.json()
    statement_id = document["statement_id"]
    failed = False
    try:
        document = session.wait_done(statement_id=statement_id, timeout=timeout + 15)
        if document["state"] != "succeeded":
            raise QueryFailure(document=document)
        response = session.result(statement_id=statement_id)
        assert response.status_code == 200, response.text[:1000]
        return read_table(content=response.content), document
    except BaseException:
        failed = True
        raise
    finally:
        try:
            response = session.http.delete(url=f"{session.url}/statements/{statement_id}",
                                           headers=session.headers(), timeout=15 * TIMEOUT_SCALE)
            assert response.status_code in (204, 404), response.text
        except Exception:
            if not failed:
                raise  # Preserve an execution failure if cleanup also fails.


@pytest.fixture(scope="module")
def tpcds(module_launcher, tmp_path_factory):
    directory = tmp_path_factory.mktemp("tpcds")
    report_path = Path(os.environ.get("HARDCHARGER_TEST_TPCDS_REPORT", directory / "comparison.json"))
    report_path.parent.mkdir(parents=True, exist_ok=True)
    artifacts = report_path.parent / (report_path.stem + "-queries")
    artifacts.mkdir(exist_ok=True)
    report = {"suite": "TPC-DS", "scale_factor": 1, "nodes": 2, "files_per_table": 4,
              "threads_per_node": 2, "duckdb_memory_limit_per_node": "2GB",
              "cluster_stage_memory_bytes": 134217728,
              # Scale factor 1 is placed as a scale factor that many times larger would be (PLAN_AS_LARGE),
              # by a test build; the build that ships places it as it is.
              "placement_cost_scale": 1 if h.missing_test_hooks() else int(h.PLAN_AS_LARGE["HARDCHARGER_PLACEMENT_COST_SCALE"]),
              "ordering": "original ORDER BY followed by all output columns as tie-breakers",
              "float_relative_tolerance": 1e-9, "float_absolute_tolerance": 1e-10, "cases": {}}
    pki = ClusterPki(directory=directory)
    cluster_id = str(uuid.uuid4())
    port_a, port_b = free_port(), free_port()
    args = ["--init-sql-commands", "SET threads=2; SET memory_limit='2GB'", "--cluster-stage-memory-bytes", "134217728"]
    a = start_node(launcher=module_launcher, cluster_id=cluster_id, node_name="node-a", pki=pki,
                   cluster_port=port_a, peers=[f"https://127.0.0.1:{port_b}"], args=args, env=h.PLAN_AS_LARGE)
    b = start_node(launcher=module_launcher, cluster_id=cluster_id, node_name="node-b", pki=pki,
                   cluster_port=port_b, peers=[f"https://127.0.0.1:{port_a}"], args=args, env=h.PLAN_AS_LARGE)
    assert eventually(check=lambda: alive_names(a) == alive_names(b) == {"node-a", "node-b"}), a.members()
    session = a.running.admin()
    try:
        session.execute(sql="SET hardcharger.distribution = 'off'")
        session.execute(sql="INSTALL tpcds; LOAD tpcds; CALL dsdgen(sf=1)")
        tables = session.rows(sql="SELECT table_name FROM duckdb_tables() WHERE NOT internal ORDER BY table_name")
        assert len(tables) == 24, tables
        for row in tables:
            table = row["table_name"]
            location = sql_literal(value=(directory / table).as_posix())
            session.execute(sql=f'COPY (SELECT *, hash(rowid) % 4 AS __part FROM "{table}") '
                                f"TO {location} (FORMAT parquet, PARTITION_BY __part)")
            session.execute(sql=f'DROP TABLE "{table}"')
            files = sql_literal(value=(directory / table / "**/*.parquet").as_posix())
            session.execute(sql=f'CREATE VIEW "{table}" AS SELECT * FROM read_parquet({files}, hive_partitioning=false)')
        queries = {row["query_nr"]: row["query"] for row in session.rows(sql="SELECT * FROM tpcds_queries()")}
        assert set(queries) == set(range(1, 100)), sorted(queries)
        report["duckdb_version"] = session.scalar(sql="SELECT version()")
        # hashlib renamed this parameter in Python 3.15; positional works on 3.12+.
        report["queries_sha256"] = hashlib.sha256(json.dumps(obj=queries, sort_keys=True).encode()).hexdigest()
        print(f"TPC-DS SF1 ready; report: {report_path}", flush=True)
        yield {"session": session, "queries": queries, "expected": {}, "report": report,
               "report_path": report_path, "artifacts": artifacts, "node": a, "nodes": (a, b), "pki": pki,
               "cluster_id": cluster_id}
    finally:
        report_path.write_text(data=json.dumps(obj=report, indent=2, default=str) + "\n")
        print(f"TPC-DS comparison report: {report_path}", flush=True)
        session.close()
        session.client.close()


# Scale factor 1 is placed as a scale factor a thousand times larger would be, which only a test
# build does (h.PLAN_AS_LARGE): the queries expected to run across the nodes then (DISTRIBUTED_QUERIES)
# are marked test_hooks. The others run on any build, each answer compared with one node's.
@pytest.mark.parametrize("number", [pytest.param(number, id=f"q{number:02d}",
                                                 marks=[pytest.mark.test_hooks] if number in DISTRIBUTED_QUERIES else [])
                                    for number in range(1, 100)])
def test_tpcds_matches_single_node(tpcds, number):
    if number in DISTRIBUTED_QUERIES:
        h.assert_test_hooks()
    session = tpcds["session"]
    key = f"q{number:02d}"
    case = {"query": number, "status": "running"}
    tpcds["report"]["cases"][key] = case
    detail = {"original_sql": tpcds["queries"][number]}
    started = time.monotonic()
    before = None
    log_start = len(tpcds["node"].running.log_records())

    def save(*, phase):
        case["phase"] = phase
        case["seconds"] = round(number=time.monotonic() - started, ndigits=3)
        artifact = tpcds["artifacts"] / f"{key}.json"
        case["artifact"] = str(artifact)
        detail["case"] = case
        artifact.write_text(data=json.dumps(obj=detail, indent=2, default=str) + "\n")
        tpcds["report_path"].write_text(data=json.dumps(obj=tpcds["report"], indent=2, default=str) + "\n")

    save(phase="baseline")
    print(f"{key}: starting", flush=True)
    try:
        session.execute(sql="SET hardcharger.distribution = 'off'")
        if number not in tpcds["expected"]:
            sql = ordered_query(session=session, sql=detail["original_sql"])
            detail["sql"] = sql
            save(phase="baseline")
            expected, _ = run_query(session=session, sql=sql)
            tpcds["expected"][number] = (sql, expected)
        sql, expected = tpcds["expected"][number]
        detail["sql"] = sql
        case["expected_rows"] = expected.num_rows
        # The oracle is for the cluster's plans: no one-node race (test_cluster_scales.py). And
        # the plan waits for its sketches: EXPLAIN and the run below then plan from the same
        # ones. (Taken in the background, they can land between the two, and a plan is made
        # from the sketches there are: EXPLAIN says "being sketched in the background" until
        # they are in, and what it says would run is what would run at that moment.)
        session.execute(sql="SET hardcharger.distribution = 'auto'; SET hardcharger.race_delay_ms = -1; "
                            "SET hardcharger.ndv_background = false")
        save(phase="explain")
        plan = {row["item"]: row["value"] for row in session.rows(sql="EXPLAIN DISTRIBUTED " + sql)}
        detail["plan"] = plan
        for name in ("eligible", "would_distribute", "reason", "not_worth", "stages"):
            case[name] = plan.get(name)
        before = sum(record.get("message") == "distributed" for record in tpcds["node"].running.log_records())
        save(phase="distributed execution")
        actual, document = run_query(session=session, sql=sql)
        case["distributed"] = sum(record.get("message") == "distributed" for record in tpcds["node"].running.log_records()) > before
        detail["distribution"] = document.get("distribution")
        case["exchanged"] = "exchange" in [stage["kind"] for stage in (document.get("distribution") or {}).get("stages", [])]
        case["rows"] = actual.num_rows
        save(phase="comparison")
        assert case["distributed"] == (plan["would_distribute"] == "true"), plan
        if number in DISTRIBUTED_QUERIES:
            assert case["distributed"], f"Q{number} lost its established distributed coverage: {plan}"
        if number == 7:
            assert case["distributed"] and case["exchanged"], "This join must exercise an exchange"
        if number == 87:
            # The EXCEPT chain and DISTINCTs stay on the workers. Only a
            # partial count per node should reach the final gather.
            dist = detail["distribution"]
            gathers = {stage["stage"] for stage in dist["stages"] if stage["kind"] == "gather"}
            rows = [f["rows"] for f in dist["fragments"] if f["stage"] in gathers]
            assert case["exchanged"] and rows == [1] * len(tpcds["nodes"])
        assert_same_result(expected=expected, actual=actual)
        case["status"] = "passed"
    except Exception as error:
        case["status"] = "failed"
        case["error"] = str(error)
        if isinstance(error, QueryFailure):
            detail["statement"] = error.document
        raise
    finally:
        records = tpcds["node"].running.log_records()
        if before is not None:
            case["distributed"] = sum(record.get("message") == "distributed" for record in records) > before
        if case["status"] == "failed":
            detail["server_errors"] = [record for record in records[log_start:] if record.get("error")]
        save(phase="complete" if case["status"] == "passed" else case["phase"])
        print(f"{key}: {case['status']}, distributed={case.get('distributed')}, "
              f"reason={case.get('reason') or case.get('not_worth') or ''}; {case['artifact']}", flush=True)


@pytest.mark.test_hooks
def test_a_plan_with_more_stage_parts_than_a_node_takes_runs_on_one_node(tpcds):
    """Each stage part a statement holds on a node is a thread of that node's cluster port while it runs,
    mostly waiting on other parts' rows: a plan that would hold more than one statement may on a node
    (kMaxStagePartsPerNode, half the smallest cluster port) is not run across the nodes. Q88 holds 41 at
    most; two of it side by side hold more."""
    h.assert_test_hooks()
    session = tpcds["session"]
    q88 = tpcds["queries"][88].strip().rstrip(";")
    sql = f"SELECT * FROM ({q88}) AS first_half, ({q88}) AS second_half"
    session.execute(sql="SET hardcharger.distribution = 'auto'; SET hardcharger.race_delay_ms = -1; "
                        "SET hardcharger.ndv_background = false")
    plan = {row["item"]: row["value"] for row in session.rows(sql="EXPLAIN DISTRIBUTED " + sql)}
    assert plan["eligible"] == "false" and "stage parts at once on node" in (plan["reason"] or ""), plan
    assert plan["would_distribute"] == "false", plan
    # It answers, on one node, as it does with distribution off.
    actual, document = run_query(session=session, sql=sql)
    assert not (document.get("distribution") or {}).get("stages"), document.get("distribution")
    session.execute(sql="SET hardcharger.distribution = 'off'")
    expected, _ = run_query(session=session, sql=sql)
    assert_same_result(expected=expected, actual=actual)
    # Forced, it says why it can't.
    session.execute(sql="SET hardcharger.distribution = 'force'")
    try:
        problem = session.error(sql=sql)
        assert "stage parts at once on node" in problem["detail"], problem
    finally:
        session.execute(sql="SET hardcharger.distribution = 'auto'")


@pytest.mark.test_hooks
def test_a_plan_that_fits_only_without_replacement_slots_still_runs_across_the_nodes(tpcds):
    """The coordinator holds a slot per peer and gather for running a lost node's share itself. On
    many nodes those outnumber the plan's own parts: Q9 (16 gathers) held 8 x 16 = 128 on an
    8-node cluster and ran on one node. Such a plan runs across the nodes without them (a lost node
    then retries the statement). Here three Q9s on 2 nodes: 48 parts, 96 with the slots."""
    h.assert_test_hooks()
    session = tpcds["session"]
    q9 = tpcds["queries"][9].strip().rstrip(";")
    sql = f"SELECT * FROM ({q9}) AS one, ({q9}) AS two, ({q9}) AS three"
    session.execute(sql="SET hardcharger.distribution = 'auto'; SET hardcharger.race_delay_ms = -1; "
                        "SET hardcharger.ndv_background = false")
    try:
        plan = {row["item"]: row["value"] for row in session.rows(sql="EXPLAIN DISTRIBUTED " + sql)}
        assert plan["eligible"] == "true" and plan["would_distribute"] == "true", plan
        assert plan["local_replacements"] == "false", plan
        actual, document = run_query(session=session, sql=sql)
        assert (document.get("distribution") or {}).get("stages"), document.get("distribution")
        session.execute(sql="SET hardcharger.distribution = 'off'")
        expected, _ = run_query(session=session, sql=sql)
        assert_same_result(expected=expected, actual=actual)
        # One Q9 keeps its replacement slots: 32 parts with them.
        session.execute(sql="SET hardcharger.distribution = 'auto'")
        plan = {row["item"]: row["value"] for row in session.rows(sql="EXPLAIN DISTRIBUTED " + q9)}
        assert plan["would_distribute"] == "true" and plan["local_replacements"] == "true", plan
    finally:
        session.execute(sql="SET hardcharger.distribution = 'auto'")


@pytest.mark.test_hooks
def test_concurrent_statements_with_more_parts_than_a_port_has_threads_all_finish(tpcds):
    """Statements whose stage parts together outnumber a node's cluster-port threads: each is admitted
    whole or waits whole, so every one finishes (none holds threads the others' parts wait for), and
    the nodes keep answering each other's membership polls meanwhile, within a second."""
    h.assert_test_hooks()
    import concurrent.futures
    import httpx
    a, b = tpcds["nodes"]
    q88 = tpcds["queries"][88].strip().rstrip(";")
    ready = next(record for record in a.running.log_records() if record.get("message") == "Hardcharger is ready")
    threads = int(ready["cluster_port_engine_threads"])
    count = threads // 41 + 2  # Q88 holds 41 parts on a node: together, more than the port has
    sessions = [a.running.admin() for _ in range(count)]
    try:
        for session in sessions:
            session.execute(sql="SET hardcharger.distribution = 'auto'; SET hardcharger.race_delay_ms = -1; "
                                "SET hardcharger.ndv_background = false")
        started = time.monotonic()
        with concurrent.futures.ThreadPoolExecutor(max_workers=count) as pool:
            runs = [pool.submit(run_query, session=s, sql=q88 + f" -- {n}") for n, s in enumerate(iterable=sessions)]
            # Meanwhile each node answers a peer's poll (its member endpoint), as a node polls it.
            node = tpcds["pki"].node(cluster_id=tpcds["cluster_id"], node_name="node-b", file_name="poller")
            token = member_token(cluster_id=tpcds["cluster_id"], bound_to=node)
            slowest = 0.0
            polls = 0
            with httpx.Client(verify=tpcds["pki"].context(identity=node), timeout=30,
                              headers={"Authorization": f"Bearer {token}"}) as http:
                while not all(r.done() for r in runs):
                    for n in (a, b):
                        asked = time.monotonic()
                        response = http.get(url=f"{n.cluster_url}{MEMBER_PATH}")
                        polls += 1
                        slowest = max(slowest, time.monotonic() - asked)
                        assert response.status_code == 200, response.text
                    time.sleep(0.2)
            answers = [r.result(timeout=0) for r in runs]
        took = time.monotonic() - started
        print(f"{count} Q88s at once ({count * 41} parts on a node, {threads} threads): {took:.1f} s; slowest poll {slowest:.2f} s")
        assert all((document.get("distribution") or {}).get("stages") for _, document in answers), \
            "precondition: every Q88 ran across the nodes"
        first = answers[0][0]
        assert all(answer.equals(other=first) for answer, _ in answers)
        assert polls >= 2, "expected a membership response from each node during the run"
        assert slowest < TIMEOUT_SCALE, slowest
        lost = [r for n in (a, b) for r in n.running.log_records() if "a lost node's session here was ended" in r.get("message", "")]
        assert not lost, lost
    finally:
        for session in sessions:
            session.close()
            session.client.close()
