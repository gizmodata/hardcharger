"""Distinct-count sketches for the plan-based planner's estimates (src/cluster_ndv.hpp,
src/plan/estimates.hpp; hardcharger.ndv_estimates).

On the harness's TPC-H SF1 lake (32 files a table) and three nodes:
the sketches' estimates are within their stated error of the exact distinct counts, the union of
per-file sketches equals the whole table's, the Theta intersection estimates the keys two join sides
share, and EXPLAIN DISTRIBUTED shows the estimates the planner used, with answers equal to one node.
Snapshots and access control are in test_cluster_ndv_lake.py (a writable lake and RBAC)."""

import re
import time

import pytest

import cluster_harness as h
from conftest import TIMEOUT_SCALE

pytestmark = [pytest.mark.serial]

# (table, column, exact distinct values at SF1)
KEYS = [("lineitem", "l_orderkey", 1_500_000), ("lineitem", "l_partkey", 200_000), ("lineitem", "l_suppkey", 10_000),
        ("orders", "o_custkey", 99_996), ("orders", "o_orderkey", 1_500_000), ("customer", "c_nationkey", 25),
        ("part", "p_partkey", 200_000), ("partsupp", "ps_suppkey", 10_000), ("lineitem", "l_returnflag", 3)]


@pytest.fixture(scope="module")
def tpch(module_launcher):
    data = h.tpch_data(scale=1, files=32)
    cluster = h.start_cluster(module_launcher, count=3, threads=2, memory="2GiB")
    h.attach_data(cluster, data, "lake")
    session = cluster.coordinator.running.admin()
    session.execute(sql="SET hardcharger.race_delay_ms = -1")
    yield cluster, session
    cluster.stop()


def sketch_sql(table: str, column: str, where: str = "TRUE") -> str:
    hashed = f"hash({column})" if column == "l_returnflag" else f"hash(CAST({column} AS BIGINT))"
    return f"SELECT hardcharger_ndv_sketch({hashed}) AS s FROM lake.main.{table} WHERE {where}"


def test_estimates_are_within_their_error_and_files_merge_to_the_whole(tpch):
    _, session = tpch
    session.execute(sql="SET hardcharger.distribution = 'off'")
    for table, column, exact in KEYS:
        assert session.scalar(sql=f"SELECT count(DISTINCT {column}) FROM lake.main.{table}") == exact
        whole = session.scalar(sql=f"SELECT hardcharger_ndv_estimate(s) FROM ({sketch_sql(table, column)})")
        hashed = f"hash({column})" if column == "l_returnflag" else f"hash(CAST({column} AS BIGINT))"
        by_file = session.scalar(sql=f"SELECT hardcharger_ndv_estimate(hardcharger_ndv_union(s)) FROM ("
                                     f"SELECT hardcharger_ndv_sketch({hashed}) AS s FROM lake.main.{table} GROUP BY filename)")
        files = session.scalar(sql=f"SELECT count(DISTINCT filename) FROM lake.main.{table}")
        # HLL with 2^12 registers: 1.6% relative standard error; two of them is the stated bound.
        bound = 0 if exact <= 4096 else 2 * 1.04 / 64 * exact
        print(table, column, exact, whole, by_file, files)
        assert abs(whole - exact) <= bound, (table, column, whole, exact)
        assert by_file == whole, (table, column, files)  # a union of sketches loses nothing


