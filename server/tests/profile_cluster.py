"""Opt-in local worker traces. See bench/cluster-progress.md. No observer SQL."""

import argparse
from contextlib import ExitStack
import json
import pathlib
import sys
import tempfile
import time

from chargewire_client import TERMINAL, read_table
import cluster_harness as h
from conftest import Launcher
from test_cluster_tpcds import assert_same_result


def statement_sample(document):
    """Project only metrics. Status documents can contain SQL, parameters and paths."""
    dist = document.get("distribution") or {}
    sample = {"state": document["state"], "distribution_state": dist.get("state"),
              "fraction": (document.get("progress") or {}).get("fraction")}
    if document["state"] not in TERMINAL and dist.get("state") == "queued" and dist.get("admission"):
        wait = dist["admission"]
        sample["admission"] = {k: wait[k] for k in ("node", "resource", "slots", "ahead") if k in wait}
    if dist.get("plan") == "race":
        sample["winner"] = dist.get("winner")
    stages = {stage["stage"]: stage for stage in dist.get("stages", [])}
    fields = ("node", "state", "stage", "progress", "rows", "arrow_bytes", "spill_bytes", "read_ms",
              "bytes_sent", "bytes_received", "rows_sent", "rows_received", "duration_ms")
    sample["fragments"] = []
    for fragment in dist.get("fragments", []):
        stage = stages.get(fragment.get("stage", ""), {})
        metrics = {k: fragment[k] for k in fields if k in fragment}
        metrics["attempt"] = fragment.get("attempt", stage.get("attempt", 1))
        metrics["kind"] = stage.get("kind")
        sample["fragments"].append(metrics)
    return sample


def worker_sample(process):
    """CPU seconds include all sessions and background work. Never charge them to one query."""
    cpu = process.cpu_times()
    result = {"cpu_s": cpu.user + cpu.system, "rss_bytes": process.memory_info().rss}
    # macOS psutil enumerates threads by position. Those IDs cannot identify
    # the same thread in successive samples when connections come and go.
    if sys.platform == "linux":
        result["thread_cpu_s"] = {t.id: t.user_time + t.system_time for t in process.threads()}
    return result


def trace(*, sessions, workers, queries, output, interval, timeout=180):
    """One or two small-result statements. Submit the second after the first starts work."""
    started = time.monotonic()
    deadline = started + timeout
    active = {}
    results = {}
    pending = list(queries.items())
    submitted = {}

    def submit():
        label, sql = pending.pop(0)
        headers = {"Prefer": "respond-async", "Chargewire-Statement-Timeout": str(object=timeout * 1000)}
        submitted[label] = time.monotonic() - started
        response = sessions[label].submit(sql=sql, headers=headers)
        if response.status_code not in (200, 201, 202):
            raise RuntimeError(f"{label} submission failed ({response.status_code})")
        active[label] = response.json()["statement_id"]

    def write_frame(statements):
        before = time.monotonic()
        nodes = {name: worker_sample(process=p) for name, p in workers.items()}
        frame = {"elapsed_s": before - started, "nodes": nodes, "statements": statements,
                 "submitted_s": submitted}
        output.write(json.dumps(obj=frame, allow_nan=False) + "\n")

    write_frame(statements={})
    try:
        submit()
        while active:
            tick = time.monotonic()
            if tick > deadline:
                raise TimeoutError("trace deadline exceeded")
            samples = {}
            for label, statement in active.items():
                doc = sessions[label].status(statement_id=statement)
                samples[label] = statement_sample(document=doc)
                samples[label]["observed_s"] = time.monotonic() - started
            write_frame(statements=samples)
            for label, sample in samples.items():
                if sample["state"] in TERMINAL:
                    if sample["state"] != "succeeded":
                        raise RuntimeError(f"{label} ended in {sample['state']}")
                    result = sessions[label].result(statement_id=active[label])
                    if result.status_code != 200:
                        raise RuntimeError(f"{label} result failed ({result.status_code})")
                    results[label] = read_table(content=result.content)
            for label in list(active):
                if label in results:
                    release(session=sessions[label], statement=active.pop(label))
            if pending:
                if not active:
                    raise RuntimeError("first query finished before overlap could be attempted")
                if any(f["state"] == "running" for sample in samples.values() for f in sample["fragments"]):
                    submit()
            if active:
                time.sleep(max(0, tick + interval - time.monotonic()))
    finally:
        for label, statement in active.items():
            release(session=sessions[label], statement=statement)
    return results


