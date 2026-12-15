"""The race against one node, joins with runtime filters, grouping and ranking on keys of any
type, outer joins across the nodes and row-range splits of big Parquet files."""

import json
import re
import shutil
import time
import uuid

import duckdb
import pytest

import cluster_harness as h
from conftest import free_port
from test_cluster import alive_names, eventually, start_node
from test_cluster_regressions import aggregate_cluster
from test_cluster_tpcds import assert_same_result, run_query


def explain(client, sql):
    return {r["item"]: r["value"] for r in client.rows(sql="EXPLAIN DISTRIBUTED " + sql)}


def same_as_one_node(client, sql, settings):
    client.execute(sql="SET hardcharger.distribution='off'")
    expected, _ = run_query(session=client, sql=sql)
    client.execute(sql=settings)
    actual, document = run_query(session=client, sql=sql)
    assert_same_result(expected=expected, actual=actual)
    return document


@pytest.fixture
def three(launcher):
    nodes = aggregate_cluster(launcher=launcher, count=3)
    client = nodes[0].running.admin()
    yield nodes, client
    client.close()
    client.client.close()


def facts_and_dims(tmp_path):
    """Facts keyed 0..19999 (and some NULL keys); dims 0..19999 with a 10-way attribute."""
    data = tmp_path / "join"
    data.mkdir()
    con = duckdb.connect()
    for f in range(4):
        con.execute(f"COPY (SELECT range AS i, range % 5 AS g, CASE WHEN range % 101 = 0 THEN NULL ELSE range % 20000 END AS key "
                    f"FROM range({f * 20000}, {(f + 1) * 20000})) TO '{data / f'fact-{f}.parquet'}' (FORMAT parquet)")
    for f in range(2):
        con.execute(f"COPY (SELECT range AS key, range % 10 AS attr, 'name' || range AS name "
                    f"FROM range({f * 10000}, {(f + 1) * 10000})) TO '{data / f'dim-{f}.parquet'}' (FORMAT parquet)")
    return str(data / "fact-*.parquet"), str(data / "dim-*.parquet")


def test_a_partition_wide_window_runs_each_fragment_once(three, tmp_path):
    nodes, client = three
    facts, _ = facts_and_dims(tmp_path)
    select = (f"SELECT g, key, sum(i) AS total, total / sum(total) OVER (PARTITION BY g) AS share "
              f"FROM read_parquet('{facts}') GROUP BY g, key HAVING total > 0 "
              "ORDER BY share, g, key LIMIT 25")
    force = "SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1"
    # Each fragment runs once on each node. Count sessions at the recipients too, since a second
    # initialization of the same table function would overwrite the coordinator's summary.
    def remote_sessions():
        return [sum(r.get("message") == "session opened" for r in n.running.log_records()) for n in nodes[1:]]

    before = remote_sessions()
    document = same_as_one_node(client, select, force)
    fragments = [(f["node"], f["stage"]) for f in document["distribution"]["fragments"]]
    assert len(fragments) == len(set(fragments)), fragments
    # Each other node opens the same number of sessions, no more than one per stage.
    opened = [a - b for a, b in zip(remote_sessions(), before)]
    assert len(set(opened)) == 1 and 1 <= opened[0] <= len(document["distribution"]["stages"]), (opened, document["distribution"]["stages"])
    running = select.replace("PARTITION BY g", "PARTITION BY g ORDER BY key ROWS UNBOUNDED PRECEDING")
    same_as_one_node(client, running, force)


def test_a_filtered_join_with_and_without_runtime_filters_matches_one_node(three, tmp_path):
    _, client = three
    facts, dims = facts_and_dims(tmp_path)
    # d.attr = 3 keeps keys ending in 3; f.i < 60000 keeps three quarters of the facts: a
    # result that is not empty, so a filter or a join across the nodes that lost rows shows.
    sql = (f"SELECT f.g, count(*) AS n, sum(f.i) AS s, max(d.name) AS top "
           f"FROM read_parquet('{facts}') f JOIN read_parquet('{dims}') d ON f.key = d.key "
           f"WHERE d.attr = 3 AND f.i < 60000 GROUP BY f.g ORDER BY f.g")
    force = "SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1"
    client.execute(sql="SET hardcharger.distribution='off'")
    expected, _ = run_query(session=client, sql=sql)
    assert expected.num_rows == 1 and expected.column("n")[0].as_py() == 5940, expected
    for bloom in ("true", "false"):
        assert same_as_one_node(client, sql, force + f"; SET hardcharger.exchange_bloom={bloom}").get("distribution")
    # A filter that keeps no dimension row.
    empty = sql.replace("d.attr = 3", "d.attr = 99")
    for bloom in ("true", "false"):
        same_as_one_node(client, empty, force + f"; SET hardcharger.exchange_bloom={bloom}")


