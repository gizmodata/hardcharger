# Tracing distributed admission and worker activity

Run this diagnostic on a development host with the server test environment
and the optional `psutil` dependency pinned in `bench/regress/requirements.txt`.
From `server/tests`, point `HARDCHARGER_TEST_BINARY` at the server under test.
Use a new output directory each time. The harness starts three local servers
with two engine threads each and reuses the SF1 fixture from the cluster tests.

```sh
python profile_cluster.py --out trace-default --source parquet
python profile_cluster.py --out trace-partial --source lake --prime-one-key
python profile_cluster.py --out trace-low --source lake --prime-one-key --memory 512MiB
```

The harness checks Q1, Q9 and a CPU-heavy scan against single-node results.
For the pair it submits Q1 in a second session once a scan fragment reports
running. The scan hashes order keys on SF1 line items. It is a short local
reproducer for scheduling behavior. The trillion-row cloud test is separate.
This diagnostic forces distribution and disables racing. Input and OS caches
can be warm because the single-node reference runs first.

By default the pair runs last, so the background statistics available to
the planner can vary. With `--prime-one-key`, an EXPLAIN first obtains the
return flag sketch synchronously. The pair runs before any other distributed
Q1, while the line status sketch is missing. This reproduces a change of
plan that can otherwise depend on timing. Inspect the final Q1 fragments
for a gather alone versus an exchange followed by a gather.

## Reading a trace

- `run.json` records configuration. Each JSONL file starts with a process
  baseline, followed by one frame per poll. The default interval is 20 ms.
  The summary times are observations since the start of each file, including
  submission and polling delays. Two completions in one poll are unresolved.
- A statement can report `running` while `distribution_state` is `queued`.
  Check the `admission` object for node, resource, requested slots and number
  ahead. A queued fragment alone does not imply a queued statement. A missing
  sample cannot rule out a shorter wait between polls.
- Distinguish attempts and stages when comparing fragment counters. Workers
  can finish between samples. Missing progress or exchange counters are
  unknown. A running fragment alone does not establish useful progress.
- Divide the change in a node's `cpu_s` by the change in `elapsed_s` to get
  mean busy cores. RSS and CPU cover the whole server, including unrelated
  work. Linux also records cumulative CPU seconds by thread. Match only
  threads present in both frames. macOS thread enumeration lacks stable
  IDs here, so the trace omits thread counters on that platform.
- Status and process samples are sequential. Use the actual timestamps and
  repeat runs. Keep these traces separate from headline benchmark timings.
  Trace files exclude SQL, bound values, data paths and server error text.
