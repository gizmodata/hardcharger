# DB Olympics Parquet probe

Run this local check for [#83](https://github.com/gizmodata/hardcharger/issues/83)
from the Hardcharger root using Python 3.12+ with `httpx` and `pyarrow`.
Use a trusted DB Olympics checkout, its built `dbo-bench` runner, and a full
local scale directory with one subdirectory of Parquet files per table.
The example runs Q043, Q089, Q090, Q113, Q156, Q194, Q318 and Q319.

```sh
python bench/db_olympics.py \
  --server server/build/hardcharger-server \
  --repo ../dbo-bench/dbolympics \
  --runner ../dbo-bench/dbolympics/target/release/dbo-bench \
  --data /data/sf10 --sf 10 --stats-files=5
```

Pass `--queries 43 89` for a subset. Omit `--stats-files` for the normal
reader. The option requests merged footer statistics for every view at or
below the file count. Compare both settings separately. Q043 can time out
without statistics at SF10, while Q194 can exhaust 2 GiB of spill space
with them at SF100.

Each invocation starts a temporary single-node server with four threads,
6,400 MiB of DuckDB memory, integer division and Parquet metadata caching.
Use `--timeout 12` and `--spill-mib 2048` to specify the default limits.
The runner renders the `hardcharger-parquet` dialect. Each JSON line reports
the time through fetching the Arrow result, excluding setup and checking.
The probe checks those same rows with `dbo-bench check` against
`workload/results/sf<SF>/through-2025-Q4` and exits nonzero on any failure.
It discards the temporary CSV files and suppresses raw runner and server output.
