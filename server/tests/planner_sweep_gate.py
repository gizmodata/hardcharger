"""The planner sweep as a gate: test_cluster_suites.py, whole, at the level HARDCHARGER_HARNESS_SWEEP names.

    HARDCHARGER_HARNESS_SWEEP=quick python planner_sweep_gate.py    (or full)

CI runs it in the build job (.github/workflows/server.yml, "Planner sweep"): `quick` on every run, `full` on a
release tag and on a manual run with `full`. It exits 0 only when every case the level has ran and passed. A sweep
that is switched off, that ran nothing, that skipped or expected a failure of a case, or that ran fewer cases than
the level has, fails here: none of those is a pass.

The sweep needs what test_cluster_suites.py needs: a server build (HARDCHARGER_TEST_BINARY, or the default build
directory) and ClickBench's DuckDB queries (HARDCHARGER_HARNESS_CLICKBENCH).
"""

import os
import pathlib
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ElementTree

HERE = pathlib.Path(__file__).resolve().parent
LEVELS = ("quick", "full")
# Set, each of these runs a part of the sweep only.
NARROWING = ("HARDCHARGER_HARNESS_QUERIES", "HARDCHARGER_HARNESS_SUITES")


def refuse(reason: str) -> int:
    print(f"planner sweep gate: FAILED: {reason}", file=sys.stderr, flush=True)
    return 1


def main() -> int:
    level = os.environ.get("HARDCHARGER_HARNESS_SWEEP", "")
    if level not in LEVELS:
        return refuse(f"HARDCHARGER_HARNESS_SWEEP is {level!r}: set it to one of {', '.join(LEVELS)}")
    narrowed = [name for name in NARROWING if os.environ.get(name)]
    if narrowed:
        return refuse(f"{', '.join(narrowed)} set: the gate runs the whole sweep")

    # The cases the level has, from the module that makes the tests of them.
    sys.path.insert(0, str(HERE))
    import test_cluster_suites as sweep

    wanted = {f"test_query_matches_one_node[{case.id}]" for case in sweep.cases()}
    for suite, quick in sweep.QUICK.items():
        have = sum(name.startswith(f"test_query_matches_one_node[{suite}-") for name in wanted)
        if have < len(quick):
            return refuse(f"the {level} sweep has {have} {suite} cases, fewer than the {len(quick)} the quick one runs")

    with tempfile.TemporaryDirectory() as scratch:
        results = pathlib.Path(scratch) / "planner-sweep.xml"
        # Nothing an outer run selects by (-k, -m, a shard) reaches this one.
        environment = {name: value for name, value in os.environ.items() if name != "PYTEST_ADDOPTS"}
        status = subprocess.run(
            args=[sys.executable, "-m", "pytest", "-q", "-rfEsx", "-p", "no:cacheprovider", "-o", "addopts=",
                  f"--junitxml={results}", "--durations=10", "test_cluster_suites.py"],
            cwd=HERE, env=environment, check=False).returncode
        if not results.exists():
            return refuse(f"pytest exited {status} and wrote no results")
        outcomes = {}
        for case in ElementTree.parse(source=results).getroot().iter("testcase"):
            bad = [child.tag for child in case if child.tag in ("failure", "error", "skipped")]
            outcomes[case.get("name")] = bad[0] if bad else "passed"

    passed = sorted(name for name, outcome in outcomes.items() if outcome == "passed")
    not_passed = sorted(f"{name}: {outcome}" for name, outcome in outcomes.items() if outcome != "passed")
    missing = sorted(wanted - set(outcomes))
    print(f"planner sweep gate: {level}: {len(wanted)} cases wanted; {len(outcomes)} tests ran, {len(passed)} passed",
          flush=True)
    if not outcomes:
        return refuse("no test ran")
    if missing:
        return refuse(f"{len(missing)} cases did not run: {', '.join(missing[:10])}")
    if not_passed:
        return refuse(f"{len(not_passed)} tests did not pass (a skip or an expected failure is not a pass): "
                      f"{'; '.join(not_passed[:10])}")
    if status != 0:
        return refuse(f"pytest exited {status}")
    print("planner sweep gate: passed", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
