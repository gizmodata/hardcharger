# Tracing distributed admission and worker activity

Run this diagnostic on a development host with the server test environment
and the optional `psutil` dependency pinned in `bench/regress/requirements.txt`.
From `server/tests`, point `HARDCHARGER_TEST_BINARY` at the server under test.
Use a new output directory each time. The harness starts three local servers
with two engine threads each and reuses the SF1 fixture from the cluster tests.

```sh
python profile_cluster.py --out trace-default --source parquet
python profile_cluster.py --out trace-partial --source lake --sketches one
python profile_cluster.py --out trace-complete --source lake --sketches both
python profile_cluster.py --out trace-wait --source lake --sketches wait
python profile_cluster.py --out trace-low --source lake --sketches both --memory 512MiB
```

The harness checks Q1, Q9 and a CPU-heavy scan against single-node results.
For the pair it submits Q1 in a second session once a scan fragment reports
running. The scan hashes order keys on SF1 line items. It is a short local
reproducer for scheduling behavior. The trillion-row cloud test is separate.
This diagnostic forces distribution and disables racing. Input and OS caches
can be warm because the single-node reference runs first.

By default the pair runs last, so the background statistics available to
the planner can vary. The other three modes run the pair first. An EXPLAIN
prepares the specified statistics before the pair, with preparation time
reported separately. Inspect the final Q1 fragments for a gather alone
versus an exchange followed by a gather.

| Sketch mode | Statistics available when Q1 starts | Behavior |
| --- | --- | --- |
| `one` | Return flag | Plan while line status statistics are collected in the background. |
| `both` | Return flag and line status | Plan using both sketches. |
| `wait` | Return flag | Set `hardcharger.ndv_background=false` just for the paired Q1. Time includes collecting the second sketch. |

To test a very different group count with the same first sketch, run
the following in a fresh cluster after preparing only the return flag.
Check both the full result and a top ten with `ORDER BY t DESC, l_orderkey,
l_returnflag LIMIT 10`. Compare with the same queries after completing
both sketches. The full result contains about two million groups at SF1.

```sql
SELECT l_returnflag, l_orderkey, count(*) AS n, sum(l_extendedprice) AS t
FROM lineitem
GROUP BY l_returnflag, l_orderkey
ORDER BY l_returnflag, l_orderkey;
```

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

## Profiling repeated scans

From `server/tests`, run the following with an unsanitized server and a new
output filename. Allow about 2 GiB of temporary disk space for the default data.

```sh
HARDCHARGER_TEST_BINARY=../build/hardcharger-server \
  .venv/bin/python profile_scan_memory.py --out scan-memory.jsonl \
  --rows 72000000 --threads 2 --limit-mib 512
```

The script starts two fresh three-node clusters in sequence. Each scans the
same local Parquet files three times and checks the count and checksum against
a separate server. The first cluster caches files and disables caching after
the third scan. The second starts with caching disabled. DuckDB usually
bypasses its cache for local files, so both clusters enable local caching
eligibility and use the remote maximum block size. These temporary settings
apply only to the test servers. OS file caches can be warm in both runs.

Group the JSON lines by `cache_at_start` and `node`. Compare `idle`, `scan`
and `finished` across iterations. `steady` follows two seconds of inactivity.
`cache_off` follows two more seconds with the external cache disabled. The
script samples each node in turn using an observer session. A scan can peak
between samples. Linux records the lifetime RSS peak plus anonymous and
file-backed RSS where available. macOS records current and lifetime peak
physical footprint separately because resident pages can outlive allocations.

One macOS arm64 run with the command above gave the following values for
node C, in MiB. DuckDB's share of the 512 MiB node budget was 448 MiB.

| Sample | Process RSS | Physical footprint | DuckDB total | External file cache |
| --- | ---: | ---: | ---: | ---: |
| Cache enabled, steady | 697 | 661 | 424 | 424 |
| Same process, cache disabled | 478 | 441 | <1 | 0 |
| Fresh process, cache disabled from startup, steady | 119 | 82 | <1 | 0 |

The external file cache and extension tags are part of DuckDB's total.
During a scan the tags can change between reads. `rss_minus_engine_bytes`
subtracts the engine charge from the same sample's RSS. It includes the
process baseline and can include buffers outside DuckDB, allocator retention
and differences in OS accounting. In this run eviction cleared the cache
charge while the warmed process still held more resident memory than the
fresh process. These counters alone cannot identify a leak, measure allocator
retention precisely or explain a particular Linux or S3 workload.
