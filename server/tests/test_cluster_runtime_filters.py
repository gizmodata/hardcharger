"""Runtime filters on the plan-based planner (src/cluster_runtime_filter.hpp, design §8.2):
when a join side's rows leave their nodes and the join drops the ones that match nothing,
a filter of the other side's keys is built first and the moving rows that fail it never
leave. Three nodes run it; the oracle is the same server with
hardcharger.distribution = 'off'; hardcharger.exchange_bloom switches the filters."""

import re

import pytest

import cluster_harness as h

pytestmark = [pytest.mark.serial]


# A test build's hook (-DHARDCHARGER_TEST_HOOKS=ON): every runtime filter the plan's shapes allow is
# taken, whatever the cost says. For tests of what a filter does where, on three local nodes, it never
# pays (TPC-H Q21's sink filter: 0.21 s against 0.18 s without).
FILTERS_ALWAYS = "HARDCHARGER_TEST_RUNTIME_FILTERS_ALWAYS"


assert_test_hooks = h.assert_test_hooks


def plan_cluster(launcher, gathered: bool = False, env: dict | None = None):
    """`gathered`: nodes that send each other no rows (cluster_exchange_mode direct, and node-b opens no
    exchange port: it exchanges through object storage only), so a side of a join that must move is
    gathered to the asking node. Where they do, a table only the asking node has is sent to every node
    instead, and nothing of the big side moves. Debug logs: the rows each stage sent."""
    return h.start_cluster(launcher, count=3, threads=2, memory="1GiB",
                           exchange_mode_for=(lambda name: "object_store" if name == "node-b" else "direct") if gathered else None,
                           env_for=lambda name: {"HARDCHARGER_LOG_LEVEL": "debug", **(env or {})})


def rows_sent(cluster, since: list[int]) -> tuple[dict, list[int]]:
    """The rows the nodes' stages sent each other (their debug log records) since `since` (each node's count
    of records), by stage ("s<id>"), and the counts now."""
    sent, now = {}, []
    for node, seen in zip(cluster.nodes, since):
        records = node.running.log_records()
        now.append(len(records))
        for record in records[seen:]:
            if record.get("message") == "exchange stage session ended" and "rows_sent" in record:
                sent[record["role"]] = sent.get(record["role"], 0) + int(record["rows_sent"])
    return sent, now


def write_facts(session, directory, *, files: int = 6, rows: int = 300_000) -> str:
    """`rows` rows over `files` Parquet files, keys k spread over 0..99999."""
    directory.mkdir(parents=True, exist_ok=True)
    per = rows // files
    for f in range(files):
        session.execute(sql=f"COPY (SELECT i AS id, (i * 7919) % 100000 AS k, i % 97 AS v FROM range({f * per}, {(f + 1) * per}) r(i)) "
                            f"TO {h.sql_literal(str(directory / f'part-{f}.parquet'))} (FORMAT parquet)")
    return str(directory / "*.parquet")


def fragment_rows(document) -> int:
    """The rows the statement's fragments sent to the asking node, all nodes together."""
    distribution = document.get("distribution") or {}
    return sum(int(f.get("rows") or 0) for f in distribution.get("fragments", []))


def test_a_moving_side_drops_rows_that_cannot_join_before_they_leave(launcher, tmp_path):
    cluster = plan_cluster(launcher, gathered=True)
    session = cluster.nodes[0].running.admin()
    files = write_facts(session, tmp_path / "facts")
    # A table only the asking node has (its own database): the shared-out side moves to it.
    # One group of a hundred is wanted: 1,000 keys, which 3,000 fact rows have.
    session.execute(sql="CREATE TABLE wanted AS SELECT i AS k, i % 100 AS grp, 'w' || ((i // 100) % 10) AS label FROM range(100000) r(i)")
    sql = (f"SELECT w.label, count(*) AS n, sum(f.v) AS total FROM read_parquet({h.sql_literal(files)}) f "
           f"JOIN wanted w ON f.k = w.k WHERE w.grp = 3 GROUP BY w.label")
    session.execute(sql="SET hardcharger.distribution = 'off'")
    expected, _, _ = h.run(session, sql)
    assert expected.num_rows == 10
    session.execute(sql="SET hardcharger.race_delay_ms = -1")
    session.execute(sql="SET hardcharger.distribution = 'force'")
    results = {}
    for bloom in ("false", "true"):
        session.execute(sql=f"SET hardcharger.exchange_bloom = {bloom}")
        plan = h.explain(session, sql)
        actual, document, _ = h.run(session, sql)
        ok, why = h.compare(expected, actual, {"ordered": False, "limited": False, "keys": None})
        assert ok, why
        results[bloom] = (plan.get("placement") or "", fragment_rows(document), document)
    print({k: (v[0], v[1]) for k, v in results.items()})
    assert "tests filters" not in results["false"][0], results["false"][0]
    assert "runtime filter" in results["true"][0] and "tests filters" in results["true"][0], results["true"][0]
    # Without the filter every fact row moves; with it, about the 3,000 that join.
    assert results["false"][1] >= 300_000, results["false"][2].get("distribution")
    assert 3_000 <= results["true"][1] < 4_000, results["true"][2].get("distribution")



