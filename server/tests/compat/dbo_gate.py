"""The `dbo` step of single_node_gate.py: the DB Olympics workload (dbolympics.com, the benchmark
Hardcharger 2.14.0 won with one node and default settings) at SF1, baseline against candidate.

Both servers are started the way the DB Olympics entry starts them (systems/hardcharger/start:
--memory-limit at 80% of the configuration's memory, SET threads in --init-sql-commands, no other
setting), get the entry's session settings, its schema, and the five-period load (COPY ... FROM
parquet, one table after the other, as the runner does); then every query runs on both, alternately
(the order flips each round), --dbo-rounds times after a warm-up round.

Fails when
  - a query errors on the candidate but not on the baseline, or its rows differ from the
    baseline's (as a multiset, floats to 9 significant digits): the candidate must stay 409/409
    wherever the baseline is;
  - a query's median is over --dbo-query-limit (1.10) times the baseline's AND over
    --dbo-floor-ms (20 ms) slower; a query over the limit is re-run --dbo-confirm (9) more rounds,
    alternately, and fails only if it is still over (one noisy round never fails the gate);
  - the total of medians is over --dbo-total-limit (1.03) times the baseline's;
  - the five loads together take over --dbo-load-limit (1.15) times the baseline's.

--dbo is a directory made by prepare_dbo.sh (the queries and schema rendered for systems/hardcharger
by dbolympics' own `dbo-bench render`, and data/sf1 from its generator), so CI can cache it by the
dbolympics commit.

Planted-regression proof (run once per change to this step): a candidate built with a 50 ms sleep
in Session::Execute for statements that contain one query's text fails the step on that query and
on nothing else; see the patch's notes.
"""
from __future__ import annotations

import collections
import json
import math
import pathlib
import statistics
import tempfile
import time

PERIODS = ["2024-and-earlier", "2025-Q1", "2025-Q2", "2025-Q3", "2025-Q4"]


