"""Prepared statements on a DuckLake catalog while other sessions change it (issue #93).

A client's prepared statement is planned in one transaction and run in a later one. DuckLake
keeps the catalog entries a plan points to only while the transaction that bound it is open;
another session's schema change (CREATE/DROP TABLE, ALTER TABLE ... ADD COLUMN), or
ducklake_expire_snapshots() with no schema change at all, frees them while DuckDB still sees
the same catalog version and reuses the plan. The statement then ran on freed memory: the
server died with SIGSEGV or SIGBUS (duckdb/duckdb#28326, duckdb/ducklake#1911). Hardcharger now
has DuckDB bind such a statement again in the transaction that runs it (authz/
ducklake_plan_guard.cc), for every session: these run as the administrator of a server without
access control, the sessions that were exposed. Without the guard, the eviction and expiry
tests crash the server or fail.

The catalog is a local DuckLake (DuckDB file metadata, Parquet data with inlining off, as the
crash was in the insert's file-writing sink): only the ducklake extension is needed.
"""

import concurrent.futures

import pyarrow as pa
import pytest

from chargewire_client import read_table
from rbac import expect_allowed, start_rbac_server

LAKE = "replan_lake"


@pytest.fixture
def server(launcher, tmp_path):
    # A server per test: one the bug kills takes no other test with it.
    running = launcher.start()
    lake = tmp_path / "replan-lake"
    (lake / "data").mkdir(parents=True)
    session = running.admin()
    for sql in ["INSTALL ducklake", "LOAD ducklake",
                f"ATTACH 'ducklake:{(lake / 'meta.ducklake').as_posix()}' AS {LAKE} "
                f"(DATA_PATH '{(lake / 'data').as_posix()}/')",
                f"CALL {LAKE}.set_option('data_inlining_row_limit', '0')"]:
        session.execute(sql=sql)
    return running


def schema_version(session) -> int:
    return session.scalar(sql=f"SELECT max(schema_version) FROM {LAKE}.snapshots()")


def typed(parameters: list) -> pa.Table:
    """One row of Arrow parameters of the tables' own types (BIGINT, VARCHAR), as a driver binds
    them: parameters of the type the statement was planned with keep DuckDB from re-planning it
    on its own, which would hide the bug."""
    return pa.table({f"p{i}": pa.array([value], type=pa.int64() if isinstance(value, int) else pa.utf8())
                     for i, value in enumerate(parameters)})


def execute(session, prepared_id: str, parameters: list):
    return session.execute_prepared(prepared_id=prepared_id, arrow_parameters=typed(parameters=parameters),
                                    arrow=False)


def run_prepared(server, session, prepared_id: str, parameters: list):
    """Runs a prepared statement that must succeed; the server must still be up afterwards."""
    response = execute(session=session, prepared_id=prepared_id, parameters=parameters)
    assert server.process.poll() is None, f"the server died: {server.log()[-4000:]}"
    assert response.status_code in (200, 201), response.text
    doc = response.json()
    if doc.get("state") not in (None, "succeeded"):
        doc = session.wait_done(statement_id=doc["statement_id"])
    assert doc.get("state") in (None, "succeeded"), doc
    return doc


def test_prepared_insert_after_its_schema_version_is_evicted(server):
    """duckdb/ducklake#1911's interleaving: prepared at schema version V, run by a transaction
    that also reads V, after another session's schema change dropped V's cached schema."""
    writer, other = server.admin(), server.admin()
    writer.execute(sql=f"CREATE OR REPLACE TABLE {LAKE}.main.evict_t (i BIGINT)")
    rounds = 10
    for k in range(rounds):
        scratch = f"{LAKE}.main.evict_scratch_{k}"
        # Bound in its own (autocommit) transaction, at the current schema version.
        prepared = writer.prepare(sql=f"INSERT INTO {LAKE}.main.evict_t VALUES (?)")
        version_at_prepare = schema_version(session=other)
        # The running transaction takes its snapshot (same schema version) before the other
        # session's commit, without loading the schema.
        writer.execute(sql="BEGIN TRANSACTION")
        assert len(writer.rows(sql=f"FROM ducklake_current_snapshot('{LAKE}')")) == 1
        other.execute(sql=f"CREATE TABLE {scratch} (i BIGINT, s VARCHAR)")
        assert other.scalar(sql=f"SELECT count(*) FROM {scratch}") == 0
        # The forcing step worked: a schema change was committed after the prepare.
        assert schema_version(session=other) == version_at_prepare + 1
        run_prepared(server=server, session=writer, prepared_id=prepared["prepared_id"], parameters=[42])
        writer.execute(sql="COMMIT")
        other.execute(sql=f"DROP TABLE {scratch}")
    assert other.scalar(sql=f"SELECT count(*) FROM {LAKE}.main.evict_t WHERE i = 42") == rounds
    other.execute(sql=f"DROP TABLE {LAKE}.main.evict_t")


