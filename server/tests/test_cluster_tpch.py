"""The correctness oracle (design §10, phase 1): every TPC-H query gives the same rows
distributed as on one node. The data is TPC-H at scale factor 0.1, written as Parquet in
four files per table on this machine, with a view per table over its files on the asking
node (the planner expands a view that only names a source, so the other node needs none).
In auto the planner takes every one of them and runs it where it costs least: across
the two nodes, or on one. Placed as a thousand times the rows would be (a test build), the
test names the ones that run on one node (ONE_NODE_IS_CHEAPER), so that a change of the cost
model's choices shows as a difference here; under force, every query runs across the nodes."""

import re
import uuid

import pytest

import cluster_harness as h
from conftest import free_port
from test_cluster import alive_names, eventually, pki, start_node  # noqa: F401 (pki is a fixture)
from test_cluster_runtime_filters import plan_cluster
from test_cluster_tpcds import run_query

TABLES = ["lineitem", "orders", "customer", "part", "partsupp", "supplier", "nation", "region"]
# What auto leaves to one node here (scale factor 0.1 in four files a table, two nodes of four
# threads each on one machine, placed as a thousand times the rows would be): this one is costed
# cheaper there, and the other twenty-one run across the nodes. Q17 and Q20 have a subquery that
# DuckDB works out as a CTE read twice; with a copy of its plan for each reader their scans run
# on both nodes, and the cost model takes that (Q2's CTE it keeps, and Q2 stays on one node).
# What the choices are at scale is measured on a real cluster, not here.
ONE_NODE_IS_CHEAPER = [2]


# Placed at the tables' own size on any build, and as a thousand times the rows would be on a test
# build (h.PLAN_AS_LARGE), where the choices of auto are the test's too.
@pytest.mark.serial
@pytest.mark.parametrize("as_large", [pytest.param(False, id="own_size"),
                                      pytest.param(True, id="as_large", marks=pytest.mark.test_hooks)])
