# Distributed TPC-DS comparison coverage

`server/tests/test_cluster_tpcds.py` compares all 99 queries supplied by DuckDB's
`tpcds` extension with single-node execution. This is a correctness suite derived
from TPC-DS, not a certified TPC benchmark or a performance comparison.

## Running it

Build the native server and install the server test dependencies as described in
the main README, then run:

```bash
cd server/tests
HARDCHARGER_TEST_TPCDS_REPORT=/tmp/hardcharger-tpcds/comparison.json \
  .venv/bin/python -m pytest -q -s -n 0 test_cluster_tpcds.py
.venv/bin/python -m pytest -q -n 0 test_cluster_tpcds_oracle.py
```

Use `-k auto` for the 99 default-planning cases, or `-k 'q17 or q39'` to reproduce
specific query failures in both modes. The suite is marked `serial`; run it without
xdist workers. It starts and stops its own two-node TLS cluster and needs no Docker
services. The first run needs access to the signed DuckDB extension repository.
Allow several minutes for data generation and the complete comparison run.

## What it checks

- Generate SF1 once per module: 24 tables, each split into four Parquet files shared
  by both nodes. The coordinator exposes views over those files.
- Use two DuckDB threads and a 2 GB DuckDB memory limit per node, plus a 128 MiB
  cluster stage memory limit. These are execution settings, not total process limits.
- Run each query with `hardcharger.distribution='off'` as the reference, then compare
  with `auto` (racing off, so the plan alone decides): 99 comparisons.
- Place SF1 as a scale factor a thousand times larger would be placed. The planner
  costs a plan in seconds, and at SF1 on two nodes one node is the cheaper plan for
  many of these queries; the test's nodes cost every row and byte a thousand times
  over (a setting of the tests, `PLAN_AS_LARGE` in `cluster_harness.py`), so that the
  plans of large data are the ones compared. The report records the scale. Only a
  server with the tests' hooks reads that setting (the `hardcharger-server-test-hooks`
  target, or a build with `-DHARDCHARGER_TEST_HOOKS=ON`), which no release is: the 62
  queries below are marked `test_hooks` and fail on a build without them.
  With `-m "not test_hooks"` the other 37 run on any build, placed as SF1 is.
- Preserve filters, joins, aggregates, existing sort directions and limits. Append
  all output columns as top-level ordering tie-breakers through DuckDB's SQL AST.
  Queries without an outer ordering receive one. This chooses deterministic rows at
  a LIMIT boundary; it is an intentional adaptation of the extension's queries.
- Compare column names, types, row counts, ordering, NULLs, decimals and other exact
  values. Floating values allow relative tolerance `1e-9` and absolute tolerance
  `1e-10`, with NaN matching NaN. Duplicate column names do not collapse columns.
- Check what ran against `EXPLAIN DISTRIBUTED`. The 62 queries with established SF1
  distributed plans must continue to execute distributed. A query that runs on one node
  and returns the correct answer passes correctness but does not count as distributed
  coverage.
- Use asynchronous statements with a 180-second execution timeout (scaled on
  sanitizer runs), then release each statement and its stages. Preserve the original
  execution error if cleanup also fails.

The JSON summary is updated before each phase and after every case. Its sibling
`comparison-queries/` directory contains original and tested SQL, the full plan,
execution distribution details, and failure documents/server errors when available.
The summary records the DuckDB version and a hash of the extension's query corpus.
Elapsed seconds include harness work and, on the first pass, the reference query;
they must not be used as benchmark timings.

The helper suite independently checks that wrong values, lost/duplicated/reordered
rows, schema changes and decimal differences fail; floating roundoff is allowed;
ordering normalization preserves the tested query semantics; and cleanup errors do
not hide execution errors. Known server defects are ordinary test failures, with
no skip list or `xfail` exemptions.

## Scope

SF1 on two nodes is one useful correctness gate. It does not establish behavior at
larger scales, with skew, across machines, under concurrent load or during failures.
Both sides use the same DuckDB engine, so this is an oracle for distributed planning
and execution, not an independent test of DuckDB's SQL semantics.

The queries `auto` keeps on one node at this scale pass on their answer;
`EXPLAIN DISTRIBUTED` gives each one's reason. The harness sweep
(`test_cluster_suites.py`) runs the same 99 queries, TPC-H and ClickBench on three
nodes with distribution forced.