def test_prepared_insert_after_snapshots_expire_without_a_schema_change(server):
    """No schema change at all: ducklake_expire_snapshots() by another session drops the cached
    schema of the current version, which the plan points into."""
    writer, other = server.admin(), server.admin()
    writer.execute(sql=f"CREATE OR REPLACE TABLE {LAKE}.main.expire_t (i BIGINT, s VARCHAR)")
    rounds = 30
    for _ in range(rounds):
        writer.execute(sql=f"INSERT INTO {LAKE}.main.expire_t VALUES (0, 'seed')")
        before = schema_version(session=other)
        prepared = writer.prepare(sql=f"INSERT INTO {LAKE}.main.expire_t VALUES (?, ?)")
        other.execute(sql=f"CALL ducklake_expire_snapshots('{LAKE}', older_than => now())")
        other.scalar(sql=f"SELECT count(*) FROM {LAKE}.main.expire_t")
        # The forcing step kept the schema version: DuckDB has no reason of its own to re-plan.
        assert schema_version(session=other) == before
        run_prepared(server=server, session=writer, prepared_id=prepared["prepared_id"], parameters=[1, "prepared"])
    assert other.scalar(sql=f"SELECT count(*) FROM {LAKE}.main.expire_t WHERE s = 'prepared'") == rounds
    other.execute(sql=f"DROP TABLE {LAKE}.main.expire_t")


def test_prepared_statements_outlive_schema_changes(server):
    """Parameters still bind after other sessions changed the schema, and a query with a fixed
    select list keeps its columns."""
    writer, other = server.admin(), server.admin()
    table = f"{LAKE}.main.outlive_t"
    writer.execute(sql=f"CREATE OR REPLACE TABLE {table} (id BIGINT, name VARCHAR)")
    insert = writer.prepare(sql=f"INSERT INTO {table} (id, name) VALUES (?, ?)")
    select = writer.prepare(sql=f"SELECT id, name FROM {table} WHERE id = ?")
    rounds = 8
    for k in range(rounds):
        other.execute(sql=f"ALTER TABLE {table} ADD COLUMN extra_{k} BIGINT")
        other.execute(sql=f"CREATE OR REPLACE TABLE {LAKE}.main.outlive_scratch (i BIGINT)")
        run_prepared(server=server, session=writer, prepared_id=insert["prepared_id"], parameters=[k, f"name-{k}"])
        response = writer.execute_prepared(prepared_id=select["prepared_id"], arrow_parameters=typed(parameters=[k]))
        assert response.status_code in (200, 201), response.text
        result = read_table(content=response.content)
        assert result.column_names == ["id", "name"]
        assert result.to_pylist() == [{"id": k, "name": f"name-{k}"}]
    assert other.scalar(sql=f"SELECT count(*) FROM {table}") == rounds
    other.execute(sql=f"DROP TABLE {table}")
    other.execute(sql=f"DROP TABLE {LAKE}.main.outlive_scratch")