def test_the_theta_intersection_estimates_shared_keys(tpch):
    _, session = tpch
    session.execute(sql="SET hardcharger.distribution = 'off'")
    cases = [
        # lineitem's part keys against one brand's parts (1 in 25 of them).
        ("lineitem", "l_partkey", "TRUE", "part", "p_partkey", "p_brand = 'Brand#23'"),
        # orders' customers against one nation's customers.
        ("orders", "o_custkey", "TRUE", "customer", "c_custkey", "c_nationkey = 7"),
        # Orders of 1995 against lineitems shipped in 1997: some orders have both.
        ("orders", "o_orderkey", "year(o_orderdate) = 1995", "lineitem", "l_orderkey", "year(l_shipdate) = 1997"),
    ]
    for ta, ca, wa, tb, cb, wb in cases:
        exact = session.scalar(sql=f"SELECT count(*) FROM (SELECT DISTINCT {ca} AS k FROM lake.main.{ta} WHERE {wa} "
                                   f"INTERSECT SELECT DISTINCT {cb} FROM lake.main.{tb} WHERE {wb})")
        estimate = session.scalar(sql=f"SELECT hardcharger_ndv_overlap(({sketch_sql(ta, ca, wa)}), ({sketch_sql(tb, cb, wb)}))")
        small = min(session.scalar(sql=f"SELECT count(DISTINCT {ca}) FROM lake.main.{ta} WHERE {wa}"),
                    session.scalar(sql=f"SELECT count(DISTINCT {cb}) FROM lake.main.{tb} WHERE {wb}"))
        # The sketch keeps p = 4096 / |bigger set| of each set's keys; the intersection's standard
        # error is sqrt(n (1 - p) / p): two of them is the stated bound.
        bigger = max(session.scalar(sql=f"SELECT count(DISTINCT {ca}) FROM lake.main.{ta} WHERE {wa}"),
                     session.scalar(sql=f"SELECT count(DISTINCT {cb}) FROM lake.main.{tb} WHERE {wb}"))
        p = min(1.0, 4096 / bigger)
        bound = 2 * (exact * (1 - p) / p) ** 0.5 + 1
        print(ta, ca, tb, cb, "exact", exact, "estimate", estimate, "bound", bound, "smaller set", small)
        assert abs(estimate - exact) <= bound, (ta, ca, tb, cb, estimate, exact, bound)
        assert estimate <= small


def estimate_lines(placement: str) -> list[str]:
    return [line for line in placement.splitlines() if line.startswith("estimate: ")]


QUERIES = {
    "selective_dimension": "SELECT p_brand, count(*) AS n, sum(l_extendedprice) AS total FROM lineitem JOIN part ON l_partkey = p_partkey "
                           "WHERE p_brand = 'Brand#23' AND p_container = 'MED BOX' GROUP BY p_brand",
    "groups_after_join": "SELECT c_nationkey, count(*) AS n, sum(o_totalprice) AS total FROM orders JOIN customer ON o_custkey = c_custkey "
                         "GROUP BY c_nationkey ORDER BY c_nationkey",
    "three_way": "SELECT n_name, count(*) AS n FROM lineitem JOIN supplier ON l_suppkey = s_suppkey JOIN nation ON s_nationkey = n_nationkey "
                 "GROUP BY n_name ORDER BY n_name",
}


def test_the_planner_uses_the_estimates_and_the_answers_stay_the_one_node_ones(tpch):
    _, session = tpch
    session.execute(sql="SET hardcharger.distribution = 'force'")
    try:
        for name, sql in QUERIES.items():
            # Each pass: check_query below leaves the session in 'auto'.
            session.execute(sql="SET hardcharger.distribution = 'force'")
            session.execute(sql="SET hardcharger.ndv_estimates = false")
            without = h.explain(session, sql)
            session.execute(sql="SET hardcharger.ndv_estimates = true")
            session.execute(sql="SET hardcharger.ndv_background = false")  # the first plan waits for its sketches
            first = h.explain(session, sql)
            again = h.explain(session, sql)  # from the coordinator's store this time
            print(f"== {name}\n-- without\n{without.get('placement')}\n-- with\n{first.get('placement')}")
            assert without.get("planner") == "plan" and first.get("planner") == "plan", (without, first)
            assert not estimate_lines(without.get("placement") or ""), without
            lines = estimate_lines(first.get("placement") or "")
            assert lines and not any("no sketch" in line for line in lines), first.get("placement")
            # The same estimates from the coordinator's store (a filtered side's read says it was cached).
            assert [line for line in estimate_lines(again.get("placement") or "") if not line.startswith("estimate: filtered ")] == \
                [line for line in lines if not line.startswith("estimate: filtered ")]
            case = h.check_query(session, sql)
            assert case["status"] == "pass", case
        session.execute(sql="SET hardcharger.distribution = 'force'")
        # Groups of part's brands after the join: the sketch says 25 brands, exactly, but part's
        # filtered side, read at plan time, holds one (p_brand = 'Brand#23'): one group.
        placement = h.explain(session, QUERIES["selective_dimension"])["placement"]
        assert any(line.startswith("estimate: group by part.p_brand (25, exact), (p_brand: 1 combinations read at plan time): about 1 groups")
                   for line in estimate_lines(placement)), placement
        # A group count from the sketches: 25 nations.
        placement = h.explain(session, QUERIES["groups_after_join"])["placement"]
        assert any("group by customer.c_nationkey (25, exact): about 25 groups" in line for line in estimate_lines(placement)), placement
    finally:
        session.execute(sql="SET hardcharger.ndv_estimates = false")
        session.execute(sql="RESET hardcharger.ndv_background")
        session.execute(sql="SET hardcharger.distribution = 'auto'")


