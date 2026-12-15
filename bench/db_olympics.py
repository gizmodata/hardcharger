"""Run the eight DB Olympics Parquet regressions from #83. See db-olympics.md."""

import argparse
import csv
import json
import os
import secrets
import socket
import subprocess
import tempfile
import time
from contextlib import contextmanager
from pathlib import Path

import httpx

from regress.client import Session


QUERIES = (43, 89, 90, 113, 156, 194, 318, 319)


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("server", "runner", "repo", "data"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--sf", type=int, required=True)
    parser.add_argument("--queries", type=int, nargs="+", choices=QUERIES, default=QUERIES)
    parser.add_argument("--timeout", type=int, default=12, help="seconds per statement")
    parser.add_argument("--spill-mib", type=int, default=2048)
    parser.add_argument("--stats-files", type=int, default=0, help="maximum_files_for_stats per scan (0 omits it)")
    args = parser.parse_args()
    if min(args.timeout, args.spill_mib, args.sf) < 1 or args.stats_files < 0:
        parser.error(message="expected positive scale and limits and a nonnegative file count")
    return args


@contextmanager
def local_server(*, binary, work, timeout):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    password = secrets.token_urlsafe(nbytes=32)
    env = {"HARDCHARGER_HOST": "127.0.0.1", "HARDCHARGER_PORT": str(object=port), "HARDCHARGER_HEALTH_PORT": "0",
           "HARDCHARGER_ADMIN_USERNAME": "benchmark", "HARDCHARGER_ADMIN_PASSWORD": password,
           "HARDCHARGER_DATABASE": ":memory:", "HARDCHARGER_MEMORY_LIMIT": "6400MiB",
           "HARDCHARGER_INIT_SQL_COMMANDS": "SET threads=4", "HOME": str(object=work)}
    with subprocess.Popen(args=[str(object=binary.resolve())], env=env, cwd=work, stdin=subprocess.DEVNULL,
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) as process:
        try:
            deadline = time.monotonic() + 30
            while process.poll() is None and time.monotonic() < deadline:
                try:
                    session = Session(base_url=f"http://127.0.0.1:{port}", username="benchmark",
                                      password=password, timeout_s=timeout + 10)
                    break
                except httpx.ConnectError:
                    time.sleep(0.1)
            else:
                raise RuntimeError()
            try:
                yield session
            finally:
                session.close()
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()


def prepare(*, session, args):
    session.query(sql="SET threads=4; SET memory_limit='6400MiB'; SET integer_division=true; "
                      "SET parquet_metadata_cache=true; SET hardcharger.distribution='off'; "
                      f"SET max_temp_directory_size='{args.spill_mib}MiB'")
    option = f", maximum_files_for_stats={args.stats_files}" if args.stats_files else ""
    views = []
    for table in sorted(args.data.resolve().iterdir()):
        files = sorted(table.glob(pattern="*.parquet"))
        if files:
            paths = ", ".join("'" + str(object=path).replace("'", "''") + "'" for path in files)
            name = table.name.replace('"', '""')
            views.append(f'CREATE VIEW "{name}" AS SELECT * FROM read_parquet([{paths}]{option})')
    if not views:
        raise ValueError()
    session.query(sql=";".join(views))
    session.headers["Chargewire-Statement-Timeout"] = str(object=args.timeout * 1000)


def run(*, args, work):
    def runner(*command):
        return subprocess.run(args=[args.runner.resolve(), "--repo", args.repo.resolve(), *command],
                              cwd=work, timeout=60, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL, check=False).returncode

    rendered = work / "rendered"
    expected = args.repo.resolve() / "workload" / "results" / f"sf{args.sf}" / "through-2025-Q4"
    if runner("render", "--system", "hardcharger-parquet", "--out", rendered):
        print('{"status":"render_failed"}', flush=True)
        return 1
    with local_server(binary=args.server, work=work, timeout=args.timeout) as session:
        prepare(session=session, args=args)
        failed = False
        for number in args.queries:
            name = f"q{number:03d}"
            result = {"query": number, "sf": args.sf, "stats_files": args.stats_files, "status": "input_failed"}
            try:
                sql = (rendered / f"{name}.sql").read_text(encoding="utf-8")
                reference = expected / f"{name}.csv"
                if not reference.is_file():
                    raise FileNotFoundError()
                result["status"] = "execution_failed"
                start = time.monotonic()
                try:
                    table = session.query(sql=sql, timeout_s=args.timeout + 5)
                finally:
                    result["ms"] = round(number=1000 * (time.monotonic() - start), ndigits=2)
                result["rows"] = table.num_rows
                result["status"] = "check_failed"
                actual = work / f"{name}.csv"
                with actual.open(mode="w", encoding="utf-8", newline="") as output:
                    csv.writer(output).writerows(zip(*(c.to_pylist() for c in table.columns), strict=True))
                if not runner("check", reference, actual):
                    result["status"] = "pass"
            except Exception:
                # A server or checker exception can contain SQL and result values.
                pass
            print(json.dumps(obj=result), flush=True)
            failed |= result["status"] != "pass"
        return int(failed)


def main():
    args = arguments()
    os.environ["no_proxy"] = "127.0.0.1"
    try:
        with tempfile.TemporaryDirectory(prefix="hc-dbo-") as directory:
            return run(args=args, work=Path(directory))
    except Exception:
        print('{"status":"setup_or_shutdown_failed"}', flush=True)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