def test_statement_prepared_in_an_open_transaction_keeps_its_plan(server):
    """Prepared and run in one explicit transaction: DuckLake pins the schema for the
    transaction, nothing is bound again, and the statement still writes the table its name
    meant when it was prepared."""
    writer, other = server.admin(), server.admin()
    for sql in [f"CREATE SCHEMA IF NOT EXISTS {LAKE}.keep_s1", f"CREATE SCHEMA IF NOT EXISTS {LAKE}.keep_s2",
                f"CREATE OR REPLACE TABLE {LAKE}.keep_s1.t (i BIGINT)",
                f"CREATE OR REPLACE TABLE {LAKE}.keep_s2.t (i BIGINT)",
                f"USE {LAKE}.keep_s1", "BEGIN TRANSACTION"]:
        writer.execute(sql=sql)
    prepared = writer.prepare(sql="INSERT INTO t VALUES (?)")
    other.execute(sql=f"CREATE OR REPLACE TABLE {LAKE}.main.keep_scratch (i BIGINT)")
    writer.execute(sql=f"USE {LAKE}.keep_s2")
    run_prepared(server=server, session=writer, prepared_id=prepared["prepared_id"], parameters=[42])
    writer.execute(sql="COMMIT")
    assert other.scalar(sql=f"SELECT count(*) FROM {LAKE}.keep_s1.t") == 1
    assert other.scalar(sql=f"SELECT count(*) FROM {LAKE}.keep_s2.t") == 0
    for sql in [f"DROP TABLE {LAKE}.keep_s1.t", f"DROP TABLE {LAKE}.keep_s2.t", f"DROP TABLE {LAKE}.main.keep_scratch"]:
        other.execute(sql=sql)


def test_a_rebind_that_would_reach_another_catalog_is_refused(server):
    """A re-bind resolves unqualified names in the session's current catalog. A prepared
    statement whose name now means a table in another catalog is refused, not run there."""
    writer, other = server.admin(), server.admin()
    for sql in ["ATTACH IF NOT EXISTS ':memory:' AS replan_other",
                f"CREATE OR REPLACE TABLE {LAKE}.main.switch_t (i BIGINT)",
                "CREATE OR REPLACE TABLE replan_other.main.switch_t (i BIGINT)", f"USE {LAKE}"]:
        writer.execute(sql=sql)
    prepared = writer.prepare(sql="INSERT INTO switch_t VALUES (?)")
    run_prepared(server=server, session=writer, prepared_id=prepared["prepared_id"], parameters=[42])

    writer.execute(sql="USE replan_other")
    response = execute(session=writer, prepared_id=prepared["prepared_id"], parameters=[42])
    assert server.process.poll() is None, server.log()[-4000:]
    text = response.text
    if response.status_code in (200, 201) and response.json().get("state") not in (None, "failed"):
        text = str(writer.wait_done(statement_id=response.json()["statement_id"]))
    assert ('now resolves to catalog \\"replan_other\\", which it did not use when it was prepared' in text
            or 'now resolves to catalog "replan_other", which it did not use when it was prepared' in text), text
    assert "Prepare the statement again" in text, text
    assert other.scalar(sql="SELECT count(*) FROM replan_other.main.switch_t") == 0

    # Back in the catalog it was prepared for, the same statement runs again.
    writer.execute(sql=f"USE {LAKE}")
    run_prepared(server=server, session=writer, prepared_id=prepared["prepared_id"], parameters=[43])
    assert other.scalar(sql=f"SELECT count(*) FROM {LAKE}.main.switch_t") == 2
    other.execute(sql=f"DROP TABLE {LAKE}.main.switch_t")
    other.execute(sql="DETACH replan_other")