def test_every_tpch_query_matches_one_node(launcher, pki, tmp_path, as_large):
    if as_large:
        h.assert_test_hooks()
    env = h.PLAN_AS_LARGE if as_large else None
    cluster_id = str(uuid.uuid4())
    port_a, port_b = free_port(), free_port()
    # Four threads and 4 GiB a node, whatever the machine has: the cost of a plan counts the
    # threads (with two a node nothing is left to one node here; with eight, or eighteen, more is).
    threads = ["--memory-limit", "4GiB", "--init-sql-commands", "SET threads=4"]
    a = start_node(launcher, cluster_id=cluster_id, node_name="node-a", pki=pki, cluster_port=port_a,
                   peers=[f"https://127.0.0.1:{port_b}"], env=env, args=threads)
    b = start_node(launcher, cluster_id=cluster_id, node_name="node-b", pki=pki, cluster_port=port_b,
                   peers=[f"https://127.0.0.1:{port_a}"], env=env, args=threads)
    assert eventually(check=lambda: alive_names(a) == {"node-a", "node-b"}), a.members()
    admin = a.running.admin()
    # The oracle is for the cluster's plans: the one-node race would answer the small ones.
    # And a plan waits for its sketches, so that EXPLAIN and the run after it plan from the
    # same ones (taken in the background, they can land between the two).
    admin.execute(sql="SET hardcharger.race_delay_ms = -1; SET hardcharger.ndv_background = false")
    admin.execute(sql="SET hardcharger.distribution = 'off'")
    admin.execute(sql="INSTALL tpch; LOAD tpch;")
    admin.execute(sql="CALL dbgen(sf = 0.1)")
    data = tmp_path / "tpch"
    data.mkdir()
    for table in TABLES:
        # Four files per table, however many threads the writer has.
        admin.execute(sql=f"COPY (SELECT *, hash(rowid) % 4 AS __part FROM {table}) TO '{data / table}' "
                          f"(FORMAT parquet, PARTITION_BY __part)")
        admin.execute(sql=f"DROP TABLE {table}")
        admin.execute(sql=f"CREATE VIEW {table} AS SELECT * FROM read_parquet('{data / table}/**/*.parquet', hive_partitioning = false)")
    queries = admin.rows(sql="SELECT query_nr, query FROM tpch_queries() ORDER BY query_nr")
    assert len(queries) == 22
    distributed_queries, same, reasons, explained = [], [], {}, {}
    for row in queries:
        number, query = row["query_nr"], row["query"]
        admin.execute(sql="SET hardcharger.distribution = 'off'")
        expected = admin.rows(sql=query)
        admin.execute(sql="SET hardcharger.distribution = 'auto'")
        plan = {r["item"]: r["value"] for r in admin.rows(sql=f"EXPLAIN DISTRIBUTED {query}")}
        before = sum(1 for r in a.running.log_records() if r.get("message") == "distributed")
        explained[number] = " ".join(plan.get(f"stage_{i}") or "" for i in range(1, int(plan.get("stages") or 0) + 1))
        print(f"Q{number}: would_distribute={plan['would_distribute']} stages={plan.get('stages')} {plan['reason'] or ''} {explained[number][:120]}", flush=True)
        actual = admin.rows(sql=query)
        assert actual == expected, (number, plan, actual[:3], expected[:3])
        same.append(number)
        ran_distributed = sum(1 for r in a.running.log_records() if r.get("message") == "distributed") > before
        assert ran_distributed == (plan["would_distribute"] == "true"), (number, plan)
        if ran_distributed:
            distributed_queries.append(number)
        else:
            reasons[number] = plan["reason"] or f"eligible, files={plan['files']}"
    assert same == list(range(1, 23))
    # Auto leaves to one node only what the planner can take but costs cheaper there: placed as
    # large, exactly the queries named above, and the rest ran across the nodes.
    assert all(reason == "one node is the cheaper plan" for reason in reasons.values()), reasons
    if as_large:
        assert sorted(reasons) == ONE_NODE_IS_CHEAPER, (distributed_queries, reasons)
        assert distributed_queries == [number for number in range(1, 23) if number not in ONE_NODE_IS_CHEAPER], distributed_queries
    # Under force every query runs across the nodes, with the same rows.
    exchanged = []
    for row in queries:
        number, query = row["query_nr"], row["query"]
        admin.execute(sql="SET hardcharger.distribution = 'off'")
        expected = admin.rows(sql=query)
        admin.execute(sql="SET hardcharger.distribution = 'force'")
        actual, document = run_query(session=admin, sql=query)
        assert actual.to_pylist() == expected, (number, actual.to_pylist()[:3], expected[:3])
        assert document.get("distribution"), (number, document)
        if "exchange" in [stage["kind"] for stage in document["distribution"]["stages"]]:
            exchanged.append(number)
    print("TPC-H queries with an exchange under force:", exchanged)
    print("TPC-H queries distributed:", distributed_queries, "left to one node:", reasons)


@pytest.mark.test_hooks
def test_a_decorrelated_subquery_reads_its_table_on_every_node(launcher):
    """TPC-H Q17 over Parquet on three nodes, placed as a large cluster would place it. DuckDB
    decorrelates its subquery into a CTE of lineitem joined with the wanted parts, read twice: by
    the outer rows, and for their part keys by the subquery's own scan of lineitem. Worked out
    once, the CTE's rows are on the asking node, and so is everything that reads them, that scan
    of the whole of lineitem included. Planned with a copy of the CTE's plan for each reader, every
    scan is on every node and the asking node only finishes the rows; the cost of the two plans
    decides, and says so. TPC-H Q2 has such a CTE too, where the copies cost more: it keeps it."""
    h.assert_test_hooks()
    data = h.tpch_data(scale=1, files=32)
    cluster = plan_cluster(launcher, env=dict(h.PLAN_AS_LARGE))
    try:
        h.attach_data(cluster, data, "parquet")
        session = cluster.nodes[0].running.admin()
        session.execute(sql="SET hardcharger.race_delay_ms = -1; SET hardcharger.ndv_background = false")
        sql = data["queries"][17]
        session.execute(sql="SET hardcharger.distribution = 'off'")
        expected, _, _ = h.run(session, sql)
        assert expected.num_rows == 1
        session.execute(sql="SET hardcharger.distribution = 'auto'")
        plan = h.explain(session, sql)
        placement = plan.get("placement") or ""
        assert plan.get("would_distribute") == "true", plan
        assert re.search(r"CTE \S+: each of its 2 readers has a copy of its plan \(estimated at [\d.]+ s, "
                         r"against [\d.]+ s with the CTE worked out once\)", placement), placement
        # Only the last stage, which finishes the rows, is on the asking node, and it reads no table.
        on_the_asking_node = [line for line in placement.split("\n") if "on the asking node" in line]
        assert len(on_the_asking_node) == 1 and on_the_asking_node[0].endswith("-> result"), placement
        # (The nodes' own SQL, where the asking node reads their rows as they come, is theirs.)
        merged = re.sub(r"hardcharger_cluster_fragments\('(?:[^']|'')*'", "hardcharger_cluster_fragments(''", plan["merge_sql"])
        assert "lineitem/" not in merged and "part/" not in merged, merged[:3000]
        actual, document, _ = h.run(session, sql)
        assert document.get("distribution"), document
        ok, why = h.compare(expected, actual, {"ordered": False, "limited": False, "keys": None})
        assert ok, why
        # Q2: the copies are costed, and the CTE is worked out once. The plan kept is the one made
        # before the copies were costed (not planned again): it runs, and gives one node's rows.
        q2 = data["queries"][2]
        session.execute(sql="SET hardcharger.distribution = 'off'")
        expected, _, _ = h.run(session, q2)
        session.execute(sql="SET hardcharger.distribution = 'force'")
        placement = h.explain(session, q2).get("placement") or ""
        assert re.search(r"CTE \S+: worked out once for its 2 readers \(estimated at [\d.]+ s, "
                         r"against [\d.]+ s with a copy of its plan for each\)", placement), placement
        actual, document, _ = h.run(session, q2)
        assert document.get("distribution"), document
        ok, why = h.compare(expected, actual, h.order_shape(session, q2, expected.schema.names))
        assert ok, why
    finally:
        cluster.stop()


