"""What the SQL Monitor and the UI's progress panel and query timeline read of a statement the
plan-based planner distributes (three nodes): the statement's
distribution document. Every stage that runs on the nodes is in it under an id of its own (the
result statement reads several gather stages at once, and before this they all wrote one
entry, the last one hiding the others), with its kind, the optimizer's estimate and the runtime
filters it tests; a runtime filter built on the asking node alone is in it as that node's
fragment; and the fragments' states move while the statement runs."""

import time

import pytest

import cluster_harness as h
from conftest import PERF_SCALE
from test_cluster_runtime_filters import FILTERS_ALWAYS, assert_test_hooks, plan_cluster, write_facts

pytestmark = [pytest.mark.serial]


def watch(session, sql):
    """Submits `sql` and reads its document until it ends: (documents while it ran, final)."""
    response = session.submit(sql=sql, headers={"Prefer": "respond-async"})
    assert response.status_code in (200, 201, 202), response.text
    doc = response.json()
    seen = []
    deadline = time.monotonic() + 120 * PERF_SCALE
    while doc["state"] not in ("succeeded", "failed", "cancelled"):
        seen.append(doc)
        assert time.monotonic() < deadline, doc
        time.sleep(0.02)
        doc = session.status(statement_id=doc["statement_id"])
    assert doc["state"] == "succeeded", doc
    return seen, doc


def stages_of(distribution):
    return {s["stage"]: s for s in distribution["stages"]}


def by_stage(distribution):
    out = {}
    for fragment in distribution["fragments"]:
        out.setdefault(fragment["stage"], []).append(fragment)
    return out


@pytest.fixture(params=[False])
def cluster(request, launcher, tmp_path):
    cluster = plan_cluster(launcher, gathered=request.param, env=h.PLAN_AS_LARGE)  # 3,000,000 rows, placed as many more would be
    session = cluster.nodes[0].running.admin()
    files = h.sql_literal(write_facts(session, tmp_path / "facts", rows=3_000_000))
    session.execute(sql="CREATE TABLE wanted AS SELECT i AS k, i % 100 AS grp, 'w' || ((i // 100) % 10) AS label FROM range(100000) r(i)")
    session.execute(sql="SET hardcharger.race_delay_ms = -1")
    session.execute(sql="SET hardcharger.distribution = 'force'")
    yield session, files
    cluster.stop()


def test_each_stage_the_result_reads_is_shown_apart_on_every_node(cluster):
    session, files = cluster
    # Each branch is worth spreading over the nodes: four digests a row (0.18 s on three nodes, 0.40 s
    # with one branch on the asking node). Two counts of a few rows each are not (one node: 6 ms).
    heavy = "max(md5(md5(md5(md5(id::VARCHAR)))))"
    sql = (f"SELECT {heavy} AS n FROM read_parquet({files}) WHERE v <= 48 "
           f"UNION ALL SELECT {heavy} FROM read_parquet({files}) WHERE v > 48")
    placement = h.explain(session, sql).get("placement") or ""
    assert placement.count("on every node -> gather") == 2, placement
    _, final = watch(session, sql)
    distribution = final["distribution"]
    stages = stages_of(distribution)
    assert len(stages) == 2, stages
    assert distribution["planner"] == "plan"
    fragments = by_stage(distribution)
    for stage_id, stage in stages.items():
        assert stage_id.endswith(("-s0", "-s1")), stage_id
        assert stage["kind"] == "gather" and stage["what"] == "partial AGGREGATE", stage
        assert stage["estimated_rows"] >= 1 and stage["started_at"] <= stage["finished_at"], stage
        assert sorted(f["node"] for f in fragments[stage_id]) == ["node-a", "node-b", "node-c"], fragments[stage_id]
        assert all(f["state"] == "succeeded" and f["statement_id"] for f in fragments[stage_id]), fragments[stage_id]
    assert "" not in fragments
    assert distribution["state"] == "merging", distribution["state"]
    # The coordinator's merge names each stage it reads by its id.
    merge = [s for s in distribution["internal_sql"] if s["kind"] == "merge"]
    assert merge and all(stage_id in merge[0]["sql"] for stage_id in stages), merge