def test_join_keys_of_two_integer_widths_match_as_on_one_node(three, tmp_path):
    """hash() of a negative integer depends on its width: keys of two widths must meet across
    the nodes as they do on one node, with and without runtime filters."""
    _, client = three
    data = tmp_path / "widths"
    data.mkdir()
    con = duckdb.connect()
    for f in range(4):
        con.execute(f"COPY (SELECT range AS i, (range % 20000 - 10000)::SMALLINT AS s, (range % 20000 - 10000)::INTEGER AS n, "
                    f"(range % 20000)::UINTEGER AS u FROM range({f * 20000}, {(f + 1) * 20000})) "
                    f"TO '{data / f'fact-{f}.parquet'}' (FORMAT parquet)")
    for f in range(2):
        con.execute(f"COPY (SELECT (range - 10000)::BIGINT AS key, range::BIGINT AS ukey, range % 10 AS attr "
                    f"FROM range({f * 10000}, {(f + 1) * 10000})) TO '{data / f'dim-{f}.parquet'}' (FORMAT parquet)")
    force = "SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1"
    for fact_key, dim_key in (("s", "key"), ("n", "key"), ("u", "ukey")):
        sql = (f"SELECT count(*) AS n, sum(f.i) AS s, count(*) FILTER (WHERE d.key < 0) AS negative "
               f"FROM read_parquet('{data}/fact-*.parquet') f JOIN read_parquet('{data}/dim-*.parquet') d "
               f"ON f.{fact_key} = d.{dim_key} WHERE d.attr < 4")
        client.execute(sql="SET hardcharger.distribution='off'")
        expected, _ = run_query(session=client, sql=sql)
        assert expected.column("n")[0].as_py() == 32000, expected
        for bloom in ("true", "false"):
            assert same_as_one_node(client, sql, force + f"; SET hardcharger.exchange_bloom={bloom}").get("distribution")
        # Rows sent to the node of their key: an ordered aggregate is finished where all of a key's rows are.
        ordered = (f"SELECT f.{fact_key} AS k, count(*) AS n, list(f.i ORDER BY f.i)[1:2] AS firsts "
                   f"FROM read_parquet('{data}/fact-*.parquet') f JOIN read_parquet('{data}/dim-*.parquet') d "
                   f"ON f.{fact_key} = d.{dim_key} WHERE d.attr < 4 GROUP BY f.{fact_key} ORDER BY k LIMIT 20")
        assert same_as_one_node(client, ordered, force).get("distribution")


@pytest.mark.parametrize("key", ["k", "k || '-' || g", "i::DOUBLE / 7", "DATE '2020-01-01' + (i % 40)::INTEGER",
                                 "{'a': g, 'b': k}", "[g, g + 1]", "CASE WHEN i % 7 = 0 THEN NULL ELSE k END",
                                 # Arrow has no take kernel for binary_view (BLOB, BIGNUM): rows sent
                                 # between the nodes copy them through a builder. (A BIT is not sent:
                                 # test_cluster_exchange_keys.py.)
                                 "encode(k)", "[encode(k)]", "{'b': encode(k)}", "(i % 50)::BIGNUM"])
def test_grouping_by_a_key_of_any_type_matches_one_node(three, tmp_path, key):
    from test_cluster_distributed import make_data
    _, client = three
    files = make_data(tmp_path=tmp_path, files=6, rows=2000)
    sql = (f"SELECT {key} AS key, count(*) AS n, sum(i) AS s, avg(i) AS a FROM read_parquet('{files}') "
           f"GROUP BY {key} ORDER BY n DESC, s LIMIT 50")
    settings = "SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1"
    assert same_as_one_node(client, sql, settings).get("distribution")
    # The rows of a key sent to one node: an ordered aggregate is finished where all of them are.
    ordered = (f"SELECT {key} AS key, count(*) AS n, list(i ORDER BY i)[1:3] AS firsts FROM read_parquet('{files}') "
               f"GROUP BY {key} ORDER BY n DESC, firsts LIMIT 50")
    assert same_as_one_node(client, ordered, settings).get("distribution")


def test_ranked_groups_match_one_node(three, tmp_path):
    from test_cluster_distributed import make_data
    _, client = three
    files = make_data(tmp_path=tmp_path, files=6, rows=4000)
    settings = "SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1"
    base = (f"SELECT i % 251 AS bucket, sum(g) AS revenue FROM read_parquet('{files}') "
            "GROUP BY i % 251")
    ranked = " ORDER BY revenue DESC NULLS LAST, bucket ASC LIMIT 7"
    for sql in (base + ranked, base + ranked + " OFFSET 2", base + " HAVING sum(g) > 0" + ranked):
        assert same_as_one_node(client, sql, settings).get("distribution"), sql


def test_collated_grouping_keys_match_one_node(three, tmp_path):
    from test_cluster_distributed import make_data
    _, client = three
    files = make_data(tmp_path=tmp_path, files=6, rows=2000)
    # 'K1' and 'k1' are one group under NOCASE: hashing their bytes would split them.
    group = "(CASE WHEN i % 2 = 0 THEN upper(k) ELSE k END) COLLATE NOCASE"
    # Which spelling names a group is any of its rows' (DuckDB keeps whichever it saw first), so
    # compare the groups by their lower-case names.
    sql = (f"SELECT lower(key) AS key, n FROM (SELECT {group} AS key, count(*) AS n FROM read_parquet('{files}') "
           f"GROUP BY {group}) ORDER BY n DESC, key LIMIT 5")
    settings = "SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1"
    assert same_as_one_node(client, sql, settings).get("distribution")
    # And where the rows of a group must all meet: an ordered aggregate.
    ordered = (f"SELECT lower(key) AS key, n, firsts FROM (SELECT {group} AS key, count(*) AS n, "
               f"list(i ORDER BY i)[1:3] AS firsts FROM read_parquet('{files}') GROUP BY {group}) "
               f"ORDER BY n DESC, key LIMIT 5")
    assert same_as_one_node(client, ordered, settings).get("distribution")
    plain = f"SELECT lower(k) AS key, count(*) AS n FROM read_parquet('{files}') GROUP BY k ORDER BY n DESC, key LIMIT 5"
    client.execute(sql="SET default_collation='nocase'")
    try:
        assert same_as_one_node(client, plain, settings).get("distribution")
    finally:
        client.execute(sql="RESET default_collation")
    assert same_as_one_node(client, plain, settings).get("distribution")


