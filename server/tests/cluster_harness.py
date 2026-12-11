"""The local correctness harness for the distributed planner: generated data, a cluster of
three nodes, a one-node oracle and a tie-tolerant comparison.

Used by test_cluster_suites.py (TPC-H, TPC-DS, ClickBench) and test_cluster_writes_acid.py.

Data. Generated once per (suite, scale, files per table) into a cache directory
(HARDCHARGER_HARNESS_CACHE, default <tmp>/hardcharger-harness-cache) by a single server, which
is then stopped, so every node can attach the lake read-only:

- `lake`: a DuckLake whose catalog is a DuckDB file, its data files beside it. Each table is
  written by `files` INSERTs, so it has about that many files. lineitem/orders (and ClickBench's
  hits) are *clustered*: each INSERT takes one key range (ntile over the key), so file key
  ranges don't overlap. Other tables are split by hash(rowid).
- `parquet`: plain Parquet, `files` files per table, every table *shuffled* by hash(rowid),
  read through a view over read_parquet.

The oracle is one-node DuckDB inside the same server (hardcharger.distribution = 'off'), the
correctness oracle of the design (docs/design/plan-based-distributed-planner.md).
"""

from __future__ import annotations

import contextlib
import decimal
import datetime
import hashlib
import json
import math
import os
import pathlib
import tempfile
import threading
import time
import uuid
from collections import Counter

from chargewire_client import ChargewireError, read_table
from conftest import BINARY, TIMEOUT_SCALE, Launcher, free_port
from test_cluster import alive_names, eventually, start_node

REPO = pathlib.Path(__file__).resolve().parents[2]
CACHE = pathlib.Path(os.environ.get("HARDCHARGER_HARNESS_CACHE",
                                    pathlib.Path(tempfile.gettempdir()) / "hardcharger-harness-cache"))
CLICKBENCH = pathlib.Path(os.environ.get("HARDCHARGER_HARNESS_CLICKBENCH", REPO.parent / "ClickBench" / "duckdb"))
# For the nodes' environment: rows and bytes cost this many times over in their placements. A test of
# what moves between the nodes, on data too small for a stage to pay for itself, plans as data that
# many times bigger would (the unit tests of the placement scale their cost model the same way).
# Only a test build reads it (-DHARDCHARGER_TEST_HOOKS=ON), like the other HARDCHARGER_PLACEMENT_*
# and HARDCHARGER_TEST_* variables: the build that ships has none of them. A test whose assertions
# need one is marked test_hooks and calls assert_test_hooks(); a test that shares such a test's
# cluster and holds at its data's own size too runs on both builds.
PLAN_AS_LARGE = {"HARDCHARGER_PLACEMENT_COST_SCALE": "1000"}
# The variables a test build reads, by name: the build that ships has none of these names in it.
TEST_HOOK_VARIABLES = ["HARDCHARGER_PLACEMENT_COST_SCALE", "HARDCHARGER_PLACEMENT_FILTERED_MAX_BYTES",
                       "HARDCHARGER_PLACEMENT_OBJECT_STAGE_SECONDS", "HARDCHARGER_TEST_FAULT_WRITE_NODE",
                       "HARDCHARGER_TEST_RUNTIME_FILTERS_ALWAYS", "HARDCHARGER_TEST_SESSION_ENDER_DELAY_MS",
                       "HARDCHARGER_TEST_FAIL_START_ON_FILE", "HARDCHARGER_TEST_HOLD_NODE",
                       "HARDCHARGER_TEST_FINISH_WRITE_LATE", "HARDCHARGER_TEST_STAGE_FILE", "HARDCHARGER_TEST_REFUSE_WRITE"]


def missing_test_hooks() -> list[str]:
    """The test variables the server under test does not read: none for a test build, all of them
    for the build that ships."""
    binary = BINARY.read_bytes()
    return [name for name in TEST_HOOK_VARIABLES if name.encode() not in binary]


def assert_test_hooks() -> None:
    """Fails unless the server under test is a test build: a test marked test_hooks calls it first,
    so that on the build that ships it fails for that reason and not for a plan it did not get."""
    missing = missing_test_hooks()
    assert not missing, (f"{BINARY} has no test hooks ({', '.join(missing)}): use the hardcharger-server-test-hooks "
                         "target, or build it with -DHARDCHARGER_TEST_HOOKS=ON")
# Bump when the generated data changes, so an old cache is not reused.
GENERATOR_VERSION = 3

TPCH_TABLES = ["lineitem", "orders", "customer", "part", "partsupp", "supplier", "nation", "region"]
CLUSTERED_KEYS = {"lineitem": "l_orderkey, l_linenumber", "orders": "o_orderkey",
                  "hits": "CounterID, EventDate, UserID, EventTime, WatchID"}


