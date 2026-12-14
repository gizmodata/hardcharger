"""Stages that send their rows to other stages on the nodes (src/plan_stages.hpp, design §7):
a hash exchange puts the rows of a key on one node, a broadcast gives every node every row.
On the harness's TPC-H SF1 lake (32 files a table) and three nodes; the oracle is the same
server with hardcharger.distribution = 'off'."""

import re
import time
from pathlib import Path

import duckdb
import pytest

import cluster_harness as h
from conftest import TIMEOUT_SCALE
from test_cluster import eventually

pytestmark = [pytest.mark.serial]

# Makes a scan's rows slow to produce: a statement over it runs for seconds on every node.
SLOW = "length(md5(md5(md5(md5(md5(md5(l_comment))))))) = 32"


# How the rows move between the nodes: over the exchange port (direct), through a shared directory
# (object_store), and auto with a node that has no exchange port (it exchanges through the directory only).
MODES = {"direct": None, "object_store": lambda name: "object_store",
         "auto_with_a_node_unreachable": lambda name: "object_store" if name == "node-c" else "auto"}


# Through object storage a stage costs more (its manifest polled for), so the cost model plans fewer
# stages there. The tests whose plan must be the one the direct exchange gets (one exchange feeding
# another, a broadcast from the asking node) take it in every mode by costing that wait as nothing,
# which only a test build does (h.assert_test_hooks): through object storage they are marked
# test_hooks, and over the direct exchange, where there is no such wait, they run on any build.
PLANNED_AS_DIRECT = [pytest.param(mode, marks=[] if MODES[mode] is None else [pytest.mark.test_hooks]) for mode in MODES]


@pytest.fixture(scope="module", params=list(MODES))
def tpch(module_launcher, request):
    data = h.tpch_data(scale=1, files=32)
    cluster = h.start_cluster(module_launcher, count=3, threads=2, memory="2GiB",
                              env_for=lambda name: {"HARDCHARGER_PLACEMENT_OBJECT_STAGE_SECONDS": "0"},
                              exchange_mode="direct" if MODES[request.param] is None else None,
                              exchange_mode_for=MODES[request.param])
    cluster.mode = request.param
    h.attach_data(cluster, data, "lake")
    session = cluster.coordinator.running.admin()
    session.execute(sql="SET hardcharger.race_delay_ms = -1")
    # A plan waits for the distinct counts it asks for, so each test's plan is the one that knows its groups
    # (by default the first plans of a column keep the optimizer's guess while it is counted in the background).
    session.execute(sql="SET hardcharger.ndv_background = false")
    watchers = [node.running.admin() for node in cluster.nodes]
    yield cluster, session, watchers
    cluster.stop()


def one_node_and_cluster(session, sql: str):
    """`sql` on one node and over the nodes: (one node's rows, the cluster's rows, its plan, its record)."""
    session.execute(sql="SET hardcharger.distribution = 'off'")
    expected, _, _ = h.run(session, sql)
    session.execute(sql="SET hardcharger.distribution = 'force'")
    plan = h.explain(session, sql)
    actual, document, _ = h.run(session, sql)
    return expected.to_pylist(), actual.to_pylist(), plan, document


def stage_records(watcher) -> int:
    """The exchange stages a node holds, of any statement."""
    return watcher.rows(sql="SELECT stages FROM hardcharger_cluster_exchange_endpoint()")[0]["stages"]


def running(watcher) -> list:
    """Statements running on a node, other than the watcher's own."""
    return watcher.rows(sql="SELECT session_id, username FROM hardcharger_sessions() WHERE running AND NOT is_current")


def objects_left(cluster) -> list[str]:
    """What is left under the cluster's exchange location (object_store, auto)."""
    if not cluster.exchange_location:
        return []
    return sorted(str(p) for p in Path(cluster.exchange_location).rglob("*") if p.is_file())


def nothing_is_left(tpch) -> bool:
    cluster, _, watchers = tpch
    return eventually(check=lambda: all(stage_records(w) == 0 and not running(w) for w in watchers)
                      and not objects_left(cluster), timeout=10)


def left(tpch):
    cluster, _, watchers = tpch
    return [(stage_records(w), running(w)) for w in watchers], objects_left(cluster)


def through_objects(tpch) -> bool:
    return tpch[0].mode != "direct"


def assert_moved_as_configured(tpch, plan):
    """Through object storage, the plan's exchanges name an object-storage statement, and no node opened an
    exchange connection to another; in direct mode they run over the exchange port."""
    cluster = tpch[0]
    scans = re.findall(r"hardcharger_exchange_scan\('+(xpo?)-", " ".join(str(v) for v in plan.values()))
    assert scans and set(scans) == {"xpo" if through_objects(tpch) else "xp"}, (tpch[0].mode, scans)
    if through_objects(tpch):
        for node in cluster.nodes:
            assert not [r for r in node.running.log_records() if r.get("message") == "exchange connection up"], getattr(node, "name", node)


