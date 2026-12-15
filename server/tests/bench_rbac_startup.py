"""Measure first-start ownership registration on a fresh PostgreSQL store.

Run explicitly from server/tests with the normal server binary and PostgreSQL
test settings. This opt-in benchmark creates up to 500 local DuckDB catalogs.

    .venv/bin/python -m pytest -q -s bench_rbac_startup.py

PostgreSQL's counters include snapshot refreshes and startup probes. Each
count is collected before this benchmark reads the ownership tables itself.
"""

import json
import shutil
import time

import duckdb
import psycopg
import pytest

from rbac import rbac_env


def catalog_fixture(*, tmp_path, names):
    # Give every view a distinct qualified name using the real startup path.
    # Copying one closed database keeps fixture generation outside the timing.
    per_catalog = 2_000
    assert names % per_catalog == 0
    template = tmp_path / "views.duckdb"
    with duckdb.connect(database=str(object=template)) as source:
        source.execute(query="BEGIN")
        for i in range(per_catalog):
            source.execute(query=f"CREATE VIEW v{i} AS SELECT 1 AS n")
        source.execute(query="COMMIT")
    statements = []
    for i in range(names // per_catalog):
        target = tmp_path / f"cold{i}.duckdb"
        shutil.copyfile(src=template, dst=target)
        statements.append(f"ATTACH '{target.name}' AS cold{i} (READ_ONLY)")
    script = tmp_path / "start.sql"
    script.write_text(data=";\n".join(statements) + ";\n", encoding="utf-8")
    return script


@pytest.mark.services
@pytest.mark.native_speed
@pytest.mark.parametrize(argnames="names", argvalues=[30_000, 1_000_000])
def test_first_start(launcher, pg_store, tmp_path, names):
    script = catalog_fixture(tmp_path=tmp_path, names=names)
    uri = pg_store.new_database()
    env = rbac_env(store_uri=uri, HARDCHARGER_LOG_FORMAT="json")
    started = time.monotonic()
    server = launcher.start(env=env, args=["--init-sql-commands-file", str(object=script)], startup_seconds=180)
    elapsed = time.monotonic() - started
    server.stop()  # Let PostgreSQL flush this server's statistics.
    adoption = next(record for record in server.log_records() if "keyed_reads" in record)
    report: dict[str, object] = {"names": names, "startup_s": round(number=elapsed, ndigits=3)}
    for field in ("chunk_loop_ms", "snapshot_ms", "keyed_reads", "insert_batches"):
        report[field] = int(adoption[field])

    with psycopg.connect(conninfo=uri) as db:
        stats = db.execute(query="""
            SELECT relname, seq_scan, seq_tup_read, idx_scan
            FROM pg_stat_user_tables
            WHERE schemaname = 'hardcharger_rbac' AND relname IN ('owners', 'name_holders')
        """).fetchall()
        for table, scans, reads, probes in stats:
            report[table] = {"sequential_scans": scans, "rows_read_sequentially": reads, "index_scans": probes}
        counts = db.execute(query="""
            SELECT count(*) FROM hardcharger_rbac.owners WHERE catalog_name LIKE 'cold%' AND object_type = 'view'
            UNION ALL
            SELECT count(*) FROM hardcharger_rbac.name_holders WHERE catalog_name LIKE 'cold%' AND object_type = 'view'
        """).fetchall()
    print(json.dumps(obj=report, sort_keys=True), flush=True)
    assert counts == [(names,), (names,)]
    # A whole-table pass per chunk would report at least one sequential
    # scan per keyed read on each relation. Initial probes and snapshot
    # refreshes can still require a full scan.
    assert len(stats) == 2
    for _, scans, _, probes in stats:
        assert scans < int(adoption["keyed_reads"]) and probes > 0