def sql_literal(value) -> str:
    return "'" + str(value).replace("'", "''") + "'"


# ---------------------------------------------------------------- data

def _with_lock(directory: pathlib.Path, build) -> None:
    """Runs build(directory) once: under a file lock, unless a finished marker exists."""
    directory.parent.mkdir(parents=True, exist_ok=True)
    lock_path = directory.parent / (directory.name + ".lock")
    with lock_path.open("w") as lock:
        if os.name == "posix":  # one generator per data set across pytest-xdist workers
            import fcntl
            fcntl.flock(lock, fcntl.LOCK_EX)
        if (directory / "DONE").exists():
            return
        if directory.exists():
            import shutil
            shutil.rmtree(directory)
        directory.mkdir()
        build(directory)
        (directory / "DONE").write_text("ok\n")


def _write_table(session, *, source: str, table: str, directory: pathlib.Path, files: int, clustered_key: str | None):
    """Writes `source` (a table on the writer) as the lake table lake.main.<table> in `files`
    INSERTs and as `files` Parquet files under directory/parquet/<table>."""
    part = (f"ntile({files}) OVER (ORDER BY {clustered_key}) - 1" if clustered_key
            else f"hash(rowid) % {files}")
    session.execute(sql=f'CREATE OR REPLACE TEMP TABLE __src AS SELECT *, {part} AS __part FROM "{source}"')
    session.execute(sql=f'CREATE TABLE lake.main."{table}" AS SELECT * EXCLUDE (__part) FROM __src LIMIT 0')
    parts = [r["__part"] for r in session.rows(sql="SELECT DISTINCT __part FROM __src ORDER BY 1")]
    for p in parts:
        session.execute(sql=f'INSERT INTO lake.main."{table}" SELECT * EXCLUDE (__part) FROM __src WHERE __part = {p}')
    target = directory / "parquet" / table
    target.parent.mkdir(parents=True, exist_ok=True)
    # Parquet: always shuffled by hash, PARTITION_BY leaves the column out of the files.
    session.execute(sql=f'COPY (SELECT * EXCLUDE (__part), hash(rowid) % {files} AS __p FROM __src) '
                        f"TO {sql_literal(target.as_posix())} (FORMAT parquet, PARTITION_BY __p)")
    session.execute(sql="DROP TABLE __src")


def _open_writer(launcher: Launcher, directory: pathlib.Path):
    writer = launcher.start(args=["--init-sql-commands", "SET threads=4; SET memory_limit='4GB'"],
                            startup_seconds=60)
    session = writer.admin()
    session.execute(sql="SET hardcharger.distribution = 'off'")
    session.execute(sql="INSTALL ducklake; LOAD ducklake")
    session.execute(sql=f"ATTACH {sql_literal('ducklake:' + (directory / 'lake.ducklake').as_posix())} AS lake "
                        f"(DATA_PATH {sql_literal((directory / 'lake_files').as_posix() + '/')})")
    return writer, session


def tpch_data(*, scale: float, files: int) -> dict:
    directory = CACHE / f"tpch-sf{scale:g}-f{files}-v{GENERATOR_VERSION}"

    def build(target: pathlib.Path):
        launcher = Launcher(tmp_path=target)
        try:
            writer, s = _open_writer(launcher, target)
            s.execute(sql="INSTALL tpch; LOAD tpch")
            s.execute(sql=f"CALL dbgen(sf = {scale})")
            for table in TPCH_TABLES:
                _write_table(s, source=table, table=table, directory=target, files=files,
                             clustered_key=CLUSTERED_KEYS.get(table))
            queries = {r["query_nr"]: r["query"] for r in s.rows(sql="SELECT query_nr, query FROM tpch_queries()")}
            (target / "queries.json").write_text(json.dumps(queries))
            (target / "tables.json").write_text(json.dumps(TPCH_TABLES))
            s.execute(sql="DETACH lake")
        finally:
            launcher.stop_all()

    _with_lock(directory, build)
    return _describe(directory)