def row_groups_scanned(session, sql):
    """(scanned, of) row groups, from the profile of `sql` run on the node of `session`."""
    text = "\n".join(str(value) for row in session.rows(sql="EXPLAIN ANALYZE " + sql) for value in row.values())
    found = re.findall(r"Row Groups Scanned:\s*(\d+)\s*/\s*(\d+)", text)
    assert found, text
    return sum(int(scanned) for scanned, _ in found), sum(int(of) for _, of in found)


def write_parquet(path, rows, columns="range AS i, range % 7 AS g", row_group_size=10000):
    duckdb.connect().execute(f"COPY (SELECT {columns} FROM range({rows})) TO '{path}' (FORMAT parquet, ROW_GROUP_SIZE {row_group_size})")


BY_ROWS = "SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1"


def test_one_big_file_is_split_by_row_groups(three, tmp_path):
    nodes, client = three
    path = tmp_path / "one.parquet"
    write_parquet(path=path, rows=3000000)
    sql = f"SELECT g, count(*) AS n, sum(i) AS s, min(i) AS lo, max(i) AS hi FROM read_parquet('{path}') GROUP BY g ORDER BY g"
    client.execute(sql=BY_ROWS)
    plan = explain(client=client, sql=sql)
    assert plan["would_distribute"] == "true", plan
    assert "read_parquet(...): 1 file shared out by row numbers cut at " in plan["placement"], plan
    # A single worker statement can use the node's engine pool. The coordinator's
    # two extra reservations are for lost shares, not extra parallel scans.
    capacity = json.loads(s=plan["worker_capacity"])
    assert capacity == {
        "n0": {"base_slots": 1, "replacement_slots": 2, "engine_threads": 2},
        "n1": {"base_slots": 1, "replacement_slots": 0, "engine_threads": 2},
        "n2": {"base_slots": 1, "replacement_slots": 0, "engine_threads": 2},
    }
    # Every node reads a run of the file's row groups, and the answer is one node's.
    document = same_as_one_node(client=client, sql=sql, settings=BY_ROWS)
    assert len({f["node"] for f in document["distribution"]["fragments"]}) == 3, document
    # A run, not the file: each node's reader skips the row groups of the other nodes' ranges.
    scanned = []
    for node in nodes:
        session = node.running.admin()
        try:
            session.execute(sql="SET hardcharger.distribution='off'")
            scanned.append(row_groups_scanned(session=session, sql=plan["fragment_sql"]))
        finally:
            session.close()
            session.client.close()
    groups = scanned[0][1]
    assert groups > 30 and all(of == groups for _, of in scanned), scanned
    assert all(groups / 4 < one < groups / 2 for one, _ in scanned), scanned
    assert sum(one for one, _ in scanned) <= groups + 3, scanned
    # No secondary predicate here, so the ranges predict the actual groups read.
    expected = ", ".join(f"n{i}={one}" for i, (one, _) in enumerate(iterable=scanned))
    assert f"scan read_parquet(...) (stage 0) row groups: {expected}\n" in plan["placement"]
    client.execute(sql="SET GLOBAL threads = 4")
    changed = json.loads(s=explain(client=client, sql=sql)["worker_capacity"])
    capacity["n0"]["engine_threads"] = 4
    assert changed == capacity
    # Rows, not aggregates of them: each is read by exactly one node.
    rows = f"SELECT i, g FROM read_parquet('{path}') WHERE i % 1000 = 7 ORDER BY i"
    assert same_as_one_node(client=client, sql=rows, settings=BY_ROWS).get("distribution")
    # A statement that asks the reader for the row numbers itself is shared out by them too.
    numbered = (f"SELECT g, count(*) AS n, sum(file_row_number) AS s, max(file_row_number) AS hi "
                f"FROM read_parquet('{path}', file_row_number = true) GROUP BY g ORDER BY g")
    client.execute(sql=BY_ROWS)
    assert "shared out by row numbers" in explain(client=client, sql=numbered)["placement"]
    assert same_as_one_node(client=client, sql=numbered, settings=BY_ROWS).get("distribution")