# Nodes that send each other no rows: the big side moves to the asking node, behind a filter of the wanted keys.
@pytest.mark.parametrize("cluster", [True], indirect=True)
def test_a_runtime_filter_built_here_and_the_stage_that_tests_it_are_both_shown(cluster):
    session, files = cluster
    sql = (f"SELECT w.label, count(*) AS n, sum(f.v) AS total FROM read_parquet({files}) f "
           f"JOIN wanted w ON f.k = w.k WHERE w.grp = 3 GROUP BY w.label")
    _, final = watch(session, sql)
    distribution = final["distribution"]
    stages = stages_of(distribution)
    filters = [s for s in stages.values() if s.get("kind") == "runtime filter"]
    gathers = [s for s in stages.values() if s.get("kind") == "gather"]
    assert len(filters) == 1 and len(gathers) == 1, stages
    assert filters[0]["on_nodes"] is False and filters[0]["stage"].endswith("-rf0"), filters[0]
    assert gathers[0]["filters"] == [filters[0]["stage"]], gathers[0]
    assert filters[0]["finished_at"] <= gathers[0]["started_at"], stages
    fragments = by_stage(distribution)
    assert [(f["node"], f["state"], f["rows"]) for f in fragments[filters[0]["stage"]]] == [("node-a", "succeeded", 1)]
    assert sorted(f["node"] for f in fragments[gathers[0]["stage"]]) == ["node-a", "node-b", "node-c"]


def test_fragment_states_move_while_the_statement_runs(cluster):
    session, files = cluster
    # Long enough on two threads a node to be seen running (hash of a long string unique to each row).
    sql = f"SELECT k % 7 AS g, sum(hash(repeat(id::VARCHAR, 60))) AS h FROM read_parquet({files}) GROUP BY ALL"
    seen, final = watch(session, sql)
    done = []
    for doc in seen:
        distribution = doc.get("distribution")
        if not distribution:
            continue
        fragments = distribution["fragments"]
        done.append(sum(f["state"] == "succeeded" for f in fragments) / len(fragments))
        assert all(f["stage"].startswith("st-") for f in fragments), fragments
    assert any(d < 1 for d in done), done  # seen before every node had finished
    assert done == sorted(done), done  # never back
    assert all(f["state"] == "succeeded" for f in final["distribution"]["fragments"])
    assert len(final["distribution"]["fragments"]) == 3


# Nodes that send each other rows: a runtime filter one side's exchange sink builds, and the stage that tests it.
@pytest.mark.test_hooks
def test_a_runtime_filter_an_exchange_sink_builds_and_the_stage_that_tests_it_are_both_shown(launcher):
    # The filter costs more than it saves on three local nodes: the test hook takes it anyway.
    assert_test_hooks()
    data = h.tpch_data(scale=1, files=32)
    cluster = plan_cluster(launcher, env={FILTERS_ALWAYS: "1"})
    try:
        h.attach_data(cluster, data, "parquet")
        session = cluster.nodes[0].running.admin()
        session.execute(sql="SET hardcharger.race_delay_ms = -1; SET hardcharger.ndv_background = false; "
                            "SET hardcharger.distribution = 'force'")
        _, final = watch(session, data["queries"][21])
        distribution = final["distribution"]
        stages = stages_of(distribution)
        tested = [s for s in stages.values() if s.get("filters")]
        assert len(tested) == 1 and tested[0]["kind"] == "exchange", stages
        # No stage of its own reads the build side again: the merged filter (`-rf<n>`) is that of stage n, whose
        # exchange's sink built it.
        assert not [s for s in stages.values() if s.get("kind") == "runtime filter"], stages
        assert all("-rf" in f for f in tested[0]["filters"]), tested[0]
        built = [stages.get(f.replace("-rf", "-s")) for f in tested[0]["filters"]]
        assert len(built) == 1 and built[0] and built[0]["kind"] == "exchange", (tested[0], stages)
        assert built[0]["finished_at"] <= tested[0]["started_at"], (built[0], tested[0])
        fragments = by_stage(distribution)
        for stage in (built[0], tested[0]):
            assert sorted(f["node"] for f in fragments[stage["stage"]]) == ["node-a", "node-b", "node-c"], fragments[stage["stage"]]
            assert all(f["state"] == "succeeded" for f in fragments[stage["stage"]])
    finally:
        cluster.stop()
