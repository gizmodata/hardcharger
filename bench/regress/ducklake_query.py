"""Time one DuckDB benchmark query on an existing lake and checksum its result.

Run once per cold engine start, or use --repetitions for warm trials on the same
connection. Both backends must be attached read-only to the same snapshot.
--init-sql is a local file for standalone DuckDB. Configure Hardcharger nodes'
init SQL at startup and pass the coordinator URL. The process prints one JSON
record per completed trial. See --help for the environment and options.
"""

import argparse
from contextlib import closing
import datetime
import decimal
import hashlib
import io
import json
import os
from pathlib import Path
import time

import duckdb
import httpx
import pyarrow.ipc as ipc

from client import Session


def checksums(table):
    """Preserve duplicates and record both row orders. Round floats to nine significant digits."""
    def encode(value):
        if isinstance(value, float):
            return format(value, ".9g")
        if isinstance(value, decimal.Decimal):
            return format(value, "f")
        if isinstance(value, (datetime.date, datetime.time)):
            return value.isoformat()
        return value

    rows = [json.dumps([encode(value) for value in row], ensure_ascii=False, separators=(",", ":"))
            for row in zip(*(column.to_pylist() for column in table.columns), strict=True)]
    return {
        "sha256": hashlib.sha256("\n".join(sorted(rows)).encode()).hexdigest(),
        "ordered_sha256": hashlib.sha256("\n".join(rows).encode()).hexdigest(),
    }


def cluster_query(session, sql, timeout):
    response = session.http.post(url=f"{session.url}/statements",
                                 headers={**session.headers, "Prefer": "respond-async",
                                          "Chargewire-Statement-Timeout": str(timeout * 1000)},
                                 json={"sql": sql})
    response.raise_for_status()
    statement = response.json()["statement_id"]
    try:
        document = session._wait_done(statement_id=statement, timeout_s=timeout + 30)
        if document["state"] != "succeeded":
            error = document.get("error") or {}
            raise RuntimeError(f"statement {statement} {document['state']} ({error.get('code', 'unknown')})")
        result = session.http.get(url=f"{session.url}/statements/{statement}/result", headers=session.headers)
        result.raise_for_status()
        table = ipc.open_stream(source=io.BytesIO(initial_bytes=result.content)).read_all()
        distribution = document.get("distribution") or {}
        nodes = sorted({f["node"] for f in distribution.get("fragments", []) if f.get("node")})
        return table, {"plan": distribution.get("plan"), "winner": distribution.get("winner"), "nodes": nodes}
    finally:
        # Closing the session also releases its statements if the transport failed.
        try:
            session.http.delete(url=f"{session.url}/statements/{statement}", headers=session.headers)
        except httpx.HTTPError:
            pass


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--backend", choices=("duckdb", "hardcharger"), required=True)
    parser.add_argument("--suite", choices=("tpch", "tpcds"), default="tpch")
    parser.add_argument("--query", type=int, required=True)
    parser.add_argument("--repetitions", type=int, default=1)
    parser.add_argument("--init-sql", type=Path, help="private SQL file that attaches the lake and selects its schema")
    parser.add_argument("--url", default="http://127.0.0.1:11443", help="Hardcharger coordinator")
    parser.add_argument("--username", default="hardcharger", help="password is read from HARDCHARGER_PASSWORD")
    parser.add_argument("--distribution", choices=("auto", "off", "force", "cluster"), default="auto")
    parser.add_argument("--race-delay-ms", type=int)
    parser.add_argument("--timeout", type=int, default=900, help="Hardcharger statement deadline in seconds")
    args = parser.parse_args()
    if not 1 <= args.query <= (22 if args.suite == "tpch" else 99) or args.repetitions < 1 or args.timeout < 1:
        parser.error("invalid query number, repetition count or timeout")
    if args.backend == "duckdb" and args.init_sql is None:
        parser.error("standalone DuckDB needs --init-sql")

    with closing(duckdb.connect()) as source:
        source.execute(query=f"INSTALL {args.suite}")
        source.execute(query=f"LOAD {args.suite}")
        sql = source.execute(query=f"SELECT query FROM {args.suite}_queries() WHERE query_nr = ?",
                             parameters=[args.query]).fetchone()[0]
    sql_hash = hashlib.sha256(sql.encode()).hexdigest()
    if args.backend == "duckdb":
        session = duckdb.connect()
        try:
            session.execute(query=args.init_sql.read_text())
        except duckdb.Error:
            session.close()
            raise SystemExit("DuckDB initialization failed. Check the local init SQL and extension installation.") from None
    else:
        session = Session(base_url=args.url, username=args.username, password=os.environ["HARDCHARGER_PASSWORD"],
                          timeout_s=args.timeout + 30)
    with closing(session):
        if args.backend == "hardcharger":
            session.query(sql=f"SET hardcharger.distribution='{args.distribution}'")
            if args.race_delay_ms is not None:
                session.query(sql=f"SET hardcharger.race_delay_ms={args.race_delay_ms}")
        for repetition in range(1, args.repetitions + 1):
            started = time.perf_counter()
            if args.backend == "duckdb":
                table = session.execute(query=sql).to_arrow_table()
                execution = {}
            else:
                table, execution = cluster_query(session=session, sql=sql, timeout=args.timeout)
            elapsed = time.perf_counter() - started
            print(json.dumps({"suite": args.suite, "query": args.query, "sql_sha256": sql_hash,
                              "backend": args.backend, "repetition": repetition, "seconds": elapsed,
                              "rows": table.num_rows, "columns": table.column_names,
                              "types": [str(field.type) for field in table.schema], **checksums(table),
                              **execution}), flush=True)


if __name__ == "__main__":
    main()
