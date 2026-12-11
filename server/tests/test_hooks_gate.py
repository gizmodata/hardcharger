"""The tests that need the tests' hooks, as a gate: every test marked test_hooks, on a server built with them.

    HARDCHARGER_TEST_BINARY=../build/hardcharger-server-test-hooks python test_hooks_gate.py

The build that ships has no test hooks, and the passes that test it deselect these tests (-m "not test_hooks").
CI runs them here, in the four-CPU job (.github/workflows/server.yml),
on hardcharger-server-test-hooks: the same objects as the server that ships, but for the two sources that have
hooks. It exits 0 only when every test with the marker ran and passed. A server without the hooks, a run that
collected or ran nothing, a test that was skipped or expected to fail, or one that did not run, fails here: none
of those is a pass.

The tests run as the suite runs them: the `serial` ones alone, after the others in parallel
(HARDCHARGER_TEST_XDIST_WORKERS workers). They need what their files need (Docker's test services).
"""

import os
import pathlib
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ElementTree

HERE = pathlib.Path(__file__).resolve().parent
MARKER = "test_hooks"


def refuse(reason: str) -> int:
    print(f"test-hooks gate: FAILED: {reason}", file=sys.stderr, flush=True)
    return 1


def pytest(arguments: list[str], environment: dict) -> subprocess.CompletedProcess:
    # Nothing an outer run selects by (-k, -m, a shard) reaches these runs.
    return subprocess.run(args=[sys.executable, "-m", "pytest", "-q", "-p", "no:cacheprovider", "-o", "addopts=", *arguments],
                          cwd=HERE, env=environment, check=False, capture_output="--collect-only" in arguments, text=True)


def junit_name(node_id: str) -> str:
    """A collected test's id as the results file names it: `classname` and `name`, joined."""
    parts = node_id.split("::")
    return ".".join([parts[0].removesuffix(".py").replace("/", "."), *parts[1:-1]]) + "::" + parts[-1]


def collected(selection: str, environment: dict) -> set[str] | None:
    """The ids of the tests `selection` picks, or None when they cannot be listed."""
    listing = pytest(arguments=["--collect-only", "-m", selection], environment=environment)
    if listing.returncode not in (0, 5):  # 5: none collected
        print(listing.stdout[-4000:], listing.stderr[-4000:], sep="\n", file=sys.stderr, flush=True)
        return None
    return {line.strip() for line in listing.stdout.splitlines() if "::" in line and not line.startswith(" ")}


def main() -> int:
    environment = {name: value for name, value in os.environ.items() if name != "PYTEST_ADDOPTS"}
    workers = environment.get("HARDCHARGER_TEST_XDIST_WORKERS", "3")

    sys.path.insert(0, str(HERE))
    import cluster_harness

    without = cluster_harness.missing_test_hooks()
    if without:
        return refuse(f"{cluster_harness.BINARY} has no test hooks ({', '.join(without)}): point HARDCHARGER_TEST_BINARY "
                      "at hardcharger-server-test-hooks, or at a server built with -DHARDCHARGER_TEST_HOOKS=ON")

    passes = [("in parallel", f"{MARKER} and not serial", ["-n", workers]), ("alone", f"{MARKER} and serial", [])]
    wanted = collected(selection=MARKER, environment=environment)
    if wanted is None:
        return refuse("the tests could not be collected")
    if not wanted:
        return refuse(f"no test is marked {MARKER}")

    outcomes: dict[str, str] = {}
    statuses = []
    with tempfile.TemporaryDirectory() as scratch:
        for index, (how, selection, extra) in enumerate(passes):
            mine = collected(selection=selection, environment=environment)
            if mine is None:
                return refuse(f"the tests that run {how} could not be collected")
            if not mine:
                continue
            results = pathlib.Path(scratch) / f"test-hooks-{index}.xml"
            # Their files only: a file with no such test is not collected, so what is skipped
            # here is skipped of these.
            files = sorted({node_id.split("::")[0] for node_id in mine})
            print(f"test-hooks gate: {len(mine)} tests {how}, of {len(files)} files", flush=True)
            base = environment.get("HARDCHARGER_TEST_HOOKS_BASETEMP")
            if base:
                root = pathlib.Path(base)
                root.mkdir(parents=True, exist_ok=True)
                extra = [*extra, f"--basetemp={root / str(index)}", "--capture=tee-sys"]
            status = pytest(arguments=["-rfEsx", f"--junitxml={results}", "--durations=10", "-m", selection, *extra, *files],
                            environment=environment).returncode
            if not results.exists():
                return refuse(f"pytest exited {status} and wrote no results")
            statuses.append(status)
            for case in ElementTree.parse(source=results).getroot().iter("testcase"):
                bad = [child.tag for child in case if child.tag in ("failure", "error", "skipped")]
                outcomes[f"{case.get('classname')}::{case.get('name')}"] = bad[0] if bad else "passed"

    passed = sorted(name for name, outcome in outcomes.items() if outcome == "passed")
    not_passed = sorted(f"{name}: {outcome}" for name, outcome in outcomes.items() if outcome != "passed")
    missing = sorted({junit_name(node_id=node_id) for node_id in wanted} - set(outcomes))
    print(f"test-hooks gate: {len(wanted)} tests marked {MARKER}; {len(outcomes)} ran, {len(passed)} passed", flush=True)
    if not outcomes:
        return refuse("no test ran")
    if missing:
        return refuse(f"{len(missing)} tests did not run: {', '.join(missing[:10])}")
    if not_passed:
        return refuse(f"{len(not_passed)} tests did not pass (a skip or an expected failure is not a pass): "
                      f"{'; '.join(not_passed[:10])}")
    if any(statuses):
        return refuse(f"pytest exited {statuses}")
    print("test-hooks gate: passed", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