def kinds(document) -> list[str]:
    return [stage["kind"] for stage in document["distribution"]["stages"]]


def test_every_row_of_a_key_meets_on_one_node_through_a_hash_exchange(tpch):
    _, session, watchers = tpch
    # No node has all of an order's lines in its share of the files: each node sends its rows by key, and the
    # node that gets a key has every line of it, so its counts are final and it gives only its own top ten.
    sql = "SELECT l_orderkey, count(*) AS n, sum(l_quantity) AS quantity FROM lineitem GROUP BY l_orderkey ORDER BY n DESC, quantity DESC, l_orderkey LIMIT 10"
    expected, actual, plan, document = one_node_and_cluster(session, sql)
    assert len(expected) == 10 and expected[0]["n"] == 7, expected
    assert actual == expected
    placement = plan["placement"].splitlines()
    assert placement[0].startswith("stage 0:") and "on every node -> hash" in placement[0], plan["placement"]
    assert "on every node, reads 0 -> gather" in placement[1], plan["placement"]
    assert "sent between the nodes, from node-a, node-b, node-c" in plan["stage_1"], plan
    assert kinds(document) == ["exchange", "gather"], document["distribution"]["stages"]
    assert_moved_as_configured(tpch, plan)
    # Every node ran the sending stage, and says so.
    sending = document["distribution"]["stages"][0]["stage"]
    senders = sorted(f["node"] for f in document["distribution"]["fragments"] if f["stage"] == sending)
    assert senders == ["node-a", "node-b", "node-c"], document["distribution"]["fragments"]
    assert all(f["state"] == "succeeded" for f in document["distribution"]["fragments"]), document["distribution"]["fragments"]
    assert nothing_is_left(tpch), left(tpch)


@pytest.mark.parametrize("tpch", PLANNED_AS_DIRECT, indirect=True)
def test_one_exchange_can_feed_another(tpch):
    cluster, session, watchers = tpch
    if MODES[cluster.mode] is not None:
        h.assert_test_hooks()
    # The lines of an order meet on one node to be summed; each node then sums its orders per customer, and those
    # states are sent on to meet the customer's states from the other nodes (100,000 customers: too many to
    # combine on the asking node). The order key is grouped as a DOUBLE: the lake's lineitem and orders are
    # clustered on it, and grouped as it is, each node joins its key range of both with no exchange.
    sql = ("SELECT o_custkey, sum(quantity) AS q FROM (SELECT l_orderkey::DOUBLE AS l_orderkey, sum(l_quantity) AS quantity "
           "FROM lineitem GROUP BY 1) AS per_order JOIN orders ON o_orderkey = l_orderkey "
           "GROUP BY o_custkey ORDER BY q DESC, o_custkey LIMIT 5")
    expected, actual, plan, document = one_node_and_cluster(session, sql)
    assert len(expected) == 5 and expected[0]["q"] > 0, expected
    assert actual == expected
    assert kinds(document).count("exchange") >= 2 and kinds(document)[-1] == "gather", (plan["placement"], document["distribution"]["stages"])
    assert plan["placement"].startswith("stage 0:") and "on every node -> hash" in plan["placement"].splitlines()[0], plan["placement"]
    assert re.search(r"on every node, reads \d+ -> (hash|broadcast)", plan["placement"]), plan["placement"]
    assert_moved_as_configured(tpch, plan)
    assert nothing_is_left(tpch), left(tpch)


@pytest.mark.parametrize("tpch", PLANNED_AS_DIRECT, indirect=True)
def test_rows_only_the_asking_node_has_are_broadcast_to_every_node(tpch):
    cluster, session, watchers = tpch
    if MODES[cluster.mode] is not None:
        h.assert_test_hooks()
    # A table in the asking node's own database: no other node can read it, so its rows are sent to all of them,
    # and each joins its share of the orders with the whole of it.
    session.execute(sql="SET hardcharger.distribution = 'off'")
    session.execute(sql="CREATE OR REPLACE TABLE wanted AS SELECT i AS k, i % 7 AS grp FROM range(1, 150001) r(i) WHERE i % 3 = 1")
    sql = "SELECT w.grp, count(*) AS n, sum(o_totalprice) AS total FROM orders JOIN wanted w ON o_custkey = w.k GROUP BY w.grp ORDER BY w.grp"
    expected, actual, plan, document = one_node_and_cluster(session, sql)
    assert len(expected) == 7 and sum(row["n"] for row in expected) > 700_000, expected
    assert actual == expected
    placement = plan["placement"].splitlines()
    assert "on the asking node -> broadcast" in placement[0], plan["placement"]
    assert "on every node, reads 0 -> gather" in placement[1], plan["placement"]
    assert plan["stage_1"].endswith("sent between the nodes, from this node"), plan["stage_1"]
    assert kinds(document)[0] == "exchange", document["distribution"]["stages"]
    assert_moved_as_configured(tpch, plan)
    assert nothing_is_left(tpch), left(tpch)


