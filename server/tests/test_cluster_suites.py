"""The planner's correctness harness, read side: TPC-H, TPC-DS and a ClickBench-shaped `hits`
on a cluster of three nodes, each query compared with one-node DuckDB in the same server
(cluster_harness.check_query: row count, order-independent checksum, order keys, LIMIT ties).

Sweeps (HARDCHARGER_HARNESS_SWEEP):
- `quick` (default; where CI is set, `off` unless asked for: CI runs the sweep in a step of
  its own, through planner_sweep_gate.py, which names the level and fails unless every case
  ran and passed): a handful of queries per suite, lake source, the `small` variant.
- `full`: every query (22 + 99 + 43) x both sources (lake: clustered lineitem/orders/hits;
  parquet: every table shuffled) x two variants (`small`: 2 threads, 1 GiB per node;
  `lowthreads`: 1 thread, 512 MiB per node, so joins and aggregates spill).
HARDCHARGER_HARNESS_SF: TPC-H/TPC-DS scale factor (default 1; 10 is the opt-in bigger run),
HARDCHARGER_HARNESS_FILES: files per table (default 32), HARDCHARGER_HARNESS_HITS: hits rows
(default 2,000,000), HARDCHARGER_HARNESS_SUITES: a comma list to run (tpch,tpcds,clickbench),
HARDCHARGER_HARNESS_QUERIES: a comma list of query numbers to run (overrides the sweep's).
HARDCHARGER_HARNESS_REPORT: where the JSON (and .txt) summary goes.

Run (serial: each case owns the whole cluster; the data is generated once and cached):
    .venv/bin/python -m pytest -n 0 -s test_cluster_suites.py
    HARDCHARGER_HARNESS_SWEEP=full .venv/bin/python -m pytest -n 0 -s test_cluster_suites.py

A case passes when the cluster's answer equals one node's, distributed or not ("pass" when
force distributed it, "pass-one-node" when force refused it and auto ran it on one node).
A wrong answer or a cluster-only error fails. Known wrong answers are listed in KNOWN_WRONG
as strict xfails, so they flip when the planner is fixed.
"""

import os
import pathlib
import tempfile

import pytest

import cluster_harness as h
from conftest import Launcher

pytestmark = [pytest.mark.serial]

SWEEP = os.environ.get("HARDCHARGER_HARNESS_SWEEP", "off" if os.environ.get("CI") else "quick")
if SWEEP == "off":
    # CI's general passes leave it out (they would generate TPC-DS and need ClickBench's statements):
    # its own step runs it (planner_sweep_gate.py), where a sweep that is off is a failure.
    pytest.skip("the planner sweep runs in a CI step of its own (planner_sweep_gate.py): "
                "set HARDCHARGER_HARNESS_SWEEP=quick or full", allow_module_level=True)
SF = float(os.environ.get("HARDCHARGER_HARNESS_SF", "1"))
FILES = int(os.environ.get("HARDCHARGER_HARNESS_FILES", "32"))
HITS = int(os.environ.get("HARDCHARGER_HARNESS_HITS", "2000000"))
SUITES = os.environ.get("HARDCHARGER_HARNESS_SUITES", "tpch,tpcds,clickbench").split(",")
ONLY = [int(q) for q in os.environ.get("HARDCHARGER_HARNESS_QUERIES", "").split(",") if q.strip()]
REPORT = pathlib.Path(os.environ.get("HARDCHARGER_HARNESS_REPORT",
                                     pathlib.Path(tempfile.gettempdir()) / "hardcharger-harness-report.json"))

QUICK = {"tpch": [1, 3, 5, 9, 13, 18, 21, 22], "tpcds": [3, 7, 19, 42, 52, 55, 64, 72],
         "clickbench": [1, 5, 9, 13, 16, 23, 29, 34, 37, 43]}
ALL = {"tpch": range(1, 23), "tpcds": range(1, 100), "clickbench": range(1, 44)}
VARIANTS = {"small": {"threads": 2, "memory": "1GiB"}, "lowthreads": {"threads": 1, "memory": "512MiB"}}

# Wrong answers found against today's engine (dev/iterate 1870896c7). Each is a strict xfail:
# a fix makes the case pass and the strict xfail fail, so the entry must then be removed.
# Key: (suite, source, variant, query).
KNOWN_WRONG: dict = {}


def cases():
    sources = ["lake", "parquet"] if SWEEP == "full" else ["lake"]
    variants = list(VARIANTS) if SWEEP == "full" else ["small"]
    for suite in ("tpch", "tpcds", "clickbench"):
        if suite not in SUITES:
            continue
        numbers = ONLY or (ALL[suite] if SWEEP == "full" else QUICK[suite])
        for source in sources:
            for variant in variants:
                for number in numbers:
                    if number not in ALL[suite]:
                        continue
                    key = (suite, source, variant, number)
                    marks = [pytest.mark.xfail(strict=True, reason=KNOWN_WRONG[key])] if key in KNOWN_WRONG else []
                    yield pytest.param(*key, id=f"{suite}-{source}-{variant}-q{number:02d}", marks=marks)