def _settings(root: pathlib.Path, threads: int, memory_mb: int) -> list[str]:
    out = []
    for line in (root / "rendered" / "settings.sql").read_text().splitlines():
        line = line.strip().rstrip(";")
        if line:
            out.append(line.replace("{threads}", str(threads)).replace("{memory_mb%80}", str(memory_mb * 80 // 100)))
    return out


def _schema(root: pathlib.Path) -> list[tuple[str, str]]:
    import re
    stmts = [s.strip() for s in (root / "rendered" / "schema.sql").read_text().split(";\n\n") if s.strip()]
    return [(re.match(r'CREATE TABLE "?([A-Za-z0-9_]+)"?', s).group(1), s) for s in stmts]


def _canonical(table) -> collections.Counter:
    def cell(v):
        if isinstance(v, float):
            if math.isnan(v):
                return "nan"
            return f"{v:.9g}"
        return repr(v)
    cols = [c.to_pylist() for c in table.columns]
    return collections.Counter(tuple(cell(col[i]) for col in cols) for i in range(table.num_rows))


def step_dbo(Server, some_free_port, baseline, candidate, out: pathlib.Path, root: pathlib.Path, *, threads=8, memory_gb=16,
             rounds=3, confirm=9, query_limit=1.10, floor_ms=20.0, total_limit=1.03, load_limit=1.15) -> list[str]:
    import pyarrow.parquet as pq

    memory_mb = memory_gb << 10
    queries = {p.stem: p.read_text() for p in sorted((root / "rendered").glob("q*.sql"))}
    if len(queries) < 400:
        return [f"dbo: {root}/rendered has {len(queries)} queries, expected 409 (run prepare_dbo.sh)"]
    schema = _schema(root)
    data = root / "data" / "sf1"
    servers = {}
    for label, build in (("baseline", baseline), ("candidate", candidate)):
        cwd = pathlib.Path(tempfile.mkdtemp(dir=out, prefix=f"dbo-{label}-"))
        port = some_free_port()
        servers[label] = Server(build, cwd, f"dbo-{label}", ["--port", str(port), "--health-port", "0", "--database", str(cwd / "dbo.duckdb"),
                                                             "--memory-limit", f"{memory_mb * 80 // 100}MiB",
                                                             "--init-sql-commands", f"SET threads = {threads}", "--session-idle-timeout", "0"], port=port)
    problems: list[str] = []
    report = {"loads": {}, "medians": {}, "errors": {}, "wrong": [], "confirm": {}}
    try:
        for label, server in servers.items():
            for s in _settings(root, threads, memory_mb):
                server.session.execute(sql=s)
            for _, ddl in schema:
                server.session.execute(sql=ddl)
        load = {"baseline": 0.0, "candidate": 0.0}
        for period in PERIODS:
            for table, _ in schema:
                f = data / table / f"{period}.parquet"
                if pq.ParquetFile(f).metadata.num_rows == 0:
                    continue
                for label in (servers if period != PERIODS[2] else reversed(list(servers))):
                    began = time.perf_counter()
                    servers[label].session.execute(sql=f"COPY {table} FROM '{f}' (FORMAT parquet)")
                    load[label] += time.perf_counter() - began
        report["loads"] = load

        def run(label, qid):
            sql = queries[qid]
            began = time.perf_counter()
            try:
                t = servers[label].session.query(sql=sql)
            except AssertionError as e:
                return None, str(e)[:300], time.perf_counter() - began
            return t, None, time.perf_counter() - began

        times = {"baseline": collections.defaultdict(list), "candidate": collections.defaultdict(list)}
        order = list(servers)
        for qid in queries:  # warm-up round, and the result check
            res = {}
            for label in order:
                res[label] = run(label, qid)
            (bt, berr, _), (ct, cerr, _) = res["baseline"], res["candidate"]
            if cerr and not berr:
                report["errors"][qid] = cerr
                problems.append(f"dbo: {qid} fails on the candidate only: {cerr}")
            elif bt is not None and ct is not None and _canonical(bt) != _canonical(ct):
                report["wrong"].append(qid)
                problems.append(f"dbo: {qid} returns different rows on the candidate")
        for r in range(rounds):
            for qid in queries:
                for label in (order if r % 2 == 0 else order[::-1]):
                    _, err, dt = run(label, qid)
                    if err is None:
                        times[label][qid].append(dt)
        med = {label: {q: statistics.median(v) for q, v in t.items()} for label, t in times.items()}
        over = [q for q in med["baseline"] if q in med["candidate"]
                and med["candidate"][q] > query_limit * med["baseline"][q]
                and (med["candidate"][q] - med["baseline"][q]) * 1000 > floor_ms]
        for qid in over:  # confirm: more alternating rounds before calling it a regression
            for r in range(confirm):
                for label in (order if r % 2 == 0 else order[::-1]):
                    _, err, dt = run(label, qid)
                    if err is None:
                        times[label][qid].append(dt)
            b, c = statistics.median(times["baseline"][qid]), statistics.median(times["candidate"][qid])
            med["baseline"][qid], med["candidate"][qid] = b, c
            report["confirm"][qid] = {"baseline": b, "candidate": c}
            if c > query_limit * b and (c - b) * 1000 > floor_ms:
                problems.append(f"dbo: {qid} {c * 1000:.1f} ms against {b * 1000:.1f} ms ({c / b:.2f}x, limit {query_limit}x and +{floor_ms:.0f} ms)")
        report["medians"] = med
        common = [q for q in med["baseline"] if q in med["candidate"]]
        tb, tc = sum(med["baseline"][q] for q in common), sum(med["candidate"][q] for q in common)
        gm = math.exp(sum(math.log((med["candidate"][q] + 0.01) / (med["baseline"][q] + 0.01)) for q in common) / len(common))
        report["total"] = {"baseline": tb, "candidate": tc, "ratio": tc / tb, "geomean_ratio_t_plus_10ms": gm, "queries": len(common)}
        print(f"dbo: {len(common)} queries, total {tb:.3f} s -> {tc:.3f} s ({tc / tb:.3f}x), geomean(t+10ms) ratio {gm:.3f}, "
              f"loads {load['baseline']:.2f} s -> {load['candidate']:.2f} s")
        if tc > total_limit * tb:
            problems.append(f"dbo: total {tc:.3f} s against {tb:.3f} s ({tc / tb:.3f}x, limit {total_limit}x)")
        if load["candidate"] > load_limit * load["baseline"]:
            problems.append(f"dbo: loads {load['candidate']:.2f} s against {load['baseline']:.2f} s (limit {load_limit}x)")
    finally:
        for server in servers.values():
            server.stop()
        (out / "dbo.json").write_text(json.dumps(report, indent=1, default=str))
    return problems
