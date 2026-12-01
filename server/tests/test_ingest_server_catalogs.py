"""Bulk ingest never writes a catalog the server owns: the instrumentation catalog, the system
catalog. SQL refuses to modify them for everyone, administrators included; an ingest (append,
create, replace, also as a partitioned ingest) is refused the same way, whoever sends it,
however the target names the catalog, and the catalog's tables are left as they were.
"""

import time

import pyarrow as pa
import pytest

from conftest import TIMEOUT_SCALE

from rbac import ChargewireError, expect_allowed, start_rbac_server

INSTR = "_hardcharger_instr"
REFUSAL = f"Cannot modify the instrumentation catalog '{INSTR}': it is read-only (Access denied)."
ROWS = pa.table({"forged": pa.array([1, 2], type=pa.int64())})


@pytest.fixture
def server(launcher):
    return launcher.start(args=["--enable-instrumentation"])


def statement_log(session) -> dict:
    """What the statement log looks like: its columns and whether it still has rows."""
    columns = [r["column_name"] for r in session.rows(
        sql=f"SELECT column_name FROM duckdb_columns() WHERE database_name = '{INSTR}' "
            "AND table_name = 'sql_statements' ORDER BY column_index")]
    tables = sorted(r["table_name"] for r in session.rows(
        sql=f"SELECT table_name FROM duckdb_tables() WHERE database_name = '{INSTR}'"))
    return {"columns": columns, "tables": tables,
            "has_rows": session.scalar(sql=f"SELECT count(*) > 0 FROM {INSTR}.main.sql_statements")}


# (mode, table, catalog, schema): the catalog named directly, in another case, and through a
# schema name alone (DuckDB resolves "x"."t" as catalog x when the current one has no schema x).
TARGETS = [("append", "sql_statements", INSTR, "main"), ("replace", "sql_statements", INSTR, "main"),
           ("create", "planted", INSTR, "main"), ("create_append", "planted", INSTR.upper(), "main"),
           ("replace", "sql_statements", None, INSTR)]


def test_the_administrator_cannot_ingest_into_the_instrumentation_catalog(server):
    admin = server.admin()
    admin.execute(sql="SELECT 'something to log'")
    # Instrumentation writes in the background: wait until the log has rows.
    deadline = time.monotonic() + 30 * TIMEOUT_SCALE
    while not (before := statement_log(session=admin))["has_rows"] and time.monotonic() < deadline:
        time.sleep(0.1)
    assert before["has_rows"] and "sql_text" in before["columns"], before
    for mode, table, catalog, schema in TARGETS:
        response = admin.ingest(table=ROWS, name=table, mode=mode, catalog=catalog, schema=schema)
        assert response.status_code == 403, (mode, catalog, schema, response.text)
        assert response.json()["code"] == "permission_denied" and response.json()["detail"] == REFUSAL, response.text
    # The same refusal as SQL's.
    assert admin.error(sql=f"CREATE TABLE {INSTR}.main.planted (i INT)")["detail"] == REFUSAL
    after = statement_log(session=admin)
    assert after["columns"] == before["columns"] and after["has_rows"] and "planted" not in after["tables"], after


def test_a_partitioned_ingest_into_the_instrumentation_catalog_is_refused_when_opened(server):
    admin = server.admin()
    response = admin.http.post(url=f"{admin.url}/ingests", headers=admin.headers(),
                               json={"table": "sql_statements", "catalog": INSTR, "schema": "main", "mode": "replace"})
    assert response.status_code == 403 and response.json()["detail"] == REFUSAL, response.text
    assert "sql_text" in statement_log(session=admin)["columns"]


def test_a_read_only_session_and_the_system_catalog(server):
    admin = server.admin()
    reader = server.client().new_session(options={"read_only": True})
    # (A read-only session ingests nothing at all, refused before the target is looked at.)
    response = reader.ingest(table=ROWS, name="sql_statements", mode="replace", catalog=INSTR, schema="main")
    assert response.status_code == 403 and response.json()["code"] == "read_only", response.text
    # The system catalog is attached read-only: refused as SQL is.
    sql = admin.error(sql="CREATE TABLE _hardcharger_system.main.planted (i INT)")
    response = admin.ingest(table=ROWS, name="planted", mode="create", catalog="_hardcharger_system", schema="main")
    assert response.status_code == 403 and response.json()["code"] == sql["code"], (sql, response.text)
    assert admin.scalar(sql="SELECT count(*) FROM duckdb_tables() WHERE table_name = 'planted'") == 0
    assert "sql_text" in statement_log(session=admin)["columns"]


def test_ingest_into_an_ordinary_catalog_still_works(server):
    admin = server.admin()
    for mode, expected in (("create", 2), ("append", 4), ("replace", 2)):
        response = admin.ingest(table=ROWS, name="ordinary_t", mode=mode)
        assert response.status_code in (200, 201), response.text
        assert admin.scalar(sql="SELECT count(*) FROM memory.main.ordinary_t") == expected
    response = admin.ingest(table=ROWS, name="ordinary_t2", mode="create", catalog="memory", schema="main")
    assert response.status_code in (200, 201), response.text


def test_a_system_admin_store_user_cannot_ingest_into_the_instrumentation_catalog(launcher, store):
    server = start_rbac_server(launcher=launcher, store_uri=store.new_database(), args=["--enable-instrumentation"])
    admin = server.admin()
    for sql in ["CREATE USER alice", "GRANT SYSTEM ADMIN TO alice"]:
        expect_allowed(client=admin, sql=sql)
    alice = server.user(name="alice")
    expect_allowed(client=alice, sql="SET ROLE SYSTEM ADMIN")
    for mode, table in (("append", "sql_statements"), ("replace", "sql_statements"), ("create", "planted")):
        with pytest.raises(ChargewireError) as raised:
            alice.ingest(table=table, rows=ROWS, mode=mode, catalog=INSTR, schema="main")
        assert raised.value.code == "permission_denied" and raised.value.detail == REFUSAL, raised.value
    # She still ingests elsewhere as System Admin.
    assert alice.ingest(table="alice_t", rows=ROWS, mode="create") == 2
    columns = admin.run(sql=f"SELECT column_name FROM duckdb_columns() WHERE database_name = '{INSTR}' "
                            "AND table_name = 'sql_statements'").column("column_name").to_pylist()
    assert "sql_text" in columns and "forged" not in columns, columns
