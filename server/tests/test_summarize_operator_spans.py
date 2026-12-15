"""Synthetic DuckDB profiles only. No cluster or server required."""

import json
from pathlib import Path
import subprocess
import sys

from summarize_operator_spans import summarize


def record(*, node="node-1", stage="A", attempt=1, start=None, query=1, **profile):
    return json.dumps(obj={"query": query, "node": node, "stage": stage, "attempt": attempt,
                          "start_us": start, "profile": profile})


def test_worker_distribution_keeps_duplicate_operator_positions_and_integer_totals():
    start = 1_800_000_000_000_000
    lines = []
    for i in range(16):
        duration = 9000 if i == 15 else 1000
        scan = {"type": "TABLE_SCAN", "first_start_us": start + 100, "last_end_us": start + 100 + duration,
                "timing": 2 * duration / 1e6, "rows_scanned": 1000, "bytes_scanned": 2**32,
                "intermediate_rows": 20, "intermediate_size_bytes": 80}
        lines.append(record(node=f"node-{i}", start=start, operator=[
            {"type": "HASH_JOIN", "timing": 0.001, "children": [scan, {"type": "TABLE_SCAN", "timing": 0.0}]}]))
    stage = summarize(lines=lines)["queries"][0]["stages"][0]
    assert stage["nodes"] == 16
    assert stage["start_ms"] == 0 and stage["end_ms"] == 9.1
    join, first, second = stage["operators"]
    assert join["type"] == "HASH_JOIN"
    assert first["position"] == "0.0" and second["position"] == "0.1"
    assert first["span_ms"] == {"n": 16, "min": 1, "median": 1, "max": 9, "sum": 24, "spread": 8,
                                "max_node": "node-15", "outliers": ["node-15"]}
    assert first["cpu_ms"]["max"] == 18 and first["cpu_ms"]["sum"] == 48
    assert first["rows_scanned"] == 16000 and first["bytes_scanned"] == 2**36
    assert first["intermediate_rows"] == 320 and first["intermediate_size_bytes"] == 1280
    assert first["start_ms"] == 0.1 and first["end_ms"] == 9.1
    assert second["span_ms"] is None and second["cpu_ms"]["max"] == 0
    assert "rows_scanned" not in second
    assert stage["cpu_ms"]["sum"] == 64


def test_stage_order_uses_absolute_times_and_preserves_retries_and_gaps():
    def fragment(*, stage, attempt, start, end):
        return record(stage=stage, attempt=attempt, operator=[
            {"type": "FILTER", "first_start_us": start, "last_end_us": end, "timing": 0.002}])

    lines = [fragment(stage="B", attempt=2, start=9000, end=10000),
             fragment(stage="B", attempt=1, start=3000, end=5000),
             fragment(stage="A", attempt=1, start=1000, end=6000),
             fragment(stage="A", attempt=1, start=7000, end=8000),
             record(query=2, operator=[{"type": "WINDOW", "last_end_us": 12000}])]
    first, second = summarize(lines=lines)["queries"]
    a, b, retry = first["stages"]
    assert a["stage"] == "A" and a["nodes"] == 1
    assert a["operators"][0]["span_ms"]["max"] == 7 and a["cpu_ms"]["sum"] == 4
    assert b["attempt"] == 1 and b["gap_ms"] == -5
    assert retry["attempt"] == 2 and retry["gap_ms"] == 1
    assert second["stages"][0]["span_ms"] is None
    assert second["stages"][0]["end_ms"] is None


def test_only_approved_labels_and_metrics_survive():
    lines = [record(node="private/worker", stage="private-stage", attempt="private-attempt",
                    operator=[{"name": "private-name", "type": "PRIVATE", "extra_info": {"filter": "private-sql"},
                               "rows_scanned": "private-path", "timing": False}])]
    row = json.loads(s=lines[0])
    row["profile"]["query"] = {"sql": "private-query", "cpu_time": 0.012, "total_time": 0.005,
                               "total_bytes_scanned": 64}
    row["profile"]["io"] = {"total_bytes_read": 128, "path": "private-object"}
    report = summarize(lines=[json.dumps(obj=row)])
    assert "private" not in json.dumps(obj=report).lower()
    stage = report["queries"][0]["stages"][0]
    assert stage["operators"][0]["type"] == "OTHER"
    assert stage["operators"][0]["cpu_ms"] is None
    assert stage["cpu_ms"]["max_node"] == "anonymous-node-1"
    assert stage["cpu_ms"]["max"] == 12 and stage["bytes_scanned"] == 64
    assert stage["statement_ms"]["max"] == 5 and stage["bytes_read"] == 128


def test_cli_reports_bad_line_without_input_or_path(tmp_path):
    script = Path(__file__).with_name(name="summarize_operator_spans.py")
    data = record(operator=[])
    valid = subprocess.run(args=[sys.executable, str(object=script)], input=data, text=True,
                           capture_output=True, timeout=10, check=True)
    assert json.loads(s=valid.stdout) == summarize(lines=[data])
    source = tmp_path / "private-path"
    source.write_text(data=data + "\nprivate-text\n", encoding="utf-8")
    bad = subprocess.run(args=[sys.executable, str(object=script), str(object=source)], capture_output=True,
                         text=True, timeout=10)
    assert bad.returncode != 0 and not bad.stdout
    assert bad.stderr.strip() == "Invalid profile record on line 2"