def test_file_lists_distinguish_paths_equal_under_the_default_collation(three, tmp_path):
    """Two non-first tasks must never select the same file through different names."""
    nodes, client = three
    files = tmp_path / "accented"
    files.mkdir()
    for group, stem in enumerate(iterable=("e", "é", "è", "ê", "ë", "ě")):
        source = tmp_path / "source.parquet"
        write_parquet(path=source, rows=5000, columns=f"range AS i, {group} AS g")
        source.rename(target=files / f"{stem}'雪-hardcharger_cluster_node().parquet")
    sql = f"SELECT g, count(*) AS n, sum(i) AS total FROM read_parquet('{files}/*.parquet') GROUP BY g ORDER BY g"
    sessions = [node.running.admin() for node in nodes]
    try:
        client.execute(sql="SET hardcharger.ndv_estimates=false")
        for collation in (None, "nocase", "noaccent"):
            if collation:
                for session in sessions:
                    session.execute(sql=f"SET GLOBAL default_collation='{collation}'")
            doc = same_as_one_node(client=client, sql=sql, settings=BY_ROWS)
            fragments = doc["distribution"]["fragments"]
            assert len(fragments) == 3
            fragment = fragments[0]
            assert 'filename COLLATE "binary" IN' in fragment["sql"]
            assert "雪" not in fragment["sql"]
            assert sum("雪" in p["value"] for p in fragment["parameters"]) == 4
    finally:
        for session in sessions:
            session.close()
            session.client.close()


@pytest.mark.parametrize(argnames="ducklake", argvalues=[False, True])
def test_large_file_ranges_prune_before_open_under_nocase(three, tmp_path, launcher, ducklake):
    nodes, client = three
    source = tmp_path / "source.parquet"
    write_parquet(path=source, rows=100)
    files = tmp_path / "many"
    files.mkdir()
    for i in range(1056):
        prefix = "Z" if i % 2 else "a"
        shutil.copyfile(src=source, dst=files / f"{prefix}'雪-hardcharger_cluster_node()-{i:04d}.parquet")
    table = f"read_parquet('{files}/*.parquet')"
    if ducklake:
        attach = f"ATTACH 'ducklake:{tmp_path / 'many.ducklake'}' AS lake"
        writer = launcher.start(args=["--init-sql-commands", "SET threads=2"])
        setup = writer.admin()
        setup.execute(sql=attach)
        setup.execute(sql="CREATE TABLE lake.main.weather(i BIGINT, g BIGINT)")
        setup.execute(sql=f"CALL ducklake_add_data_files('lake','weather','{files}/*.parquet', schema => 'main')")
        setup.execute(sql="DETACH lake")
        writer.stop()
        table = "lake.main.weather"
    sql = f"SELECT g, sum(i) AS s, count(*) AS n FROM {table} GROUP BY g ORDER BY g"
    sessions = [node.running.admin() for node in nodes]
    try:
        for session in sessions:
            if ducklake:
                session.execute(sql=attach + " (READ_ONLY)")
            session.execute(sql="SET GLOBAL default_collation='nocase'; SET hardcharger.distribution='off'")
        client.execute(sql=BY_ROWS + "; SET hardcharger.ndv_estimates=false")
        plan = explain(client=client, sql=sql)
        fragment = plan["fragment_sql"]
        assert plan["would_distribute"] == "true"
        assert 'filename COLLATE "binary" <' in fragment and 'filename COLLATE "binary" IN' not in fragment
        doc = same_as_one_node(client=client, sql=sql, settings=BY_ROWS)
        actual = doc["distribution"]["fragments"][0]
        assert "雪" not in actual["sql"]
        parameters = {p["name"]: p["value"] for p in actual["parameters"]}
        assert sum("雪" in path for path in parameters.values()) == 2
        for session in sessions:
            profile = session.rows(sql="EXPLAIN ANALYZE " + actual["sql"], parameters=parameters)
            text = "\n".join(str(object=v) for row in profile for v in row.values())
            read = re.findall(pattern=r"Total Files Read:\s*(\d+)", string=text)
            if ducklake:
                assert read == ["352"]
                assert re.findall(pattern=r"Total Files Skipped:\s*(\d+)", string=text) == ["704"]
            else:
                # A reader can open the first file for its schema as well as its 352 assigned files.
                assert len(read) == 1 and 352 <= int(read[0]) <= 353, read
    finally:
        for session in sessions:
            session.close()
            session.client.close()


def test_equal_row_cuts_are_reported_for_each_scan(three, tmp_path):
    _, client = three
    path = tmp_path / "same.parquet"
    write_parquet(path=path, rows=600000)
    client.execute(sql=BY_ROWS)
    sql = (f"SELECT sum(i) FROM (SELECT i FROM read_parquet('{path}') UNION ALL "
           f"SELECT i + 1 FROM read_parquet('{path}')) u")
    plan = explain(client=client, sql=sql)
    # Both scans use the same file and cuts. A map keyed by the first cut loses one.
    assert plan["placement"].count("1 file shared out by row numbers cut at ") == 2
    assert plan["placement"].count("row groups: n0=") == 2
    assert same_as_one_node(client=client, sql=sql, settings=BY_ROWS).get("distribution")


def test_shared_join_ranges_need_two_eligible_sources(three, tmp_path):
    _, client = three
    # Six files allow two samples per worker. A single file on the other
    # side of the join rules out shared ranges before opening any footers.
    with duckdb.connect() as writer:
        for part in range(6):
            writer.execute(query=f"COPY (SELECT range AS i FROM range({part * 10000}, {(part + 1) * 10000})) "
                                 f"TO '{tmp_path / f'part-{part}.parquet'}' (FORMAT PARQUET)")
        writer.execute(query=f"COPY (SELECT range AS i FROM range(60000)) "
                             f"TO '{tmp_path / 'small.parquet'}' (FORMAT PARQUET)")
    client.execute(sql=BY_ROWS)
    parts = f"read_parquet('{tmp_path / 'part-*.parquet'}')"
    small = f"read_parquet('{tmp_path / 'small.parquet'}')"
    sql = f"SELECT sum(a.i) FROM {parts} a JOIN {small} b ON a.i=b.i"
    assert "skipped bounds lookup for a single eligible source" in explain(client=client, sql=sql)["placement"]
    assert same_as_one_node(client=client, sql=sql, settings=BY_ROWS).get("distribution")
    # A third source can use matching cuts even though the second cannot.
    joined = sql + f" JOIN {parts} c ON c.i=a.i"
    assert "2 of 3 sources can be read in key ranges" in explain(client=client, sql=joined)["placement"]
    assert same_as_one_node(client=client, sql=joined, settings=BY_ROWS).get("distribution")