def test_the_estimates_are_on_unless_a_session_turns_them_off(tpch):
    """hardcharger.ndv_estimates is on by default: a session that sets nothing plans with the
    sketches, and one that turns them off plans with DuckDB's estimates."""
    cluster, _ = tpch
    session = cluster.coordinator.running.admin()
    session.execute(sql="SET hardcharger.race_delay_ms = -1")
    session.execute(sql="SET hardcharger.distribution = 'force'")
    session.execute(sql="SET hardcharger.ndv_background = false")  # the plan waits for its sketches
    sql = QUERIES["groups_after_join"]
    placement = h.explain(session, sql).get("placement") or ""
    assert any("group by customer.c_nationkey" in line for line in estimate_lines(placement)), placement
    session.execute(sql="SET hardcharger.ndv_estimates = false")
    assert not estimate_lines(h.explain(session, sql).get("placement") or "")


def test_a_small_filtered_side_is_read_at_plan_time(tpch):
    """Brand#23 AND MED BOX keeps 0.1% of part; DuckDB guesses a fifth of it (or more), and the
    join's estimate follows. Read at plan time as the caller (part is small: under the bound), the
    side's rows and keys are exact and the join's estimate is the true count within the sketches'
    error; a second plan takes them from the store."""
    _, session = tpch
    sql = QUERIES["selective_dimension"]
    session.execute(sql="SET hardcharger.distribution = 'off'")
    parts = session.scalar(sql="SELECT count(*) FROM lake.main.part WHERE p_brand = 'Brand#23' AND p_container = 'MED BOX'")
    joined = session.scalar(sql="SELECT count(*) FROM lake.main.lineitem JOIN lake.main.part ON l_partkey = p_partkey "
                                "WHERE p_brand = 'Brand#23' AND p_container = 'MED BOX'")
    session.execute(sql="SET hardcharger.distribution = 'force'")
    session.execute(sql="SET hardcharger.ndv_estimates = true")
    session.execute(sql="SET hardcharger.ndv_background = false")
    try:
        first = estimate_lines(h.explain(session, sql)["placement"])
        print("\n".join(first), "\ntrue: parts", parts, "joined", joined)
        # Read now, or earlier by another test's plan (the store keeps it for this snapshot and filter).
        assert any(re.fullmatch(r"estimate: filtered part read at plan time as the caller: \d+ files, \d+ bytes, \d+ ms", line) or
                   line == "estimate: filtered part read earlier (cached for this snapshot and filter)" for line in first), first
        assert any(line.startswith(f"estimate: filtered part: {parts} rows (read at plan time, exact;") for line in first), first
        join = [line for line in first if line.startswith("estimate: join ")]
        assert len(join) == 1 and f"{parts} of part.p_partkey after its filters" in join[0], first
        rows = int(re.search(r": about (\d+) rows \(the optimizer said (\d+)\)$", join[0]).group(1))
        said = int(re.search(r"\(the optimizer said (\d+)\)$", join[0]).group(1))
        # lineitem's part keys: 200,000 (HLL, 3.3% at two errors); each part ~30 rows.
        assert abs(rows - joined) <= 0.1 * joined, (rows, joined)
        assert said > 10 * joined, (said, joined)  # what it replaced
        again = estimate_lines(h.explain(session, sql)["placement"])
        assert "estimate: filtered part read earlier (cached for this snapshot and filter)" in again, again
        assert [line for line in again if line.startswith("estimate: join ")] == join
        assert h.check_query(session, sql)["status"] == "pass"
    finally:
        session.execute(sql="SET hardcharger.ndv_estimates = false")
        session.execute(sql="RESET hardcharger.ndv_background")
        session.execute(sql="SET hardcharger.distribution = 'auto'")