def tpcds_data(*, scale: float, files: int) -> dict:
    directory = CACHE / f"tpcds-sf{scale:g}-f{files}-v{GENERATOR_VERSION}"

    def build(target: pathlib.Path):
        launcher = Launcher(tmp_path=target)
        try:
            writer, s = _open_writer(launcher, target)
            s.execute(sql="INSTALL tpcds; LOAD tpcds")
            s.execute(sql=f"CALL dsdgen(sf = {scale})")
            tables = [r["table_name"] for r in s.rows(
                sql="SELECT table_name FROM duckdb_tables() WHERE database_name = 'memory' AND NOT internal ORDER BY 1")]
            assert len(tables) == 24, tables
            for table in tables:
                # The biggest fact tables clustered by their first key, the rest hashed.
                key = {"store_sales": "ss_sold_date_sk, ss_item_sk, ss_ticket_number",
                       "catalog_sales": "cs_sold_date_sk, cs_item_sk, cs_order_number"}.get(table)
                _write_table(s, source=table, table=table, directory=target, files=files, clustered_key=key)
            queries = {r["query_nr"]: r["query"] for r in s.rows(sql="SELECT query_nr, query FROM tpcds_queries()")}
            (target / "queries.json").write_text(json.dumps(queries))
            (target / "tables.json").write_text(json.dumps(tables))
            s.execute(sql="DETACH lake")
        finally:
            launcher.stop_all()

    _with_lock(directory, build)
    return _describe(directory)


def clickbench_columns() -> list[tuple[str, str]]:
    create = (CLICKBENCH / "create.sql").read_text()
    body = create[create.index("(") + 1:create.rindex(")")]
    columns = []
    for line in body.splitlines():
        line = line.strip().rstrip(",")
        if not line:
            continue
        name, rest = line.split(None, 1)
        columns.append((name, rest))
    return columns


def _hits_expression(name: str, declared: str) -> str:
    """A deterministic pseudo-random value for a hits column, shaped so the 43 queries' filters
    and HAVING thresholds select rows (CounterID 62, July 2013, google URLs, a few busy
    referer domains, ...)."""
    h = f"hash(i, {sql_literal(name)})"
    special = {
        "WatchID": "i * 7919 + 1",
        "CounterID": f"CASE WHEN {h} % 10 < 4 THEN 62 ELSE ({h} % 2000)::INTEGER END",
        "EventDate": f"DATE '2013-07-01' + ({h} % 31)::INTEGER",
        "EventTime": f"TIMESTAMP '2013-07-01' + to_seconds(({h} % (31 * 86400))::BIGINT)",
        "ClientEventTime": f"TIMESTAMP '2013-07-01' + to_seconds(({h} % (31 * 86400))::BIGINT)",
        "LocalEventTime": f"TIMESTAMP '2013-07-01' + to_seconds(({h} % (31 * 86400))::BIGINT)",
        "UserID": f"CASE WHEN i = 777 THEN 435090932899640449 ELSE ({h} % 50000)::BIGINT * 1000003 END",
        "RegionID": f"({h} % 300)::INTEGER",
        "ClientIP": f"({h} % 20000)::INTEGER - 10000",
        "AdvEngineID": f"CASE WHEN {h} % 10 = 0 THEN ({h} % 30)::SMALLINT ELSE 0 END",
        "ResolutionWidth": f"(800 + {h} % 1200)::SMALLINT",
        "SearchPhrase": f"CASE WHEN {h} % 3 = 0 THEN '' ELSE 'phrase ' || ({h} % 5000)::VARCHAR END",
        "SearchEngineID": f"({h} % 20)::SMALLINT",
        "MobilePhoneModel": f"CASE WHEN {h} % 4 = 0 THEN 'model' || ({h} % 50)::VARCHAR ELSE '' END",
        "MobilePhone": f"({h} % 10)::SMALLINT",
        "URL": (f"CASE WHEN {h} % 7 = 0 THEN 'http://www.google.com/search?q=' || ({h} % 997)::VARCHAR "
                f"WHEN {h} % 7 = 1 THEN 'http://mail.google.ru/' || ({h} % 101)::VARCHAR "
                f"WHEN {h} % 11 = 2 THEN '' ELSE 'http://site' || ({h} % 3000)::VARCHAR || '.ru/page' || ({h} % 37)::VARCHAR END"),
        "Title": f"CASE WHEN {h} % 5 = 0 THEN 'Google news ' || ({h} % 400)::VARCHAR WHEN {h} % 5 = 1 THEN '' ELSE 'Title ' || ({h} % 800)::VARCHAR END",
        "Referer": (f"CASE WHEN {h} % 6 = 0 THEN '' ELSE 'https://www.ref' || ({h} % 4)::VARCHAR || '.com/p/' "
                    f"|| ({h} % 1000)::VARCHAR END"),
        "IsRefresh": f"({h} % 5 = 0)::SMALLINT",
        "DontCountHits": f"({h} % 9 = 0)::SMALLINT",
        "IsLink": f"({h} % 3 = 0)::SMALLINT",
        "IsDownload": f"({h} % 13 = 0)::SMALLINT",
        "TraficSourceID": f"(({h} % 10)::SMALLINT - 1)",
        "RefererHash": f"CASE WHEN {h} % 8 = 0 THEN 3594120000172545465 ELSE ({h} % 100000)::BIGINT END",
        "URLHash": f"CASE WHEN {h} % 8 = 0 THEN 2868770270353813622 ELSE ({h} % 100000)::BIGINT END",
        "WindowClientWidth": f"({h} % 50)::SMALLINT",
        "WindowClientHeight": f"({h} % 40)::SMALLINT",
        "HitColor": "'F'",
    }
    if name in special:
        return special[name]
    declared = declared.upper()
    if declared.startswith("TEXT") or declared.startswith("VARCHAR"):
        return f"CASE WHEN {h} % 4 = 0 THEN '' ELSE {sql_literal(name.lower())} || ({h} % 100)::VARCHAR END"
    if declared.startswith("CHAR"):
        return "'x'"
    if declared.startswith("SMALLINT"):
        return f"({h} % 100)::SMALLINT"
    if declared.startswith("INTEGER"):
        return f"({h} % 100000)::INTEGER"
    if declared.startswith("BIGINT"):
        return f"({h} % 1000000)::BIGINT"
    raise AssertionError(f"no generator for {name} {declared}")