def test_concurrent_prepared_writes_and_schema_changes(server):
    """The shape that crashed: several sessions in autocommit create, alter, load (a prepared,
    parameterized INSERT run once per row) and drop their own tables in one DuckLake."""
    workers, iterations, rows = 4, 8, 30

    def retried(session, sql: str) -> None:
        # DuckLake refuses concurrent commits it cannot reconcile: an answer, not the bug here.
        for _ in range(20):
            try:
                session.execute(sql=sql)
                return
            except AssertionError as error:
                if "onflict" not in str(error) and "Failed to commit" not in str(error):
                    raise
        session.execute(sql=sql)

    def worker(n: int) -> int:
        session = server.admin()
        done = 0
        for k in range(iterations):
            table = f"{LAKE}.main.stage_{n}_{k}"
            retried(session=session, sql=f"CREATE OR REPLACE TABLE {table} AS SELECT range AS id FROM range(50)")
            retried(session=session, sql=f"ALTER TABLE {table} ADD COLUMN system_id BIGINT")
            retried(session=session, sql=f"CREATE TABLE {table}_ids (key_0 VARCHAR, system_id BIGINT)")
            loader = server.admin()
            prepared = loader.prepare(sql=f"INSERT INTO {table}_ids (key_0, system_id) VALUES (?, ?)")
            for row in range(rows):
                for _ in range(20):
                    response = execute(session=loader, prepared_id=prepared["prepared_id"],
                                       parameters=[f"key-{row}", 4994948184064830045 - row])
                    assert server.process.poll() is None, f"the server died: {server.log()[-4000:]}"
                    outcome = response.text
                    if response.status_code in (200, 201):
                        doc = response.json()
                        if doc.get("state") not in (None, "succeeded", "failed", "cancelled"):
                            doc = loader.wait_done(statement_id=doc["statement_id"])
                        if doc.get("state") in (None, "succeeded"):
                            break
                        outcome = str(doc)
                    assert "onflict" in outcome or "Failed to commit" in outcome, outcome
                else:
                    pytest.fail(reason=f"row {row} kept conflicting: {outcome}")
            assert session.scalar(sql=f"SELECT count(*) FROM {table}_ids") == rows
            retried(session=session, sql=f"DROP TABLE {table}_ids")
            retried(session=session, sql=f"DROP TABLE {table}")
            done += 1
        return done

    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
        completed = list(pool.map(worker, range(workers)))
    assert completed == [iterations] * workers
    assert server.process.poll() is None, server.log()[-4000:]
    check = server.admin()
    assert check.scalar(sql=f"SELECT count(*) FROM duckdb_tables() WHERE database_name = '{LAKE}' "
                            f"AND table_name LIKE 'stage_%'") == 0


def test_under_access_control_store_users_and_the_administrator(launcher, store, tmp_path):
    """On a server with access control: a store user's prepared statements are planned and
    checked again on every run already (RbacSessionState), and the administrator's, which were
    exposed, are bound again by the guard. Both survive the eviction interleaving."""
    rbac_server = start_rbac_server(launcher=launcher, store_uri=store.new_database())
    admin = rbac_server.admin()
    (tmp_path / "data").mkdir()
    for sql in ["INSTALL ducklake", "LOAD ducklake",
                f"ATTACH 'ducklake:{tmp_path.as_posix()}/meta.ducklake' AS {LAKE} (DATA_PATH '{tmp_path.as_posix()}/data/')",
                f"CALL {LAKE}.set_option('data_inlining_row_limit', '0')",
                f"CREATE TABLE {LAKE}.main.governed_t (i BIGINT)",
                "CREATE ROLE replan_writer", "CREATE USER replan_user", "GRANT replan_writer TO replan_user",
                f"GRANT ALL PRIVILEGES ON CATALOG {LAKE} TO replan_writer",
                "GRANT EXECUTE ON TABLE FUNCTION ducklake_current_snapshot TO replan_writer"]:
        expect_allowed(client=admin, sql=sql)
    other = rbac_server.admin()
    for who, writer in (("store user", rbac_server.user(name="replan_user")), ("administrator", rbac_server.admin())):
        for k in range(5):
            prepared = writer.prepare(sql=f"INSERT INTO {LAKE}.main.governed_t VALUES (?)")
            version_at_prepare = other.run(sql=f"SELECT max(schema_version) AS v FROM {LAKE}.snapshots()").column("v")[0].as_py()
            writer.run(sql="BEGIN TRANSACTION")
            writer.run(sql=f"FROM ducklake_current_snapshot('{LAKE}')")
            other.run(sql=f"CREATE TABLE {LAKE}.main.governed_scratch (i BIGINT, s VARCHAR)")
            assert other.run(sql=f"SELECT max(schema_version) AS v FROM {LAKE}.snapshots()").column("v")[0].as_py() \
                == version_at_prepare + 1
            writer.execute_prepared(prepared_id=prepared, rows=typed(parameters=[k]))
            assert rbac_server.running.process.poll() is None, f"{who}: the server died: {rbac_server.log()[-4000:]}"
            writer.run(sql="COMMIT")
            other.run(sql=f"DROP TABLE {LAKE}.main.governed_scratch")
    assert other.run(sql=f"SELECT count(*) AS n FROM {LAKE}.main.governed_t").column("n")[0].as_py() == 10