def test_a_first_plan_does_not_wait_for_its_sketches(tpch):
    """hardcharger.ndv_background (the default): the first plan of a join on columns not yet
    sketched keeps DuckDB's estimates and says so, in a line per column and in one item of its
    own (`estimates`: what EXPLAIN says would run may change once they are in); the sketches are
    taken behind it (one file at a time, resting between), and a later plan has them, the same
    a waiting plan has, and says nothing of the kind."""
    _, session = tpch
    sql = ("SELECT o_orderpriority, count(*) AS n FROM lineitem JOIN orders ON l_orderkey = o_orderkey "
           "GROUP BY o_orderpriority ORDER BY o_orderpriority")
    provisional = r"provisional: (\d+) columns? (?:is|are) still being sketched in the background, and the plan may change once (?:it is|they are) in"
    session.execute(sql="SET hardcharger.ndv_estimates = true")
    try:
        # A plan for one node says it too: that choice was made from the same estimates. (Another
        # join, on columns nothing here has sketched; planned in auto, whatever it decides.)
        other = h.explain(session, "SELECT s_nationkey, count(*) AS n FROM partsupp JOIN supplier ON ps_suppkey = s_suppkey GROUP BY s_nationkey")
        print(other["would_distribute"], other["reason"], other["estimates"])
        assert re.fullmatch(provisional, other["estimates"] or ""), other
        session.execute(sql="SET hardcharger.distribution = 'force'")
        plan = h.explain(session, sql)
        first = estimate_lines(plan["placement"])
        print("\n".join(first))
        assert any(re.fullmatch(r"estimate: (lineitem\.l_orderkey|orders\.o_orderkey) being sketched in the background "
                                r"\(\d+ of \d+ files to go\); DuckDB's estimate until then", line) for line in first), first
        assert not any(line.startswith("estimate: join ") for line in first), first
        # The item of its own counts the columns that have such a line.
        said = re.fullmatch(provisional, plan["estimates"] or "")
        assert said and int(said.group(1)) == sum("being sketched" in line for line in first), (plan["estimates"], first)
        assert h.check_query(session, sql)["status"] == "pass"
        deadline = time.monotonic() + 120 * TIMEOUT_SCALE
        while True:
            plan = h.explain(session, sql)
            later = estimate_lines(plan["placement"])
            # Each column's sketches arrive on their own: wait for all of them.
            if any(line.startswith("estimate: join ") for line in later) and not any("being sketched" in line for line in later):
                break
            assert re.fullmatch(provisional, plan["estimates"] or "") or not any("being sketched" in line for line in later), plan
            assert time.monotonic() < deadline, later
            time.sleep(0.5)
        print("\n".join(later))
        assert not any("being sketched" in line or "no sketch" in line for line in later), later
        assert plan["estimates"] is None, plan["estimates"]
        session.execute(sql="SET hardcharger.ndv_background = false")
        assert estimate_lines(h.explain(session, sql)["placement"]) == later
        assert h.check_query(session, sql)["status"] == "pass"
    finally:
        session.execute(sql="SET hardcharger.ndv_estimates = false")
        session.execute(sql="RESET hardcharger.ndv_background")
        session.execute(sql="SET hardcharger.distribution = 'auto'")