def clickbench_data(*, rows: int, files: int) -> dict:
    """A ClickBench-shaped `hits`: the real schema (create.sql), synthetic rows."""
    if not (CLICKBENCH / "queries.sql").exists():
        raise AssertionError(f"ClickBench queries not found at {CLICKBENCH}: set HARDCHARGER_HARNESS_CLICKBENCH "
                             "to a ClickBench checkout's duckdb directory")
    directory = CACHE / f"clickbench-r{rows}-f{files}-v{GENERATOR_VERSION}"

    def build(target: pathlib.Path):
        launcher = Launcher(tmp_path=target)
        try:
            writer, s = _open_writer(launcher, target)
            s.execute(sql=(CLICKBENCH / "create.sql").read_text())
            select = ", ".join(f"{_hits_expression(name, declared)} AS {name}" for name, declared in clickbench_columns())
            s.execute(sql=f"INSERT INTO hits SELECT {select} FROM range({rows}) t(i)")
            _write_table(s, source="hits", table="hits", directory=target, files=files,
                         clustered_key=CLUSTERED_KEYS["hits"])
            queries = [q.strip() for q in (CLICKBENCH / "queries.sql").read_text().splitlines() if q.strip()]
            assert len(queries) == 43, len(queries)
            (target / "queries.json").write_text(json.dumps({i + 1: q for i, q in enumerate(queries)}))
            (target / "tables.json").write_text(json.dumps(["hits"]))
            s.execute(sql="DETACH lake")
        finally:
            launcher.stop_all()

    _with_lock(directory, build)
    return _describe(directory)


def _describe(directory: pathlib.Path) -> dict:
    return {"directory": directory,
            "queries": {int(k): v for k, v in json.loads((directory / "queries.json").read_text()).items()},
            "tables": json.loads((directory / "tables.json").read_text())}


# ---------------------------------------------------------------- cluster

class Cluster:
    def __init__(self, nodes, exchange_location: str | None = None):
        self.nodes = nodes
        self.coordinator = nodes[0]
        # The shared directory of cluster_exchange_mode object_store/auto (None: direct).
        self.exchange_location = exchange_location

    def stop(self):
        for node in self.nodes:
            node.stop()


def start_cluster(launcher: Launcher, *, count: int = 3, threads: int = 2, memory: str = "1GiB",
                  env_for=None, pki=None, exchange_mode: str | None = None, exchange_mode_for=None, args=()) -> Cluster:
    """`count` nodes that list each other as peers; each with `threads` DuckDB threads and a
    `memory` limit (small, so large joins and aggregates spill). `exchange_mode`: the nodes'
    cluster_exchange_mode, over a directory of their own (default: the harness's, or direct);
    `exchange_mode_for(name)`: a node's own mode instead (None: `exchange_mode`). `args`: more
    command-line options for every node."""
    cluster_id = str(uuid.uuid4())
    ports = [free_port() for _ in range(count)]
    scheme = "https" if pki else "http"
    names = [f"node-{chr(ord('a') + i)}" for i in range(count)]
    nodes = []
    # Test servers get no HARDCHARGER_* variable of this shell (conftest's launcher strips them).
    # HARDCHARGER_HARNESS_EXCHANGE_MODE=object_store|auto: exchanges through a shared directory (cluster_exchange_mode).
    exchange_mode = exchange_mode or os.environ.get("HARDCHARGER_HARNESS_EXCHANGE_MODE")
    exchange_args = []
    location = None
    if exchange_mode or exchange_mode_for:
        import atexit
        import shutil
        import tempfile
        location = tempfile.mkdtemp(prefix="hc-harness-exchange-")
        atexit.register(shutil.rmtree, location, ignore_errors=True)
        exchange_args = ["--cluster-exchange-location", location]
    for i, name in enumerate(names):
        mode = (exchange_mode_for(name) if exchange_mode_for else None) or exchange_mode
        node_exchange_args = (["--cluster-exchange-mode", mode] if mode else []) + exchange_args
        peers = [f"{scheme}://127.0.0.1:{p}" for j, p in enumerate(ports) if j != i]
        env = dict(env_for(name)) if env_for else {}
        nodes.append(start_node(launcher, cluster_id=cluster_id, node_name=name, pki=pki, cluster_port=ports[i],
                                peers=peers, env=env or None,
                                args=["--memory-limit", memory, "--init-sql-commands", f"SET threads={threads}",
                                      *node_exchange_args, *args]))
    assert eventually(check=lambda: all(alive_names(n) == set(names) for n in nodes), timeout=30), nodes[0].members()
    return Cluster(nodes, exchange_location=location)