@pytest.mark.parametrize("tpch", PLANNED_AS_DIRECT, indirect=True)
def test_a_sending_stage_that_fails_fails_the_statement_with_its_own_error(tpch):
    cluster, session, watchers = tpch
    if MODES[cluster.mode] is not None:
        h.assert_test_hooks()
    session.execute(sql="SET hardcharger.distribution = 'force'")
    sql = ("SELECT l_orderkey, count(*) AS n FROM lineitem "
           "WHERE CASE WHEN l_orderkey = 5999975 THEN error('order 5999975 is not counted') ELSE true END "
           "GROUP BY l_orderkey ORDER BY n DESC, l_orderkey LIMIT 3")
    assert "on every node -> hash" in h.explain(session, sql)["placement"]
    with pytest.raises(h.QueryFailure) as failure:
        h.run(session, sql)
    detail = str(failure.value)
    # What went wrong where it went wrong, not what the nodes that waited for its rows saw.
    assert "order 5999975 is not counted" in detail, detail
    assert "final frame" not in detail and "sent nothing" not in detail, detail
    assert nothing_is_left(tpch), left(tpch)
    # And the same statement without the failing row answers.
    expected, actual, _, _ = one_node_and_cluster(session, sql.replace("5999975", "-1"))
    assert actual == expected and len(expected) == 3


@pytest.mark.parametrize("tpch", PLANNED_AS_DIRECT, indirect=True)
def test_a_cancelled_statement_ends_its_stages_on_every_node(tpch):
    cluster, session, watchers = tpch
    if MODES[cluster.mode] is not None:
        h.assert_test_hooks()
    session.execute(sql="SET hardcharger.distribution = 'force'")
    sql = f"SELECT l_orderkey, count(*) AS n FROM lineitem WHERE {SLOW} GROUP BY l_orderkey ORDER BY n DESC, l_orderkey LIMIT 10"
    assert "on every node -> hash" in h.explain(session, sql)["placement"]
    response = session.submit(sql=sql, headers={"Prefer": "respond-async"})
    statement_id = response.json()["statement_id"]
    # Cancelled while every node holds the statement's stages and sends.
    assert eventually(check=lambda: all(stage_records(w) >= 1 and running(w) for w in watchers[1:]), timeout=20), \
        [(stage_records(w), running(w)) for w in watchers]
    began = time.monotonic()
    response = session.http.post(url=f"{session.url}/statements/{statement_id}/cancel", headers=session.headers())
    assert response.status_code == 202, response.text
    document = session.wait_done(statement_id=statement_id, timeout=60 * TIMEOUT_SCALE)
    assert document["state"] == "cancelled", document
    assert time.monotonic() - began < 5 * TIMEOUT_SCALE
    assert nothing_is_left(tpch), left(tpch)
    # The cluster answers after it, through an exchange too.
    sql = "SELECT l_orderkey, count(*) AS n FROM lineitem GROUP BY l_orderkey ORDER BY n DESC, l_orderkey LIMIT 3"
    expected, actual, _, document = one_node_and_cluster(session, sql)
    assert actual == expected and len(expected) == 3 and kinds(document)[0] == "exchange"


def specs_posted(watcher) -> int:
    return watcher.rows(sql="SELECT stage_specs_posted FROM hardcharger_cluster_exchange_endpoint()")[0]["stage_specs_posted"]