def release(*, session, statement):
    response = session.http.delete(url=f"{session.url}/statements/{statement}", headers=session.headers(), timeout=10)
    if response.status_code not in (204, 404):
        raise RuntimeError(f"could not release statement ({response.status_code})")


def summarize(path):
    """Report observed completion order and admission samples without inferring wait duration."""
    finished = {}
    waits = {}
    with path.open(encoding="utf-8") as stream:
        for line in stream:
            frame = json.loads(s=line)
            for label, sample in frame["statements"].items():
                if "admission" in sample:
                    waits[label] = waits.get(label, 0) + 1
                if sample["state"] == "succeeded":
                    finished[label] = round(number=sample["observed_s"] * 1000)
    return {"observed_finish_ms": finished, "admission_samples": waits}


def run(*, launcher, directory, memory, source, interval, sketches):
    import psutil

    data = h.tpch_data(scale=1, files=32)
    cluster = h.start_cluster(launcher=launcher, count=3, threads=2, memory=memory)
    h.attach_data(cluster=cluster, data=data, source=source)
    workers = {n.node_name: psutil.Process(pid=n.running.process.pid) for n in cluster.nodes}
    queries = {"q1": data["queries"][1], "q9": data["queries"][9],
               "scan": "SELECT sum(length(sha256(l_orderkey::VARCHAR))) AS n FROM lineitem"}
    with ExitStack() as stack:
        sessions = {}
        expected = {}
        for label, sql in queries.items():
            session = cluster.coordinator.running.admin()
            stack.callback(session.client.close)
            stack.callback(session.close)
            session.execute(sql="SET hardcharger.distribution='off'")
            expected[label], _, _ = h.run(session=session, sql=sql)
            session.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1")
            sessions[label] = session
        cases = [("q1",), ("q9",), ("scan", "q1")]
        if sketches != "background":
            # Run the pair before any other distributed Q1. The wait control
            # includes the second sketch's cost in the measured statement.
            q1 = sessions["q1"]
            q1.execute(sql="SET hardcharger.ndv_background=false")
            prime = queries["q1"] if sketches == "both" else "SELECT l_returnflag, count(*) FROM lineitem GROUP BY 1"
            started = time.monotonic()
            plan = h.explain(session=q1, sql=prime)
            print("Sketch preparation (ms)", round(number=(time.monotonic() - started) * 1000))
            if "l_returnflag (3, exact)" not in plan.get("placement", ""):
                raise RuntimeError("could not prime the return flag sketch")
            if sketches == "both" and "l_linestatus (2, exact)" not in plan["placement"]:
                raise RuntimeError("could not prime the line status sketch")
            if sketches != "wait":
                q1.execute(sql="RESET hardcharger.ndv_background")
            cases.reverse()
        for labels in cases:
            path = directory / ("-".join(labels) + ".jsonl")
            with path.open(mode="x", encoding="utf-8") as output:
                results = trace(sessions=sessions, workers=workers, queries={k: queries[k] for k in labels},
                                output=output, interval=interval)
            for label in labels:
                assert_same_result(expected=expected[label], actual=results[label])
            print(f"{path.name} matched one node {summarize(path=path)}")
            if sketches == "wait" and len(labels) == 2:
                sessions["q1"].execute(sql="RESET hardcharger.ndv_background")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=pathlib.Path, required=True, help="new directory for JSONL traces")
    parser.add_argument("--memory", default="2GiB")
    parser.add_argument("--source", choices=["parquet", "lake"], default="parquet")
    parser.add_argument("--interval-ms", type=int, default=20)
    parser.add_argument("--sketches", choices=["background", "one", "both", "wait"], default="background",
                        help="initial Q1 sketch coverage or wait for the missing key during Q1")
    args = parser.parse_args()
    if args.interval_ms < 10:
        parser.error(message="sample interval must be at least 10 ms")
    args.out.mkdir(mode=0o700)
    metadata = {"memory": args.memory, "source": args.source, "interval_ms": args.interval_ms,
                "sketches": args.sketches, "nodes": 3, "threads": 2, "sf": 1, "distribution": "force"}
    (args.out / "run.json").write_text(data=json.dumps(obj=metadata) + "\n", encoding="utf-8")
    with tempfile.TemporaryDirectory() as tmp:
        launcher = Launcher(tmp_path=pathlib.Path(tmp))
        try:
            run(launcher=launcher, directory=args.out, memory=args.memory, source=args.source,
                interval=args.interval_ms / 1000, sketches=args.sketches)
        finally:
            launcher.stop_all()


if __name__ == "__main__":
    main()