@pytest.mark.test_hooks
def test_a_sink_filter_read_through_a_join_drops_the_lines_of_orders_it_never_sent(launcher):
    """Nodes that send each other rows. TPC-H Q21 over Parquet: lineitem again (EXISTS) moves by hash of the
    order key to the stage that joins it with the suppliers' late lines of finished orders, which that stage
    joins to orders. No exchange sends those keys alone, but the late lines' exchange sends a superset of
    them: its sink builds a filter of the keys it sends, sized for all of them, and lineitem's stage drops
    the lines of every other order before they leave their node. The filter costs more than it saves on
    three local nodes: the test hook takes it anyway (a test build)."""
    assert_test_hooks()
    data = h.tpch_data(scale=1, files=32)
    cluster = plan_cluster(launcher, env={FILTERS_ALWAYS: "1"})
    h.attach_data(cluster, data, "parquet")
    session = cluster.nodes[0].running.admin()
    sql = data["queries"][21]
    session.execute(sql="SET hardcharger.distribution = 'off'")
    expected, _, _ = h.run(session, sql)
    assert expected.num_rows == 100
    session.execute(sql="SET hardcharger.race_delay_ms = -1")
    session.execute(sql="SET hardcharger.ndv_background = false")  # the plan waits for its sketches: one plan
    session.execute(sql="SET hardcharger.distribution = 'force'")
    results = {}
    since = [len(n.running.log_records()) for n in cluster.nodes]
    for bloom in ("false", "true"):
        session.execute(sql=f"SET hardcharger.exchange_bloom = {bloom}")
        placement = h.explain(session, sql).get("placement") or ""
        _, since = rows_sent(cluster, since)
        actual, document, _ = h.run(session, sql)
        ok, why = h.compare(expected, actual, {"ordered": True, "limited": False, "keys": None})
        assert ok, why
        sent, since = rows_sent(cluster, since)
        results[bloom] = (placement, sent, document)
    print({k: (v[0], v[1]) for k, v in results.items()})
    plain, filtered = results["false"][0], results["true"][0]
    assert "-> hash" in plain and "building a runtime filter" not in plain and "tests filters" not in plain, plain
    built = re.search(r"stage (\d+): [^\n]*-> hash building a runtime filter", filtered)
    assert built and re.search(rf"tests filters {built.group(1)} -> hash", filtered), filtered
    assert "runtime filter of" not in filtered, "no stage of its own reads the build side again\n" + filtered
    # lineitem's 6,001,215 lines move whole without the filter; with it, only those of the orders the late
    # lines' exchange sent (about 150,000 lines of a tenth of the orders): some 740,000, not all of them (a
    # filter sized for the build side's fewer keys is full, and lets every line through).
    assert max(results["false"][1].values()) >= 6_000_000, results["false"][1]
    probing = re.search(r"stage (\d+): [^\n]*tests filters", filtered).group(1)
    assert 100_000 < results["true"][1]["s" + probing] < 1_500_000, results["true"][1]
    # The probing stage is shown with the filter it tested, merged on the asking node before it started.
    stages = (results["true"][2].get("distribution") or {}).get("stages") or []
    tested = [stage for stage in stages if stage.get("filters")]
    assert len(tested) == 1 and tested[0].get("kind") == "exchange", stages