def test_a_plan_too_wide_for_a_request_header_sends_its_stage_specs_apart(tpch, tmp_path):
    _, session, watchers = tpch
    # Fifteen hundred columns cross a hash exchange (the state of each column's own aggregate, where the nodes
    # aggregate their rows before they send them): each stage's spec (every column's name and type) is
    # far past what a request's headers carry (16 KiB), so the coordinator posts the specs, the claims carry
    # their hashes, and the nodes ask the coordinator for them.
    width = 1500
    con = duckdb.connect()
    columns = ", ".join(f"(i * {j % 97 + 1}) % 1000 AS v{j}" for j in range(width))
    for f in range(3):
        con.execute(f"COPY (SELECT i % 20000 AS k, {columns} FROM range({f * 20000}, {(f + 1) * 20000}) t(i)) "
                    f"TO '{tmp_path / f'wide-{f}.parquet'}' (FORMAT parquet)")
    con.close()
    widest = "greatest(" + ", ".join(f"max(v{j}) + {j}" for j in range(width)) + ")"
    sql = (f"SELECT k, {widest} AS widest, count(*) AS n FROM read_parquet('{tmp_path / 'wide-*.parquet'}') "
           f"GROUP BY k ORDER BY widest DESC, k LIMIT 5")
    posted = specs_posted(watchers[0])
    expected, actual, plan, document = one_node_and_cluster(session, sql)
    assert len(expected) == 5, expected
    assert actual == expected
    assert "on every node -> hash" in plan["placement"].splitlines()[0], plan["placement"]
    assert kinds(document)[0] == "exchange", document["distribution"]["stages"]
    assert all(f["state"] == "succeeded" for f in document["distribution"]["fragments"]), document["distribution"]["fragments"]
    # The coordinator posted the sending and the reading stage's specs (and the one that ends the statement).
    assert specs_posted(watchers[0]) >= posted + 2, (posted, specs_posted(watchers[0]), plan["placement"])
    assert nothing_is_left(tpch), left(tpch)


def test_only_the_clusters_nodes_read_a_posted_stage_spec(tpch):
    cluster, session, _ = tpch
    asks = "SELECT * FROM hardcharger_exchange_stage_spec('00')"
    # An administrator's session is not a node's: refused whatever the hash, on any node.
    for who in (cluster.coordinator.running.admin(), cluster.nodes[1].running.admin()):
        problem = who.error(sql=asks)
        assert problem and problem["code"] == "permission_denied", problem
        assert "only the cluster's nodes" in problem["detail"], problem
    # Where the statement must be distributed it is not even asked: a function of the server
    # answers on the node that is asked.
    session.execute(sql="SET hardcharger.distribution = 'force'")
    assert "it calls hardcharger_exchange_stage_spec()" in session.error(sql=asks)["detail"]


# Golden plans of the cost model (src/plan/cost.hpp) on the TPC-H lake, the distinct counts known.

def test_a_list_of_constant_values_is_computed_on_every_node_not_sent(tpch):
    _, session, watchers = tpch
    sql = ("SELECT v.n, count(*) AS lines, sum(l_quantity) AS quantity FROM lineitem "
           "JOIN (VALUES (1, 'one'), (2, 'two'), (3, 'three')) v(k, n) ON l_linenumber = v.k GROUP BY v.n ORDER BY v.n")
    expected, actual, plan, document = one_node_and_cluster(session, sql)
    assert len(expected) == 3 and expected[0]["lines"] > 1_000_000, expected
    assert actual == expected
    assert "broadcast" not in plan["placement"], plan["placement"]
    assert plan["placement"].splitlines()[0].startswith("stage 0: partial AGGREGATE, on every node -> gather"), plan["placement"]
    assert kinds(document) == ["gather"], document["distribution"]["stages"]
    assert nothing_is_left(tpch), left(tpch)


def test_a_small_filtered_dimension_is_read_whole_on_every_node_not_sent(tpch):
    _, session, watchers = tpch
    # supplier and nation are small: each node reads them whole and joins its share of lineitem; neither they
    # nor their join (2,000 suppliers of one region) are sent from node to node.
    sql = ("SELECT n_name, count(*) AS lines, sum(l_extendedprice) AS price FROM lineitem JOIN supplier ON l_suppkey = s_suppkey "
           "JOIN nation ON s_nationkey = n_nationkey WHERE n_regionkey = 1 GROUP BY n_name ORDER BY n_name")
    expected, actual, plan, _ = one_node_and_cluster(session, sql)
    assert len(expected) == 5, expected
    assert actual == expected
    assert "broadcast" not in plan["placement"] and "-> hash" not in plan["placement"], plan["placement"]
    assert nothing_is_left(tpch), left(tpch)


def test_many_groups_are_aggregated_in_two_phases(tpch):
    _, session, watchers = tpch
    # 200,000 parts: each node aggregates its lines into states, the states of a part meet on one node, which
    # finishes them and keeps its top ten; the asking node gets thirty rows, not every part's states.
    sql = ("SELECT l_partkey, count(*) AS n, sum(l_quantity) AS quantity FROM lineitem GROUP BY l_partkey "
           "ORDER BY quantity DESC, l_partkey LIMIT 10")
    expected, actual, plan, document = one_node_and_cluster(session, sql)
    assert len(expected) == 10, expected
    assert actual == expected
    placement = plan["placement"].splitlines()
    assert placement[0].startswith("stage 0: partial AGGREGATE, on every node -> hash"), plan["placement"]
    assert "partial TOP_N, on every node, reads 0 -> gather" in placement[1], plan["placement"]
    assert kinds(document) == ["exchange", "gather"], document["distribution"]["stages"]
    assert nothing_is_left(tpch), left(tpch)