class HeldStage:
    """What `held_stage` yields: the cluster, the stage's id and whether node-b still holds it."""

    def __init__(self, cluster: Cluster, stage_id: str, watcher):
        self.cluster = cluster
        self.id = stage_id
        self._watcher = watcher

    def still_held(self) -> bool:
        return self._watcher.scalar(sql=f"SELECT count(*) FROM hardcharger_cluster_stages() WHERE id = {sql_literal(self.id)}") == 1


@contextlib.contextmanager
def held_stage(launcher: Launcher, tmp_path: pathlib.Path):
    """Two nodes, and a statement of node-b's administrator that runs for seconds while node-b
    holds one of its stages: a runtime filter's row, kept on the asking node while the nodes
    read the other side (each row that passes is hashed at length, which is what takes the
    time). A node holds a stage only while its statement runs, so a check of what a held
    stage allows runs inside the `with`, and ends by asserting `still_held()`: then it ran
    while the stage was there. The statement's answer is checked on the way out."""
    # Node-a opens no exchange port, so the nodes send each other no rows: what must move is
    # gathered on the asking node, and the filter of the gathered side is held there.
    cluster = start_cluster(launcher, count=2, exchange_mode_for=lambda name: "object_store" if name == "node-a" else "direct")
    running = cluster.nodes[1].running
    owner, watcher = running.admin(), running.admin()
    data = tmp_path / "held-stage-facts"
    data.mkdir()
    rows, files = 2_000_000, 8
    for f in range(files):
        owner.execute(sql=f"COPY (SELECT i AS id, (i * 7919) % 100000 AS k FROM range({f * rows // files}, {(f + 1) * rows // files}) r(i)) "
                          f"TO {sql_literal(data / f'part-{f}.parquet')} (FORMAT parquet)")
    owner.execute(sql="CREATE TABLE held_stage_wanted AS SELECT i AS k, i % 100 AS grp FROM range(100000) r(i)")
    owner.execute(sql="SET hardcharger.race_delay_ms = -1; SET hardcharger.distribution = 'force'")
    sql = (f"SELECT count(*) AS n, max(sha256(repeat(f.id::VARCHAR, 20000))) AS top FROM read_parquet({sql_literal(data / '*.parquet')}) f "
           "JOIN held_stage_wanted w ON f.k = w.k WHERE w.grp = 3")
    outcome = {}

    def run():
        try:
            outcome["rows"] = owner.rows(sql=sql)
        except BaseException as problem:  # noqa: BLE001 (reported by the test's thread below)
            outcome["problem"] = problem

    statement = threading.Thread(target=run)
    statement.start()
    try:
        held = []
        while not held and statement.is_alive():
            # With its rows: a stage is declared (its shape, no rows) from the time the statement is planned.
            held = watcher.rows(sql="SELECT id FROM hardcharger_cluster_stages() "
                                    "WHERE principal = 'admin' AND NOT declared_only")
        assert held, f"the statement ended before node-b was seen holding a stage of it: {outcome}"
        yield HeldStage(cluster=cluster, stage_id=held[0]["id"], watcher=watcher)
    finally:
        statement.join(timeout=300 * TIMEOUT_SCALE)
    assert not statement.is_alive() and "problem" not in outcome, outcome
    assert outcome["rows"][0]["n"] == rows // 100, outcome