def test_join_columns_share_a_footer_sample_but_keep_their_own_bounds(three, tmp_path):
    _, client = three
    # The last file has only NULLs in the second column. Its name also
    # exercises SQL quoting and the delimiter used for packed bounds.
    other = '"offset\'#value"'
    with duckdb.connect() as writer:
        for part in range(6):
            writer.execute(query=f"COPY (SELECT range AS i, CASE WHEN range < 25000 THEN range + 50001 END AS {other} "
                                 f"FROM range({part * 5000}, {(part + 1) * 5000})) "
                                 f"TO '{tmp_path / f'part-{part}.parquet'}' (FORMAT PARQUET)")
    source = f"read_parquet('{tmp_path / 'part-*.parquet'}')"
    sql = (f"SELECT sum(a.i) FROM {source} a JOIN {source} b ON a.i=b.i "
           f"JOIN {source} c ON a.{other}=c.{other}")
    client.execute(sql=BY_ROWS)
    placement = explain(client=client, sql=sql)["placement"]
    assert placement.count("one sample of 6 Parquet footers requested for 2 join columns") == 1
    assert ".i: 2 of 2 sources can be read in key ranges cut at 10000, 20000" in placement
    assert ".offset'#value: 2 of 2 sources can be read in key ranges cut at 60001, 70001" in placement
    assert same_as_one_node(client=client, sql=sql, settings=BY_ROWS).get("distribution")
    # A seventh file lacks the second column. Refuse that column alone.
    with duckdb.connect() as writer:
        writer.execute(query=f"COPY (SELECT range AS i FROM range(30000, 35000)) "
                             f"TO '{tmp_path / 'part-6.parquet'}' (FORMAT PARQUET)")
    sql = sql.replace(source, f"read_parquet('{tmp_path / 'part-*.parquet'}', union_by_name=true)")
    placement = explain(client=client, sql=sql)["placement"]
    assert "one sample of 7 Parquet footers requested for 2 join columns" in placement
    assert ".i: 2 of 2 sources can be read in key ranges cut at 15000, 25000" in placement
    assert ".offset'#value: no key ranges, fewer than two of its sources have every file's bounds of it (0 of 2)" in placement
    assert same_as_one_node(client=client, sql=sql, settings=BY_ROWS).get("distribution")


def test_a_files_footer_is_read_once_for_its_plans(three, tmp_path):
    """The row groups a source is cut along come from its files' footers, read when the statement is planned.
    A footer read is kept under its file's path, size and modification time: the next plans of the file read
    none, and a file rewritten in place is another file, read again and cut where its own row groups are."""
    nodes, client = three
    path = tmp_path / "kept.parquet"
    write_parquet(path=path, rows=3000000)
    sql = f"SELECT g, count(*) AS n, sum(i) AS s FROM read_parquet('{path}') GROUP BY g ORDER BY g"
    client.execute(sql=BY_ROWS)

    def planned():
        """(the cuts, footers read for this plan, footers kept from earlier ones)"""
        placement = explain(client, sql)["placement"]
        found = re.search(r"1 file shared out by row numbers cut at ([0-9, ]+) \(footers read to plan it: (\d+), kept from earlier plans: (\d+)\)",
                          placement)
        assert found, placement
        return found[1], int(found[2]), int(found[3])

    cuts, read, kept = planned()
    assert (read, kept) == (1, 0)
    assert planned() == (cuts, 0, 1)
    assert same_as_one_node(client, sql, BY_ROWS).get("distribution")  # a run is planned too
    assert planned() == (cuts, 0, 1)
    # Another statement over the same file is cut by the same footer.
    other = explain(client, f"SELECT count(*) AS n FROM read_parquet('{path}') WHERE i % 3 = 0")["placement"]
    assert "(footers read to plan it: 0, kept from earlier plans: 1)" in other, other
    # The file rewritten in place, with fewer rows: read again, and cut for the rows it has now.
    time.sleep(0.05)
    write_parquet(path=path, rows=1800000)
    fewer, read, kept = planned()
    assert (read, kept) == (1, 0) and fewer != cuts, (fewer, cuts)
    assert max(int(cut) for cut in fewer.split(", ")) < 1800000 < max(int(cut) for cut in cuts.split(", ")), (fewer, cuts)
    assert same_as_one_node(client, sql, BY_ROWS).get("distribution")
    assert planned() == (fewer, 0, 1)


