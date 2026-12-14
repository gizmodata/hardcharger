"""Progress in a second session while a sort is spilling (engine #18)."""

import time
from concurrent.futures import ThreadPoolExecutor

import pytest

pytestmark = [pytest.mark.serial, pytest.mark.native_speed]


def test_short_scan_finishes_while_another_session_spills(launcher, tmp_path):
    server = launcher.start(args=["--memory-limit", "192MiB"])
    sort = server.admin()
    probe = server.admin()
    directory = tmp_path / "spill"
    directory.mkdir()
    path = directory.as_posix().replace("'", "''")
    sort.execute(sql=f"SET temp_directory = '{path}'")
    sort.execute(sql="SET threads = 4")
    sort.execute(sql="SET max_execution_time = 90000")
    probe.execute(sql="SET max_execution_time = 30000")
    count = 12_000_000
    sql = f"""SELECT sum(i) AS sum_ids, sum(rn) AS sum_ranks FROM (
        SELECT i, row_number() OVER (ORDER BY hash(i), i) AS rn FROM range({count}) t(i)
    )"""
    with ThreadPoolExecutor(max_workers=1) as pool:
        start = time.monotonic()
        task = pool.submit(sort.query, sql=sql)
        observed = False
        while not task.done():
            active = time.monotonic()
            row = probe.rows(
                sql="""SELECT (SELECT sum(i) FROM range(250000) AS t(i)) AS answer,
                              sum(memory_usage_bytes) AS tracked, sum(temporary_storage_bytes) AS spilled
                       FROM duckdb_memory()"""
            )[0]
            elapsed = time.monotonic() - active
            assert row["answer"] == 249999 * 250000 // 2
            if row["spilled"] > 0 and not task.done():
                observed = True
                print(f"short scan {elapsed:.3f}s, tracked {row['tracked']}, spill {row['spilled']}")
                break
            time.sleep(0.01)
        result = task.result(timeout=100).to_pylist()[0]
        assert observed, "no short scan finished during the external sort's spill"
        assert result["sum_ids"] == count * (count - 1) // 2
        assert result["sum_ranks"] == count * (count + 1) // 2
        print(f"external sort {time.monotonic() - start:.3f}s")
