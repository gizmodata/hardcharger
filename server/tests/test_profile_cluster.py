"""Contract of the opt-in benchmark trace. No cluster or psutil needed."""

import json

from profile_cluster import statement_sample, summarize


def test_distributed_admission_is_distinct_from_client_and_fragment_state():
    wait = {"resource": "memory", "node": "node-b", "slots": 3, "ahead": 0}
    doc = {"state": "running", "distribution": {"state": "queued", "admission": wait}}
    sample = statement_sample(document=doc)
    assert sample["admission"] == wait and sample["state"] == "running"
    doc["state"] = "cancelled"
    assert "admission" not in statement_sample(document=doc)
    race = {"state": "running", "distribution": {"plan": "race", "state": "running",
            "fragments": [{"state": "queued", "node": "node-b"}]}}
    assert "admission" not in statement_sample(document=race)


def test_trace_omits_sql_parameters_paths_and_errors_and_preserves_attempt():
    doc = {"state": "running", "sql": "private", "error": "private", "progress": {"fraction": 0.5},
           "distribution": {"internal_sql": ["private"], "stages": [{"stage": "A", "attempt": 2, "kind": "gather"}],
                            "fragments": [{"node": "node-c", "stage": "A", "parameters": ["private"],
                                           "file": "private", "sql": "private", "rows": 10},
                                          {"stage": "A", "attempt": 1, "error": "private", "bytes_sent": 4}]}}
    sample = statement_sample(document=doc)
    assert "private" not in json.dumps(obj=sample)
    assert sample["fraction"] == 0.5
    assert sample["fragments"] == [{"node": "node-c", "stage": "A", "rows": 10, "attempt": 2, "kind": "gather"},
                                   {"stage": "A", "attempt": 1, "kind": "gather", "bytes_sent": 4}]


def test_trace_summary_counts_samples_without_assuming_a_fixed_poll_period(tmp_path):
    path = tmp_path / "trace.jsonl"
    frames = [{"q1": {"state": "running", "admission": {"resource": "memory"}, "observed_s": 0.02}},
              {"scan": {"state": "succeeded", "observed_s": 0.143}},
              {"q1": {"state": "succeeded", "observed_s": 0.231}}]
    path.write_text(data="".join(json.dumps(obj={"statements": sample}) + "\n" for sample in frames))
    assert summarize(path=path) == {"admission_samples": {"q1": 1}, "observed_finish_ms": {"scan": 143, "q1": 231}}