def test_cold_parquet_sketches_share_reads_but_keep_per_column_identities(launcher, tmp_path):
    cluster = h.start_cluster(launcher=launcher, count=3, threads=2, memory="2GiB")
    try:
        session = cluster.coordinator.running.admin()
        session.execute(sql="SET hardcharger.race_delay_ms=-1; SET hardcharger.ndv_background=false; "
                            "SET hardcharger.distribution='off'")
        for part in range(4):
            path = h.sql_literal(value=(tmp_path / f"{part}.parquet").as_posix())
            # Only the last file contributes its 17 item values. The text
            # column there is entirely NULL and must not hide those items.
            session.execute(sql=f"COPY (SELECT i % 17 + {100 * part} AS item, "
                                f"CASE WHEN {part} < 3 THEN 'v' || (i % 5)::VARCHAR END AS label "
                                f"FROM range(10000) t(i)) TO {path} (FORMAT PARQUET)")
        files = h.sql_literal(value=(tmp_path / "*.parquet").as_posix())
        sql = f"SELECT item, label, count(*) AS n FROM read_parquet({files}) GROUP BY item, label"
        session.execute(sql="SET hardcharger.distribution='force'")
        cold = h.explain(session=session, sql=sql)["placement"]
        assert cold.count("one read of 4 Parquet files for 2 column sketches") == 1
        assert ".item (68, exact)" in cold and ".label (5, exact)" in cold
        warm = h.explain(session=session, sql=sql)["placement"]
        assert "column sketches" not in warm
        assert estimate_lines(placement=warm) == estimate_lines(placement=cold)
        assert h.check_query(session=session, sql=sql)["status"] == "pass"

        # Only one file changes. Its new items overlap the second file's,
        # while its labels add three values. Both cached columns must change.
        path = h.sql_literal(value=(tmp_path / "0.parquet").as_posix())
        session.execute(sql="SET hardcharger.distribution='off'")
        session.execute(sql=f"COPY (SELECT i % 7 + 100 AS item, 'w' || (i % 3)::VARCHAR AS label "
                            f"FROM range(11000) t(i)) TO {path} (FORMAT PARQUET)")
        session.execute(sql="SET hardcharger.distribution='force'")
        changed = h.explain(session=session, sql=sql)["placement"]
        assert "column sketches" not in changed
        assert ".item (51, exact)" in changed and ".label (8, exact)" in changed
        assert h.check_query(session=session, sql=sql)["status"] == "pass"
    finally:
        cluster.stop()


def test_parquet_files_are_sketched_by_path_size_and_time(tpch, tmp_path):
    """read_parquet sources (a glob here): each file's sketch is kept under its path, size and
    modification time, read as the caller (read_blob, parquet_file_metadata), so a file rewritten
    in place is sketched again and the estimate follows it."""
    _, session = tpch
    a, b = tmp_path / "a", tmp_path / "b"
    a.mkdir()
    b.mkdir()
    session.execute(sql="SET hardcharger.distribution = 'off'")
    for i in range(4):  # a: k in 0..999, over 4 files
        session.execute(sql=f"COPY (SELECT (i % 250 + {250 * i})::BIGINT AS k FROM range(2500) r(i)) TO '{a / f'{i}.parquet'}'")
    for i in range(2):  # b: k in 0..499
        session.execute(sql=f"COPY (SELECT (i % 250 + {250 * i})::BIGINT AS k FROM range(500) r(i)) TO '{b / f'{i}.parquet'}'")
    sql = (f"SELECT x.k % 10 AS g, count(*) AS n FROM read_parquet('{a}/*.parquet') x JOIN read_parquet('{b}/*.parquet') y "
           f"ON x.k = y.k GROUP BY g ORDER BY g")

    def join_line() -> str:
        session.execute(sql="SET hardcharger.distribution = 'force'")
        try:
            lines = estimate_lines(h.explain(session, sql)["placement"])
        finally:
            session.execute(sql="SET hardcharger.distribution = 'off'")
        print("\n".join(lines))
        found = [line for line in lines if line.startswith("estimate: join read_parquet().k = read_parquet().k: ")]
        assert len(found) == 1, lines
        return found[0]

    session.execute(sql="SET hardcharger.ndv_estimates = true")
    session.execute(sql="SET hardcharger.ndv_background = false")
    try:
        first = join_line()
        assert "distinct 10000" not in first
        assert re.search(r"distinct (1000|500) \(exact\) and (500|1000) \(exact\), shared 500:", first), first
        # a/0.parquet rewritten in place with keys 5000..5249 (one more row: a new size and time):
        # b shares 250 keys with a now.
        session.execute(sql=f"COPY (SELECT (i % 250 + 5000)::BIGINT AS k FROM range(2600) r(i)) TO '{a / '0.parquet'}'")
        shared = session.scalar(sql=f"SELECT count(*) FROM (SELECT DISTINCT k FROM read_parquet('{a}/*.parquet') "
                                    f"INTERSECT SELECT DISTINCT k FROM read_parquet('{b}/*.parquet'))")
        assert shared == 250
        second = join_line()
        assert re.search(r"shared 250:", second), second
        session.execute(sql="SET hardcharger.distribution = 'force'")
        assert h.check_query(session, sql)["status"] == "pass"
    finally:
        session.execute(sql="SET hardcharger.ndv_estimates = false")
        session.execute(sql="RESET hardcharger.ndv_background")
        session.execute(sql="SET hardcharger.distribution = 'auto'")