@pytest.mark.test_hooks
def test_auto_splits_one_big_file_by_row_groups(launcher, tmp_path):
    h.assert_test_hooks()
    # Placed as a file a thousand times its size would be: big enough to look at its footer,
    # and for the planner to choose the nodes itself.
    nodes = aggregate_cluster(launcher=launcher, count=3, env=h.PLAN_AS_LARGE)
    client = nodes[0].running.admin()
    path = tmp_path / "one.parquet"
    write_parquet(path=path, rows=3000000)
    sql = f"SELECT g, count(*) AS n, sum(i) AS s, min(i) AS lo, max(i) AS hi FROM read_parquet('{path}') GROUP BY g ORDER BY g"
    auto = "SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=-1"
    client.execute(sql=auto)
    plan = explain(client, sql)
    assert plan["would_distribute"] == "true", plan
    assert "read_parquet(...): 1 file shared out by row numbers cut at " in plan["placement"], plan
    document = same_as_one_node(client, sql, auto)
    assert len({f["node"] for f in document["distribution"]["fragments"]}) == 3, document


def test_few_files_of_different_lengths_are_split_by_row_groups(three, tmp_path):
    _, client = three
    # Two files for three nodes, one four times the other: whole files would leave a node with
    # nothing and one with most of the rows. The same ranges of row numbers are cut in both.
    write_parquet(path=tmp_path / "two-a.parquet", rows=2400000)
    write_parquet(path=tmp_path / "two-b.parquet", rows=600000, columns="range + 2400000 AS i, range % 7 AS g")
    files = tmp_path / "two-*.parquet"
    sql = f"SELECT g, count(*) AS n, sum(i) AS s, min(i) AS lo, max(i) AS hi FROM read_parquet('{files}') GROUP BY g ORDER BY g"
    client.execute(sql=BY_ROWS)
    plan = explain(client, sql)
    assert "read_parquet(...): 2 files shared out by row numbers cut at " in plan["placement"], plan
    document = same_as_one_node(client, sql, BY_ROWS)
    assert len({f["node"] for f in document["distribution"]["fragments"]}) == 3, document
    # A file with no rows beside them has nothing to share out, and changes nothing.
    write_parquet(path=tmp_path / "two-c.parquet", rows=0)
    client.execute(sql=BY_ROWS)
    plan = explain(client, sql)
    assert "read_parquet(...): 3 files shared out by row numbers cut at " in plan["placement"], plan
    assert same_as_one_node(client, sql, BY_ROWS).get("distribution")
    # Joined with itself: both sides are cut, and no row meets its match twice or not at all.
    joined = (f"SELECT count(*) AS n, sum(a.i) AS s FROM read_parquet('{files}') a JOIN read_parquet('{files}') b "
              f"ON b.i = a.i + 1 WHERE a.g = 3")
    assert same_as_one_node(client, joined, BY_ROWS).get("distribution")


def test_files_that_row_numbers_cannot_share_out_are_read_whole(three, tmp_path):
    _, client = three
    one_node = "SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=-1"
    select = "SELECT g, count(*) AS n, sum(i) AS s FROM read_parquet('{}') GROUP BY g ORDER BY g"
    # One row group is nothing to cut: every node would read all of it.
    whole = tmp_path / "whole.parquet"
    write_parquet(path=whole, rows=300000, row_group_size=1000000)
    # A column of the files' own named like the reader's row numbers is theirs (here mostly NULL):
    # nothing is cut by it, and the reader's numbering is not taken for it.
    own = tmp_path / "own.parquet"
    write_parquet(path=own, rows=600000, columns="range AS i, range % 7 AS g, CASE WHEN range % 3 = 0 THEN NULL ELSE 5 END AS file_row_number")
    for path in (whole, own):
        sql = select.format(path)
        client.execute(sql=BY_ROWS)
        plan = explain(client=client, sql=sql)
        assert plan["would_distribute"] == "false" and plan["reason"] == "nothing in it can be shared out over the nodes", plan
        assert plan["worker_capacity"] is None
        assert same_as_one_node(client=client, sql=sql, settings=one_node).get("distribution") is None
    # Six files alike over three nodes are shared out whole, two to a node: no footer is read to plan it.
    for f in range(6):
        write_parquet(path=tmp_path / f"even-{f}.parquet", rows=200000, columns=f"range + {f * 200000} AS i, range % 7 AS g")
    sql = select.format(tmp_path / "even-*.parquet")
    client.execute(sql=BY_ROWS)
    plan = explain(client=client, sql=sql)
    assert plan["would_distribute"] == "true" and "row numbers" not in plan["placement"], plan
    assert "scan read_parquet(...) (stage 0) files: n0=2, n1=2, n2=2\n" in plan["placement"]
    assert "filename" in plan["fragment_sql"] and "file_row_number" not in plan["fragment_sql"], plan
    assert same_as_one_node(client=client, sql=sql, settings=BY_ROWS).get("distribution")
    # Three of them and one with twice their rows together, which would be most of one node's work: by row numbers.
    write_parquet(path=tmp_path / "most.parquet", rows=1200000, columns="range + 1200000 AS i, range % 7 AS g")
    listed = ", ".join(f"'{tmp_path / name}'" for name in ("even-0.parquet", "even-1.parquet", "even-2.parquet", "most.parquet"))
    sql = select.replace("'{}'", "[" + listed + "]")
    client.execute(sql=BY_ROWS)
    plan = explain(client=client, sql=sql)
    assert "read_parquet(...): 4 files shared out by row numbers cut at " in plan["placement"], plan
    assert same_as_one_node(client=client, sql=sql, settings=BY_ROWS).get("distribution")
    # A footer is a read at plan time: 16 files' are read (or two for each node), not 17's.
    for f in range(16):
        write_parquet(path=tmp_path / f"many-{f:02d}.parquet", rows=20000, columns=f"range + {2400000 + f * 20000} AS i, range % 7 AS g")
    names = ["most.parquet"] + [f"many-{f:02d}.parquet" for f in range(16)]
    for count, by_rows in ((17, False), (16, True)):
        sql = select.replace("'{}'", "[" + ", ".join(f"'{tmp_path / name}'" for name in names[:count]) + "]")
        client.execute(sql=BY_ROWS)
        plan = explain(client=client, sql=sql)
        assert plan["would_distribute"] == "true", plan
        assert (f"read_parquet(...): {count} files shared out by row numbers cut at " in plan["placement"]) == by_rows, (count, plan)
        assert same_as_one_node(client=client, sql=sql, settings=BY_ROWS).get("distribution")