def attach_data(cluster: Cluster, data: dict, source: str) -> None:
    """Attaches the lake read-only on every node; on the coordinator, a view per table over
    the chosen source (the planner expands a view that only names a source)."""
    directory = data["directory"]
    for node in cluster.nodes:
        s = node.running.admin()
        s.execute(sql="INSTALL ducklake; LOAD ducklake")
        s.execute(sql=f"ATTACH {sql_literal('ducklake:' + (directory / 'lake.ducklake').as_posix())} AS lake "
                      f"(READ_ONLY, DATA_PATH {sql_literal((directory / 'lake_files').as_posix() + '/')})")
    s = cluster.coordinator.running.admin()
    for table in data["tables"]:
        if source == "lake":
            body = f'SELECT * FROM lake.main."{table}"'
        else:
            files = (directory / "parquet" / table / "**" / "*.parquet").as_posix()
            body = f"SELECT * FROM read_parquet({sql_literal(files)}, hive_partitioning = false)"
        s.execute(sql=f'CREATE OR REPLACE VIEW "{table}" AS {body}')


# ---------------------------------------------------------------- running

class QueryFailure(RuntimeError):
    def __init__(self, document):
        self.document = document
        error = document.get("error") or {}
        super().__init__(f"{document.get('state')}: {error.get('code')}: {error.get('detail') or error}")


def run(session, sql: str, timeout: float = 300) -> tuple:
    """Runs `sql` to its end; returns (arrow table, statement document, seconds)."""
    timeout *= TIMEOUT_SCALE
    started = time.monotonic()
    response = session.submit(sql=sql, headers={"Prefer": "respond-async",
                                                "Chargewire-Statement-Timeout": str(int(timeout * 1000))})
    if response.status_code not in (200, 201, 202):
        raise QueryFailure({"state": "rejected", "error": {"code": response.status_code, "detail": response.text[:2000]}})
    document = response.json()
    statement_id = document["statement_id"]
    try:
        document = session.wait_done(statement_id=statement_id, timeout=timeout + 30)
        if document["state"] != "succeeded":
            raise QueryFailure(document)
        result = session.result(statement_id=statement_id)
        if result.status_code != 200:
            raise QueryFailure({"state": "no result", "error": {"code": result.status_code, "detail": result.text[:2000]}})
        return read_table(content=result.content), document, time.monotonic() - started
    finally:
        try:
            session.http.delete(url=f"{session.url}/statements/{statement_id}", headers=session.headers(), timeout=30)
        except Exception:
            pass


def explain(session, sql: str) -> dict:
    try:
        return {r["item"]: r["value"] for r in session.rows(sql="EXPLAIN DISTRIBUTED " + sql)}
    except ChargewireError as e:
        return {"explain_error": str(e)[:500]}


def plan_summary(plan: dict) -> dict:
    stages = int(plan.get("stages") or 0) if str(plan.get("stages") or "0").isdigit() else 0
    texts = [plan.get(f"stage_{i}") or "" for i in range(1, stages + 1)]
    # Which planner planned it, as the server says.
    return {"eligible": plan.get("eligible"), "would_distribute": plan.get("would_distribute"),
            "planner": plan.get("planner") or "rewrite",
            "reason": plan.get("reason") or plan.get("not_worth") or plan.get("explain_error") or "",
            "stages": stages, "exchange": any("exchange" in t for t in texts),
            "strategy": "; ".join(t[:80] for t in texts)[:400]}


# ---------------------------------------------------------------- comparing

def _encode(value, digits: int = 9):
    if isinstance(value, float):
        if math.isnan(value):
            return "NaN"
        return format(value, f".{digits}g")
    if isinstance(value, decimal.Decimal):
        return format(value, "f")
    if isinstance(value, (datetime.date, datetime.time, datetime.datetime)):
        return value.isoformat()
    if isinstance(value, datetime.timedelta):
        return str(value)
    if isinstance(value, bytes):
        return value.hex()
    if isinstance(value, (list, tuple)):
        return [_encode(v, digits) for v in value]
    if isinstance(value, dict):
        return {k: _encode(v, digits) for k, v in value.items()}
    return value


def encoded_rows(table, digits: int = 9) -> list[str]:
    """The rows as JSON text, floats rounded to `digits` significant digits (as
    bench/regress/ducklake_query.py's checksums())."""
    return [json.dumps([_encode(v, digits) for v in row], ensure_ascii=False, separators=(",", ":"), default=str)
            for row in zip(*(c.to_pylist() for c in table.columns), strict=True)]


def checksums(table) -> dict:
    """bench/regress/ducklake_query.py's checksums(): order-independent and ordered sha256."""
    rows = encoded_rows(table)
    return {"rows": len(rows), "sha256": hashlib.sha256("\n".join(sorted(rows)).encode()).hexdigest(),
            "ordered_sha256": hashlib.sha256("\n".join(rows).encode()).hexdigest()}