@pytest.mark.test_hooks
def test_a_wide_side_is_bounded_by_the_columns_it_reads(module_launcher):
    """The plan-time read's bound counts the bytes of the columns the side reads (the lake's
    per-file column sizes), not its files': part's files are several times its key, brand and
    container. With the bound between the two (HARDCHARGER_PLACEMENT_FILTERED_MAX_BYTES), part is
    read at plan time and its read is the columns' bytes; a filter on its widest column (p_name,
    p_comment) is over the bound and keeps DuckDB's estimate."""
    h.assert_test_hooks()
    data = h.tpch_data(scale=1, files=32)
    bound = 3_000_000
    cluster = h.start_cluster(module_launcher, count=2, threads=2, memory="2GiB",
                              env_for=lambda name: {"HARDCHARGER_PLACEMENT_FILTERED_MAX_BYTES": str(bound)})
    try:
        h.attach_data(cluster, data, "lake")
        session = cluster.coordinator.running.admin()
        session.execute(sql="SET hardcharger.race_delay_ms = -1")
        session.execute(sql="SET hardcharger.distribution = 'force'")
        session.execute(sql="SET hardcharger.ndv_estimates = true")
        session.execute(sql="SET hardcharger.ndv_background = false")
        files = session.scalar(sql="SELECT sum(file_size_bytes) FROM __ducklake_metadata_lake.ducklake_data_file f "
                                   "JOIN __ducklake_metadata_lake.ducklake_table t USING (table_id) WHERE t.table_name = 'part'")
        assert files > 2 * bound, files  # the shape: part's files are over the bound
        parts = session.scalar(sql="SELECT count(*) FROM lake.main.part WHERE p_brand = 'Brand#23' AND p_container = 'MED BOX'")
        lines = estimate_lines(h.explain(session, QUERIES["selective_dimension"])["placement"])
        read = [line for line in lines if line.startswith("estimate: filtered part read at plan time as the caller: ")]
        assert len(read) == 1, lines
        read_bytes = int(re.search(r": \d+ files, (\d+) bytes, ", read[0]).group(1))
        assert 0 < read_bytes <= bound < files, (read_bytes, files)
        assert any(line.startswith(f"estimate: filtered part: {parts} rows (read at plan time, exact;") for line in lines), lines
        # The same side filtered on its widest columns too: their bytes are over the bound.
        wide = ("SELECT count(*) AS n FROM lineitem JOIN part ON l_partkey = p_partkey "
                "WHERE p_brand = 'Brand#23' AND p_comment LIKE '%furious%' AND p_name LIKE '%green%'")
        lines = estimate_lines(h.explain(session, wide)["placement"])
        assert any(re.fullmatch(r"estimate: filtered part not read at plan time \(\d+ files, (\d+) bytes of the columns read; "
                                r"the bound is \d+ files, " + str(bound) + r" bytes\)", line) for line in lines), lines
        assert h.check_query(session, QUERIES["selective_dimension"])["status"] == "pass"
    finally:
        cluster.stop()