def test_default_race_avoids_a_large_residual_anti_join_build(launcher, tmp_path):
    ports = [free_port(), free_port()]
    cluster_id = str(uuid.uuid4())
    nodes = [start_node(launcher=launcher, cluster_id=cluster_id, node_name=f"n{i}", cluster_port=port,
                        peers=[f"http://127.0.0.1:{ports[1-i]}"],
                        args=["--memory-limit", "128MiB", "--init-sql-commands", "SET threads=2"])
             for i, port in enumerate(ports)]
    assert eventually(check=lambda: len(alive_names(nodes[0])) == 2)
    with duckdb.connect() as generator:
        for name, rows in [("probe", 8_000_000), ("build", 3_000_000), ("small", 1000)]:
            for i in range(2):
                file = tmp_path / f"{name}{i}.parquet"
                generator.execute(f"COPY (SELECT k, k%17 AS x FROM range({i*rows//2}, {(i+1)*rows//2}) r(k)) "
                                  f"TO '{file}' (COMPRESSION zstd)")

    client = nodes[0].running.admin()
    try:
        def query(build="build", residual="AND a.x <> b.x"):
            return (f"SELECT count(*) n FROM read_parquet('{tmp_path}/probe*.parquet') a "
                    f"ANTI JOIN read_parquet('{tmp_path}/{build}*.parquet') b ON a.k = b.k {residual}")

        large = query(residual="AND a.x <> b.x AND b.k > b.x")
        assert explain(client, large)["race"] == "no"
        same_as_one_node(client, large, "SET hardcharger.distribution='auto'")
        client.execute(sql="SET hardcharger.race_delay_ms=1000")
        assert explain(client, large)["race"].startswith("one node first")
        client.execute(sql="RESET hardcharger.race_delay_ms")
        for sql in [query(build="small"), query(residual=""), query(residual="AND a.x <> b.x AND b.k < 1000")]:
            assert explain(client, sql)["race"].startswith("one node first")
    finally:
        client.close()
        client.client.close()


def test_the_race_answers_from_one_node_and_from_the_cluster(three, tmp_path):
    from test_cluster_distributed import make_data
    _, client = three
    files = make_data(tmp_path=tmp_path, files=6, rows=5000)
    sql = f"SELECT g, count(*) AS n, sum(i) AS s FROM read_parquet('{files}') GROUP BY g ORDER BY g"
    client.execute(sql="SET hardcharger.distribution='off'")
    expected, _ = run_query(session=client, sql=sql)
    # The race starts at any size here (by default only above a million estimated rows).
    client.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=60000; "
                       "SET hardcharger.race_min_rows=0")
    assert explain(client, sql)["race"].startswith("one node first"), explain(client, sql)
    # A long head start: one node answers, and nothing ran across the cluster.
    actual, document = run_query(session=client, sql=sql)
    assert_same_result(expected=expected, actual=actual)
    assert not document.get("distribution"), document
    # Both at once, then the cluster only: the same rows every time.
    for delay in ("0", "-1"):
        client.execute(sql=f"SET hardcharger.race_delay_ms={delay}")
        actual, document = run_query(session=client, sql=sql + " ")
        assert_same_result(expected=expected, actual=actual)
    assert explain(client, sql)["race"] == "no"
    # 'cluster': auto's choice, but what auto leaves to one node fails instead.
    client.execute(sql="CREATE TABLE local_only AS SELECT range AS i, range % 3 AS g FROM range(1000)")
    local_sql = "SELECT g, count(*) AS n FROM local_only GROUP BY g ORDER BY g"
    client.execute(sql="SET hardcharger.distribution='cluster'")
    assert "stays on one node" in client.error(sql=local_sql)["detail"]
    actual, document = run_query(session=client, sql=sql)
    assert_same_result(expected=expected, actual=actual)
    assert document.get("distribution"), document
    # Racing a statement the cluster declines: the one-node run answers, twice.
    client.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=0")
    for _ in range(2):
        assert client.rows(sql=local_sql) == [{"g": 0, "n": 334}, {"g": 1, "n": 333}, {"g": 2, "n": 333}]
    # Force never races.
    client.execute(sql="SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=0")
    assert explain(client, sql)["race"] == "no"