@pytest.mark.serial
@pytest.mark.test_hooks
def test_the_decorrelated_semijoin_skips_only_an_identical_fact_scan(launcher, tmp_path):
    """Two fact reads suffice for the Q17 shape. The matching dimension rows include duplicates
    and NULLs. Keep the join that multiplies the output rows and the semi join feeding the average.
    Other files, another column, a pushed filter or null-safe equality retain all three reads."""
    h.assert_test_hooks()
    cluster = plan_cluster(launcher=launcher, env=dict(h.PLAN_AS_LARGE))
    try:
        session = cluster.nodes[0].running.admin()
        session.execute(sql="SET hardcharger.race_delay_ms=-1; SET hardcharger.ndv_background=false; "
                            "SET hardcharger.distribution='off'")
        for table, expression in (("facts", "i % 20011"), ("other", "i % 20011 + 1"), ("dims", "i % 47")):
            rows = 475 if table == "dims" else 120_000
            for part in range(1 if table == "dims" else 4):
                path = h.sql_literal(value=(tmp_path / f"{table}-{part}.parquet").as_posix())
                session.execute(sql=f"COPY (SELECT IF(i % 157 = 0, NULL, {expression}) AS id, "
                                    f"i % 20011 AS kind, i % 313 AS v, i % 7 AS x "
                                    f"FROM range({part * rows}, {(part + 1) * rows}) t(i)) TO {path} (FORMAT PARQUET)")
            files = h.sql_literal(value=(tmp_path / f"{table}-*.parquet").as_posix())
            session.execute(sql=f"CREATE VIEW {table} AS SELECT * FROM read_parquet({files})")

        for source, column, predicate, comparison, scans in (
            ("facts", "id", "", "=", 2),
            ("other", "id", "", "=", 3),
            ("facts", "kind", "", "=", 3),
            ("facts", "id", "AND f.x = 1", "=", 3),
            ("facts", "id", "", "IS NOT DISTINCT FROM", 3),
        ):
            sql = (f"SELECT count(*) AS n, sum(f.v) AS total FROM {source} f JOIN dims d ON f.id = d.id "
                   f"WHERE d.x = 3 {predicate} "
                   f"AND f.v < (SELECT avg(a.v) FROM facts a WHERE a.{column} {comparison} f.id)")
            session.execute(sql="SET hardcharger.distribution='off'")
            expected = session.rows(sql=sql)
            assert expected[0]["n"] > 0
            session.execute(sql="SET hardcharger.distribution='force'")
            placement = h.explain(session=session, sql=sql).get("placement") or ""
            assert "each of its 2 readers has a copy" in placement, placement
            # Only the fact files are split, the single dimension file stays local to each join.
            assert placement.count("scan read_parquet(...)") == scans, (sql, placement)
            actual, document, _ = h.run(session=session, sql=sql)
            assert document.get("distribution")
            assert actual.to_pylist() == expected, sql
    finally:
        cluster.stop()