class Clusters:
    """One live cluster at a time, for the (suite, source, variant) the next case needs."""

    def __init__(self, launcher):
        self.launcher = launcher
        self.key = None
        self.cluster = None
        self.session = None
        self.data = {}

    def get(self, suite, source, variant):
        key = (suite, source, variant)
        if key != self.key:
            if self.cluster:
                self.cluster.stop()
            self.key = None
            self.data[suite] = self.data.get(suite) or {
                "tpch": lambda: h.tpch_data(scale=SF, files=FILES),
                "tpcds": lambda: h.tpcds_data(scale=SF, files=FILES),
                "clickbench": lambda: h.clickbench_data(rows=HITS, files=FILES)}[suite]()
            options = {k: v for k, v in VARIANTS[variant].items() if k != "settings"}
            self.cluster = h.start_cluster(self.launcher, count=3, **options)
            h.attach_data(self.cluster, self.data[suite], source)
            self.session = self.cluster.coordinator.running.admin()
            for sql in VARIANTS[variant].get("settings", []):
                self.session.execute(sql=sql)
            # What the nodes really run with, for the report.
            self.settings = [n.running.admin().rows(sql="SELECT current_setting('threads') AS threads, "
                                                       "current_setting('memory_limit') AS memory_limit")[0]
                             for n in self.cluster.nodes]
            self.key = key
        return self.session, self.data[suite]


@pytest.fixture(scope="module")
def clusters(tmp_path_factory, request):
    launcher = Launcher(tmp_path=tmp_path_factory.mktemp("suites"))
    holder = Clusters(launcher)
    holder.report = []
    yield holder
    launcher.stop_all()
    text = h.write_report(REPORT, holder.report)
    reporter = request.config.pluginmanager.get_plugin("terminalreporter")
    if reporter:
        reporter.write_line("")
        for line in text.splitlines():
            reporter.write_line(line)
        reporter.write_line(f"harness report: {REPORT} (and {REPORT.with_suffix('.txt')})")


@pytest.mark.parametrize(("suite", "source", "variant", "number"), list(cases()))
def test_query_matches_one_node(clusters, suite, source, variant, number):
    session, data = clusters.get(suite, source, variant)
    case = {"id": f"{suite}-{source}-{variant}-q{number:02d}", "suite": suite, "source": source,
            "variant": variant, "query": number, "scale": SF if suite != "clickbench" else HITS, "files": FILES}
    case["node_settings"] = clusters.settings[0]
    clusters.report.append(case)
    try:
        case.update(h.check_query(session, data["queries"][number]))
    except Exception as error:  # the oracle itself failed, or the harness did
        case.update(status="harness-error", detail=str(error)[:1500])
        raise
    finally:
        h.write_report(REPORT, clusters.report)  # as it goes: a stopped sweep keeps its results
    print(f"{case['id']}: {case['status']} {case.get('mode')} {case.get('compare') or case.get('detail') or ''}", flush=True)
    assert case["status"] in ("pass", "pass-one-node"), case
    assert case.get("planner") == "plan", f"planned by {case.get('planner')}, not the plan-based planner: {case}"


def test_a_join_on_the_clustered_key_is_read_in_key_ranges(clusters):
    """The plan-based planner: the lake's lineitem and orders are clustered on the order key (each
    file holds one range of it), so a join of the two is cut into the same key ranges on every node,
    from the catalog's bounds of every file, and joined where the rows are. The Parquet copies are
    written hashed: the planner says they are not clustered and shares their files out instead.
    Both equal one node."""
    if "tpch" not in SUITES:
        pytest.skip("needs the TPC-H data")
    query = ("SELECT o_orderpriority, count(*) AS n, sum(l_extendedprice) AS total, max(l_orderkey) AS top "
             "FROM lineitem JOIN orders ON l_orderkey = o_orderkey WHERE l_shipdate < DATE '1996-01-01' "
             "GROUP BY o_orderpriority ORDER BY o_orderpriority")
    for source, clustered in (("lake", True), ("parquet", False)):
        session, _ = clusters.get("tpch", source, "small")
        session.execute(sql="SET hardcharger.race_delay_ms = -1")
        session.execute(sql="SET hardcharger.distribution = 'force'")
        try:
            plan = h.explain(session, query)
            assert plan.get("planner") == "plan" and plan.get("eligible") == "true", plan
            placement = plan["placement"]
            fragment = plan["fragment_sql"]
            # The groups are aggregated on the nodes (their number is not known: the estimate is
            # the join's rows), never gathered row by row.
            assert placement.startswith("stage 0: partial AGGREGATE, on every node -> gather"), placement
            assert "EXPORT_STATE" in fragment, fragment[-1500:]
            if clustered:
                assert "2 of 2 sources can be read in key ranges cut at " in placement, placement
                # Both tables in the nodes' statement, each by its range of the key: no file is named.
                assert "lineitem" in fragment and "orders" in fragment, fragment[:2000]
                assert 'filename COLLATE "binary" IN' not in fragment and " IS NULL))" in fragment, fragment[:2000]
            else:
                assert "no key ranges, the biggest source's files are not clustered on it" in placement, placement
                assert 'filename COLLATE "binary" IN' in fragment, fragment[:2000]
            case = h.check_query(session, query)
            assert case["status"] == "pass" and case["mode"] == "force" and case["rows"] == 5, case
        finally:
            session.execute(sql="SET hardcharger.distribution = 'auto'")