def test_the_race_cluster_session_inherits_execution_settings(three, tmp_path):
    from test_cluster_distributed import make_data
    nodes, client = three
    files = make_data(tmp_path=tmp_path, files=4, rows=6000)
    sql = (f"SELECT count(*) FROM read_parquet('{files}') a, read_parquet('{files}') b "
           "WHERE a.g=b.g AND hash(a.i,b.i)%1000=0")
    client.execute(sql="SET hardcharger.distribution='off'")
    expected = client.scalar(sql=sql)
    overrides = {"capture_query_profile": "standard", "exchange_bloom": "false", "exchange_bloom_max_bytes": "8192",
                 "query_timeout": "60", "max_queue_wait": "21", "bypass_queue": "false"}
    for name, value in overrides.items():
        client.execute(sql=f"SET hardcharger.{name}='{value}'")
    client.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=0; "
                       "SET hardcharger.race_min_rows=0")
    start = len(nodes[0].running.log_records())
    assert client.scalar(sql=sql) == expected

    required = {"hardcharger." + name: value for name, value in overrides.items()}
    required.update({"hardcharger.race_delay_ms": "-1", "hardcharger.distribution": "cluster"})

    def child_settings():
        changed = [r for r in nodes[0].running.log_records()[start:] if r.get("message") == "setting changed"]
        children = {r["session_id"] for r in changed if r["setting"] == "hardcharger.distribution" and r["value"] == "cluster"}
        for child in children:
            observed = {r["setting"]: r["value"] for r in changed if r["session_id"] == child}
            if required.items() <= observed.items():
                return True
        return False

    assert eventually(check=child_settings), nodes[0].running.log_records()[start:]


def test_the_race_ends_with_the_client_cancel(three, tmp_path):
    from test_cluster_distributed import make_data
    _, client = three
    files = make_data(tmp_path=tmp_path, files=6, rows=20000)
    slow = (f"SELECT count(*) AS n FROM read_parquet('{files}') a, read_parquet('{files}') b "
            f"WHERE a.g = b.g AND hash(a.i, b.i) % 1000 = 0")
    client.execute(sql="SET hardcharger.distribution='auto'; SET hardcharger.race_delay_ms=200; "
                       "SET hardcharger.race_min_rows=0")
    response = client.submit(sql=slow, headers={"Prefer": "respond-async"})
    assert response.status_code in (200, 201, 202), response.text
    statement_id = response.json()["statement_id"]
    time.sleep(1)
    response = client.http.post(url=f"{client.url}/statements/{statement_id}/cancel", headers=client.headers())
    assert response.status_code == 202, response.text
    document = client.wait_done(statement_id=statement_id, timeout=60)
    assert document["state"] == "cancelled", document
    # Nothing left running on any node.
    nodes, _ = three
    watchers = [node.running.admin() for node in nodes]
    try:
        # Every node let its stages go, and the session answers at once.
        assert eventually(check=lambda: all(
            w.scalar(sql="SELECT count(*) FROM hardcharger_cluster_stages()") == 0 for w in watchers))
        began = time.monotonic()
        assert client.scalar(sql="SELECT 42") == 42
        assert time.monotonic() - began < 5
    finally:
        for w in watchers:
            w.close()
            w.client.close()


def test_outer_joins_across_the_nodes_keep_unmatched_rows_and_predicate_scope(three, tmp_path):
    _, client = three
    a = f"read_parquet('{tmp_path}/a*.parquet') a"
    b = f"read_parquet('{tmp_path}/b*.parquet') b"
    with duckdb.connect() as db:
        for i in range(3):
            db.execute(f"COPY (SELECT * FROM (VALUES (1,0),(1,4),(2,4),(3,4),(4,4),(NULL,4)) t(ak,av)) TO '{tmp_path}/a{i}.parquet'")
            db.execute(f"COPY (SELECT * FROM (VALUES (1,2,'pass'),(1,2,'pass'),(2,1,'pass'),(3,2,'drop'),(NULL,2,'pass')) "
                       f"t(bk,bv,label)) TO '{tmp_path}/b{i}.parquet'")
    force = "SET hardcharger.distribution='force'; SET hardcharger.race_delay_ms=-1"
    for pair in (f"{a} LEFT JOIN {b}", f"{b} RIGHT JOIN {a}"):
        sql = (f"SELECT a.ak, a.av, b.bv FROM {pair} ON a.ak=b.bk AND a.av>0 AND b.label='pass' "
               "WHERE b.bv IS NULL OR b.bv=2 ORDER BY a.ak, a.av, b.bv")
        assert same_as_one_node(client, sql, force).get("distribution")
        rows = client.rows(sql=sql)
        assert len(rows) == 30
        assert sum(row["ak"] == 1 and row["bv"] == 2 for row in rows) == 18
        assert all(row["ak"] != 2 for row in rows)
        assert sum(row["ak"] is None for row in rows) == 3
    # An equality in WHERE over a LEFT JOIN on an inequality.
    sql = f"SELECT count(*) FROM {a} LEFT JOIN {b} ON a.av>b.bv WHERE a.ak=b.bk"
    same_as_one_node(client, sql, force)
    for select in ("b AS optional_row", "a AS preserved_row"):
        sql = f"SELECT {select} FROM {a} LEFT JOIN {b} ON a.ak=b.bk ORDER BY 1"
        same_as_one_node(client, sql, force)