@pytest.mark.test_hooks
def test_a_filter_built_by_a_stage_of_its_own_is_tested_by_rows_that_move_by_hash(launcher):
    """Nodes that send each other rows. TPC-H Q19 over Parquet, as a large cluster plans it: the wanted
    parts' keys make a filter in a stage of their own on every node, merged on the asking node, and
    lineitem's stage tests each node's copy of it before its lines move by hash to the join. Each node
    keeps the filter once for the statement and its lines carry the number it is kept under (the unit
    tests measure what that holds). On three local nodes the filter costs more than it saves: the test
    hook takes it anyway (a test build)."""
    assert_test_hooks()
    data = h.tpch_data(scale=1, files=32)
    cluster = plan_cluster(launcher, env={FILTERS_ALWAYS: "1"})
    h.attach_data(cluster, data, "parquet")
    session = cluster.nodes[0].running.admin()
    sql = data["queries"][19]
    session.execute(sql="SET hardcharger.distribution = 'off'")
    expected, _, _ = h.run(session, sql)
    assert expected.num_rows == 1 and expected.column(0)[0].as_py() is not None
    session.execute(sql="SET hardcharger.race_delay_ms = -1; SET hardcharger.ndv_background = false; "
                        "SET hardcharger.distribution = 'force'")
    results = {}
    since = [len(n.running.log_records()) for n in cluster.nodes]
    for bloom in ("false", "true"):
        session.execute(sql=f"SET hardcharger.exchange_bloom = {bloom}")
        plan = h.explain(session, sql)
        _, since = rows_sent(cluster, since)
        actual, _, _ = h.run(session, sql)
        ok, why = h.compare(expected, actual, {"ordered": True, "limited": False, "keys": None})
        assert ok, why
        sent, since = rows_sent(cluster, since)
        results[bloom] = (plan.get("placement") or "", sent, plan)
    print({k: (v[0], v[1]) for k, v in results.items()})
    plain, filtered = results["false"][0], results["true"][0]
    assert "-> hash" in plain and "runtime filter" not in plain and "tests filters" not in plain, plain
    built = re.search(r"stage (\d+): runtime filter of FILTER, on every node -> gather", filtered)
    probing = re.search(r"stage (\d+): FILTER, on every node, tests filters (\d+) -> hash", filtered)
    assert built and probing and probing.group(2) == built.group(1), filtered
    # The test, as every node's task has it: the filter kept once, its number beside the lines.
    assert re.search(r"hardcharger_runtime_filter_contains\(\(SELECT hardcharger_runtime_filter_keep\(f\) FROM ",
                     str(results["true"][2])), results["true"][2]
    # Fewer lines leave their nodes with the filter than without it.
    lines = "s" + probing.group(1)
    assert 0 < results["true"][1][lines] < max(results["false"][1].values()) / 5, (results["true"][1], results["false"][1])


def test_a_side_whose_partner_the_reading_stage_joins_moves_whole(launcher):
    """Nodes that send each other rows. TPC-H Q21 over Parquet: lineitem again (EXISTS) moves by hash of the
    order key to the stage that joins it with the suppliers' late lines of finished orders and with orders.
    The sink of the late lines' exchange could build a filter of that partner's keys, but lineitem's stage
    would then start only once that exchange has ended, and on three nodes that send each other rows that
    costs more than moving 6M narrow lines saves (TPC-H SF1: 0.21 s against 0.18 s). lineitem's lines move
    whole, with runtime filters on or off, and the answer is the one-node one."""
    data = h.tpch_data(scale=1, files=32)
    cluster = plan_cluster(launcher)
    h.attach_data(cluster, data, "parquet")
    session = cluster.nodes[0].running.admin()
    sql = data["queries"][21]
    session.execute(sql="SET hardcharger.distribution = 'off'")
    expected, _, _ = h.run(session, sql)
    assert expected.num_rows == 100
    session.execute(sql="SET hardcharger.race_delay_ms = -1")
    session.execute(sql="SET hardcharger.ndv_background = false")  # the plan waits for its sketches: one plan
    session.execute(sql="SET hardcharger.distribution = 'force'")
    since = [len(n.running.log_records()) for n in cluster.nodes]
    for bloom in ("false", "true"):
        session.execute(sql=f"SET hardcharger.exchange_bloom = {bloom}")
        placement = h.explain(session, sql).get("placement") or ""
        _, since = rows_sent(cluster, since)
        actual, _, _ = h.run(session, sql)
        ok, why = h.compare(expected, actual, {"ordered": True, "limited": False, "keys": None})
        assert ok, why
        sent, since = rows_sent(cluster, since)
        print(bloom, placement, sent)
        assert "building a runtime filter" not in placement and "tests filters" not in placement, placement
        moving = re.search(r"stage (\d+): [^\n]*-> hash, about 6\d{6} rows", placement)
        assert moving, placement
        assert sent.get("s" + moving.group(1), 0) >= 6_000_000, sent