def test_ducklake_columns_share_catalog_reads_only_within_one_plan(tpch):
    _, session = tpch
    sql = """SELECT l_returnflag, l_linestatus, count(*) FROM lineitem
             GROUP BY l_returnflag, l_linestatus ORDER BY l_returnflag, l_linestatus"""
    session.execute(sql="SET hardcharger.ndv_estimates=true; SET hardcharger.ndv_background=false")
    try:
        for count in (1, 2):
            session.execute(sql="SET hardcharger.distribution='force'; CALL enable_logging('QueryLog')")
            try:
                placement = h.explain(session=session, sql=sql)["placement"]
                assert "l_returnflag (3, exact)" in placement and "l_linestatus (2, exact)" in placement
            finally:
                session.execute(sql="CALL disable_logging(); SET hardcharger.distribution='off'")
            # Even the warm plan has to recheck the table, columns and snapshot.
            counts = session.rows(sql="""
                SELECT count(*) FILTER (WHERE message ILIKE 'SELECT %ducklake_column c ON c.table_id%') AS columns_read,
                       count(*) FILTER (WHERE message ILIKE 'SELECT %ducklake_delete_file d ON d.data_file_id%') AS files_read
                FROM duckdb_logs WHERE type='QueryLog'
            """)
            assert counts == [{"columns_read": count, "files_read": count}]
        assert h.check_query(session=session, sql=sql)["status"] == "pass"
    finally:
        session.execute(sql="RESET hardcharger.ndv_background; RESET hardcharger.ndv_estimates; "
                            "SET hardcharger.distribution='auto'")


def test_parquet_columns_share_metadata_but_keep_their_own_estimates(tpch, tmp_path):
    _, session = tpch
    sql = f"""SELECT region, status, count(*) FROM read_parquet('{tmp_path}/*.parquet')
              GROUP BY region, status ORDER BY region, status"""
    session.execute(sql="SET hardcharger.ndv_estimates = true")
    session.execute(sql="SET hardcharger.ndv_background = false")
    try:
        for distinct, rows in ((7, 1000), (11, 2000)):
            # Same paths, different sizes. A new statement must recheck the files.
            session.execute(sql="SET hardcharger.distribution = 'off'")
            for part in range(4):
                session.execute(sql=f"""COPY (SELECT i % {distinct} AS region, i % 3 AS status
                                         FROM range({rows}) t(i)) TO '{tmp_path / f'{part}.parquet'}'""")
            session.execute(sql="SET hardcharger.distribution = 'force'")
            plan = h.explain(session=session, sql=sql)
            placement = plan["placement"]
            assert f"region ({distinct}, exact)" in placement, placement
            assert "status (3, exact)" in placement, placement
            case = h.check_query(session=session, sql=sql)
            assert case["status"] == "pass" and case["rows"] == 3 * distinct, case
    finally:
        session.execute(sql="SET hardcharger.ndv_estimates = false")
        session.execute(sql="RESET hardcharger.ndv_background")
        session.execute(sql="SET hardcharger.distribution = 'auto'")