def _strip(node):
    if isinstance(node, dict):
        return {k: _strip(v) for k, v in node.items() if k not in ("query_location", "alias")}
    if isinstance(node, list):
        return [_strip(v) for v in node]
    return node


def order_shape(session, sql: str, names: list[str]) -> dict:
    """Whether the outermost query orders and limits, and which result columns its ORDER BY
    terms are (None when a term is not a result column)."""
    document = json.loads(session.scalar(sql="SELECT json_serialize_sql($sql)", parameters={"sql": sql.rstrip().rstrip(";")}))
    if document.get("error") or len(document.get("statements") or []) != 1:
        return {"ordered": None, "limited": None, "keys": None}
    node = document["statements"][0]["node"]
    modifiers = node.get("modifiers") or []
    order = next((m for m in modifiers if m["type"] == "ORDER_MODIFIER"), None)
    limited = any(m["type"] in ("LIMIT_MODIFIER", "LIMIT_PERCENT_MODIFIER") for m in modifiers)
    if order is None:
        return {"ordered": False, "limited": limited, "keys": []}
    select = [_strip(e) for e in node.get("select_list") or []]
    lowered = [n.lower() for n in names]
    keys = []
    for term in order["orders"]:
        expression = term["expression"]
        index = None
        if expression.get("class") == "CONSTANT" and expression.get("value", {}).get("type", {}).get("id") in (
                "INTEGER", "BIGINT", "SMALLINT", "TINYINT"):
            index = int(expression["value"]["value"]) - 1
        elif expression.get("class") == "COLUMN_REF" and len(expression.get("column_names", [])) == 1 \
                and expression["column_names"][0].lower() in lowered:
            index = lowered.index(expression["column_names"][0].lower())
        if index is None:
            stripped = _strip(expression)
            matches = [i for i, e in enumerate(select) if e == stripped]
            if len(matches) >= 1 and len(select) == len(names):
                index = matches[0]
        if index is None or not 0 <= index < len(names):
            return {"ordered": True, "limited": limited, "keys": None}
        keys.append(index)
    return {"ordered": True, "limited": limited, "keys": keys}


def compare(expected, actual, shape: dict) -> tuple[bool, str]:
    """Same row count and order-independent checksum; with ORDER BY, the same order key
    sequence (so the same order and the same boundary values); with ORDER BY ... LIMIT, the
    rows outside the last (boundary) tie group are the same multiset, rows inside it may
    differ. Floats compare to 9 significant digits, and on a mismatch to 6 (reduction order)."""
    if actual.schema.names != expected.schema.names:
        return False, f"columns differ: {actual.schema.names} vs {expected.schema.names}"
    if actual.num_rows != expected.num_rows:
        return False, f"row counts differ: cluster {actual.num_rows}, one node {expected.num_rows}"
    for digits in (9, 6):
        ok, why = _compare_rows(expected, actual, shape, digits)
        if ok:
            return True, why if digits == 9 else f"{why} (floats equal to 6 digits)"
    return False, why


def _compare_rows(expected, actual, shape, digits) -> tuple[bool, str]:
    e_rows, a_rows = encoded_rows(expected, digits), encoded_rows(actual, digits)
    if not shape.get("ordered"):
        if shape.get("limited"):
            return True, "LIMIT without ORDER BY: row count only"
        if Counter(e_rows) == Counter(a_rows):
            return True, "same multiset"
        return False, _first_difference(e_rows, a_rows)
    if e_rows == a_rows:
        return True, "same ordered rows"
    keys = shape.get("keys")
    if keys is None:
        return False, "ordered rows differ (ORDER BY terms are not result columns: no tie check) " + \
            _first_difference(e_rows, a_rows)
    e_vals = [json.loads(r) for r in e_rows]
    a_vals = [json.loads(r) for r in a_rows]
    e_keys = [json.dumps([v[k] for k in keys]) for v in e_vals]
    a_keys = [json.dumps([v[k] for k in keys]) for v in a_vals]
    if e_keys != a_keys:
        i = next(i for i, (x, y) in enumerate(zip(e_keys, a_keys)) if x != y)
        return False, f"order keys differ at row {i}: cluster {a_keys[i][:200]} one node {e_keys[i][:200]}"
    boundary = e_keys[-1] if (shape.get("limited") and e_keys) else None
    groups_e, groups_a = {}, {}
    for k, r in zip(e_keys, e_rows):
        groups_e.setdefault(k, Counter())[r] += 1
    for k, r in zip(a_keys, a_rows):
        groups_a.setdefault(k, Counter())[r] += 1
    for k in groups_e:
        if k != boundary and groups_e[k] != groups_a.get(k):
            return False, f"rows of order key {k[:200]} differ"
    return True, "same order keys, ties differ only in order" + (" or at the LIMIT boundary" if boundary else "")