@pytest.mark.test_hooks
def test_the_test_hook_alone_takes_a_filter_the_cost_refuses(launcher):
    """TPC-H Q21 over Parquet on three nodes that send each other rows: without the hook's variable, a
    test build plans what a release does (no filter: it would cost more than it saves); with it, the
    sink filter of the late lines' keys is built and lineitem's stage tests it."""
    assert_test_hooks()
    data = h.tpch_data(scale=1, files=32)
    sql = data["queries"][21]
    for always, built in ((False, False), (True, True)):
        cluster = plan_cluster(launcher, env={FILTERS_ALWAYS: "1"} if always else None)
        try:
            h.attach_data(cluster, data, "parquet")
            session = cluster.nodes[0].running.admin()
            session.execute(sql="SET hardcharger.race_delay_ms = -1; SET hardcharger.ndv_background = false; "
                                "SET hardcharger.distribution = 'force'; SET hardcharger.exchange_bloom = true")
            placement = h.explain(session, sql).get("placement") or ""
            assert ("building a runtime filter" in placement) == built, placement
            assert ("tests filters" in placement) == built, placement
        finally:
            cluster.stop()


def test_a_scan_filtered_only_by_is_not_null_is_costed_whole(launcher):
    """TPC-H Q21 over Parquet: the EXISTS side's lineitem scan carries only IS NOT NULL filters on its join
    keys, which the optimizer takes to keep a fifth of the rows (1.2M of 6M). They keep every row: the
    placement costs the stage that moves them by hash at the table's 6M rows."""
    data = h.tpch_data(scale=1, files=32)
    cluster = plan_cluster(launcher)
    h.attach_data(cluster, data, "parquet")
    session = cluster.nodes[0].running.admin()
    session.execute(sql="SET hardcharger.ndv_background = false")
    session.execute(sql="SET hardcharger.distribution = 'force'")
    placement = h.explain(session, data["queries"][21]).get("placement") or ""
    rows = [int(n) for n in re.findall(r"^stage \d+: [^\n]*-> hash, about (\d+) rows", placement, flags=re.M)]
    assert any(5_900_000 <= n <= 6_100_000 for n in rows), placement


@pytest.mark.test_hooks
def test_no_filter_is_planned_from_a_side_whose_rows_are_a_guess(launcher):
    """TPC-H Q17 and Q21 over Parquet on eight nodes, placed as a large cluster would place them
    (h.PLAN_AS_LARGE). Each had a runtime filter whose build side's rows are an estimate: Q17's
    parts of one brand and container (a filter the optimizer guesses: about 1,000 rows, whatever the
    scale), Q21's late lines of one nation's suppliers joined with their orders (a join's estimate).
    The filter is sized for those rows; where they are many more, it fills and lets every row
    through, and the probe side, moved by hash to meet it, moves whole after waiting for it. At
    scale factor 1000 on eight nodes that made Q17 21 s and Q21 20 s, against 5.1 s and 8.8 s
    without, where neither side of the probe's join moves. Costed as the mean of the filter as
    estimated and filled, neither is planned; both give one node's rows."""
    assert_test_hooks()
    data = h.tpch_data(scale=1, files=32)
    cluster = h.start_cluster(launcher, count=8, threads=2, memory="1GiB", env_for=lambda name: dict(h.PLAN_AS_LARGE))
    try:
        h.attach_data(cluster, data, "parquet")
        session = cluster.nodes[0].running.admin()
        session.execute(sql="SET hardcharger.race_delay_ms = -1; SET hardcharger.ndv_background = false; "
                            "SET hardcharger.exchange_bloom = true")
        for query in (17, 21):
            sql = data["queries"][query]
            session.execute(sql="SET hardcharger.distribution = 'off'")
            expected, _, _ = h.run(session, sql)
            assert expected.num_rows > 0, query
            session.execute(sql="SET hardcharger.distribution = 'auto'")
            plan = h.explain(session, sql)
            placement = plan.get("placement") or ""
            assert plan.get("would_distribute") == "true", (query, plan)
            assert "runtime filter" not in placement and "tests filters" not in placement, (query, placement)
            actual, document, _ = h.run(session, sql)
            assert document.get("distribution"), (query, document)
            ok, why = h.compare(expected, actual, h.order_shape(session, sql, expected.schema.names))
            assert ok, (query, why)
    finally:
        cluster.stop()