@pytest.mark.test_hooks
def test_unmeasured_semi_join_can_reconsider_a_local_plan(module_launcher):
    """A selective IN filters all copies of a value together. At these planning costs
    the inflated number of groups keeps a substantial scan on the coordinator."""
    h.assert_test_hooks()
    data = h.tpch_data(scale=1, files=32)
    env = {**h.PLAN_AS_LARGE, "HARDCHARGER_PLACEMENT_FILTERED_MAX_BYTES": "70000"}
    cluster = h.start_cluster(launcher=module_launcher, count=3, threads=2, memory="2GiB",
                              env_for=lambda name: env)
    try:
        h.attach_data(cluster=cluster, data=data, source="lake")
        session = cluster.coordinator.running.admin()
        session.execute(sql="USE lake.main; SET hardcharger.race_delay_ms=-1; SET hardcharger.ndv_background=false")
        # The coordinator's thread count controls the placement cost, independently
        # of the host's CPU count. Keep the two peers small.
        session.execute(sql="SET threads=24")
        sql = data["queries"][20]
        note = "semi join with unmeasured filters"
        session.execute(sql="SET hardcharger.distribution='off'")
        expected = h.encoded_rows(table=session.query(sql=sql))
        session.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.ndv_estimates=true")
        assert h.explain(session=session, sql=sql)["would_distribute"] == "false"
        session.execute(sql="RESET hardcharger.ndv_estimates")
        plan = h.explain(session=session, sql=sql)
        assert plan["would_distribute"] == "true"
        assert note in plan["placement"]
        actual, statement, _ = h.run(session=session, sql=sql)
        assert h.encoded_rows(table=actual) == expected
        assert any(stage["kind"] == "exchange" for stage in statement["distribution"]["stages"])
        cheap = h.explain(session=session, sql="SELECT count(*) FROM nation")
        assert cheap["would_distribute"] == "false"
        # A separate filtered join still uses its own measured row counts.
        another = (f"SELECT * FROM ({sql.strip().rstrip(';')}) t CROSS JOIN "
                   "(SELECT sum(s_suppkey) FROM supplier JOIN nation "
                   "ON n_nationkey=s_nationkey WHERE n_regionkey=1) d")
        joined = h.explain(session=session, sql=another)["placement"]
        assert note in joined
        assert "filtered nation: 5 rows" in joined
        session.execute(sql="SET hardcharger.distribution='off'")
        reference = h.encoded_rows(table=session.query(sql=another))
        session.execute(sql="SET hardcharger.distribution='auto'")
        assert h.encoded_rows(table=session.query(sql=another)) == reference

        # An outer LIMIT makes the query eligible for a race. Neither a race
        # nor a deliberate one-node run takes the automatic recheck path.
        bounded = f"SELECT * FROM ({sql.strip().rstrip(';')}) t LIMIT 500000"
        session.execute(sql="SET hardcharger.race_delay_ms=1000; SET hardcharger.race_min_rows=1")
        race = h.explain(session=session, sql=bounded)
        assert race["race"].startswith("one node first")
        assert note not in (race["placement"] or "")
        session.execute(sql="SET hardcharger.race_min_rows=100000000")
        skipped = h.explain(session=session, sql=bounded)
        assert "fewer" in skipped["race"]
        assert note not in (skipped["placement"] or "")
        assert skipped["would_distribute"] == "false"

        session.execute(sql="SET hardcharger.race_delay_ms=-1; SET hardcharger.ndv_estimates=false")
        assert note not in h.explain(session=session, sql=sql)["placement"]
        session.execute(sql="RESET hardcharger.ndv_estimates; SET hardcharger.distribution='force'")
        forced = h.explain(session=session, sql=sql)
        assert forced["would_distribute"] == "true"
        assert note not in forced["placement"]
        session.execute(sql="SET hardcharger.distribution='cluster'")
        actual, statement, _ = h.run(session=session, sql=sql)
        assert h.encoded_rows(table=actual) == expected
        assert statement["distribution"]["stages"]
    finally:
        cluster.stop()


@pytest.mark.test_hooks
def test_reconsidering_a_semi_join_respects_the_larger_memory_estimate(module_launcher):
    """The original number of groups fits the worker budget here. The refined
    count does not, so an optimistic timing estimate cannot authorize this plan."""
    h.assert_test_hooks()
    data = h.tpch_data(scale=1, files=32)
    env = {**h.PLAN_AS_LARGE, "HARDCHARGER_PLACEMENT_FILTERED_MAX_BYTES": "70000"}
    cluster = h.start_cluster(launcher=module_launcher, count=3, threads=2, memory="128MiB",
                              env_for=lambda name: env)
    try:
        h.attach_data(cluster=cluster, data=data, source="lake")
        session = cluster.coordinator.running.admin()
        session.execute(sql="USE lake.main; SET hardcharger.race_delay_ms=-1; SET hardcharger.ndv_background=false")
        session.execute(sql="SET threads=24; SET hardcharger.distribution='auto'")
        sql = data["queries"][20]
        assert h.explain(session=session, sql=sql)["would_distribute"] == "false"
        session.execute(sql="SET hardcharger.ndv_estimates=false")
        assert h.explain(session=session, sql=sql)["would_distribute"] == "true"
    finally:
        cluster.stop()