def _first_difference(e_rows, a_rows) -> str:
    missing = Counter(e_rows) - Counter(a_rows)
    extra = Counter(a_rows) - Counter(e_rows)
    return (f"{sum(missing.values())} rows missing, {sum(extra.values())} extra; "
            f"missing e.g. {list(missing)[:2]}, extra e.g. {list(extra)[:2]}")[:1500]


def ordered_with_tiebreak(session, sql: str) -> str:
    """The query with every result column appended to its ORDER BY (test_cluster_tpcds.py's
    ordered_query), for the rare ORDER BY whose terms are not result columns."""
    from test_cluster_tpcds import ordered_query
    return ordered_query(session=session, sql=sql)


# ---------------------------------------------------------------- one case

FORCE_REFUSED = ("can't be distributed", "cannot be distributed", "is force, and")


def check_query(session, sql: str, *, timeout: float = 300) -> dict:
    """One query: one node (the oracle), then the cluster under force (auto, with the
    reason recorded, when force refuses it); compared as compare() says."""
    case: dict = {}
    session.execute(sql="SET hardcharger.distribution = 'off'")
    expected, _, seconds = run(session, sql, timeout=timeout)
    case["one_node_seconds"] = round(seconds, 3)
    case["rows"] = expected.num_rows
    case["one_node_checksum"] = checksums(expected)["sha256"][:16]
    shape = order_shape(session, sql, expected.schema.names)
    session.execute(sql="SET hardcharger.race_delay_ms = -1")
    session.execute(sql="SET hardcharger.distribution = 'force'")
    case.update(plan_summary(explain(session, sql)))
    try:
        actual, document, seconds = run(session, sql, timeout=timeout)
        case["mode"] = "force"
    except QueryFailure as failure:
        detail = str(failure)
        if not any(marker in detail for marker in FORCE_REFUSED):
            case.update(status="error", detail=detail[:1500])
            return case
        case["force_refused"] = detail[:300]
        session.execute(sql="SET hardcharger.distribution = 'auto'")
        try:
            actual, document, seconds = run(session, sql, timeout=timeout)
        except QueryFailure as again:
            case.update(status="error", detail=str(again)[:1500])
            return case
        case["mode"] = "auto"
    finally:
        session.execute(sql="SET hardcharger.distribution = 'auto'")
    case["cluster_seconds"] = round(seconds, 3)
    distribution = document.get("distribution") or {}
    case["plan"] = distribution.get("plan")
    case["nodes"] = sorted({f.get("node") for f in distribution.get("fragments", []) if f.get("node")})
    case["distributed"] = bool(distribution) and case["mode"] == "force"
    case["cluster_checksum"] = checksums(actual)["sha256"][:16]
    ok, why = compare(expected, actual, shape)
    if not ok and shape.get("ordered") and shape.get("keys") is None:
        # Ties under an ORDER BY of non-result terms: break them by every column, both sides.
        tied = ordered_with_tiebreak(session, sql)
        session.execute(sql="SET hardcharger.distribution = 'off'")
        expected, _, _ = run(session, tied, timeout=timeout)
        session.execute(sql=f"SET hardcharger.distribution = '{case['mode']}'")
        try:
            actual, _, _ = run(session, tied, timeout=timeout)
        finally:
            session.execute(sql="SET hardcharger.distribution = 'auto'")
        ok, why = compare(expected, actual, {"ordered": True, "limited": shape.get("limited"), "keys": None})
        why = "with every column as tie-breaker: " + why
    case["compare"] = why
    case["status"] = ("pass" if case["distributed"] else "pass-one-node") if ok else "fail"
    return case


# ---------------------------------------------------------------- report

def write_report(path: pathlib.Path, cases: list[dict]) -> str:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(cases, indent=1, default=str) + "\n")
    lines = [f"{'case':42} {'status':14} {'mode':5} {'1node s':>8} {'cluster s':>9} {'rows':>7}  plan / reason"]
    for c in cases:
        lines.append(f"{c['id']:42} {c.get('status', '?'):14} {c.get('mode') or '':5} "
                     f"{c.get('one_node_seconds', ''):>8} {c.get('cluster_seconds', ''):>9} {c.get('rows', ''):>7}  "
                     f"{(c.get('plan') or '')} {(c.get('force_refused') or c.get('detail') or c.get('compare') or '')[:110]}")
    totals = Counter(c.get("status", "?") for c in cases)
    lines.append("totals: " + ", ".join(f"{k}={v}" for k, v in sorted(totals.items())))
    text = "\n".join(lines) + "\n"
    path.with_suffix(".txt").write_text(text)
    return text
