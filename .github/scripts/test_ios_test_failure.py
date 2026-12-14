"""Exercise simulator triage on Linux as well as Xcode hosts."""

import json
import tempfile
import unittest
from collections import Counter
from pathlib import Path

from ios_test_failure import crash_counts, describe


RUNNER_EXIT = "Test crashed with signal term before establishing connection."


class SimulatorFailureTest(unittest.TestCase):
    def test_preconnection_failure_with_service_crash(self):
        summary = {"failedTests": 1, "testFailures": [{"failureText": RUNNER_EXIT}]}
        report = describe(summary=summary, crashes=Counter({"SimLaunchHost.arm64": 2}))
        self.assertIn(member="Simulator service crash detected", container=report)
        self.assertIn(member="SimLaunchHost.arm64 (2)", container=report)

    def test_preconnection_failure_does_not_prove_a_service_crash(self):
        summary = {"failedTests": 1, "testFailures": [{"failureText": RUNNER_EXIT}]}
        report = describe(summary=summary, crashes=Counter())
        self.assertIn(member="Test runner exited before connecting", container=report)

    def test_background_daemon_does_not_displace_an_app_failure(self):
        summary = {"failedTests": 1, "testFailures": [{"failureText": "Application process lost"}]}
        report = describe(summary=summary, crashes=Counter(other=20))
        self.assertIn(member="Application or XCTest failure", container=report)
        self.assertNotIn(member="Application process lost", container=report)

    def test_assertion_remains_visible_alongside_service_crash(self):
        summary = {"failedTests": 2, "testFailures": [
            {"failureText": RUNNER_EXIT}, {"failureText": "XCTAssertTrue failed"},
        ]}
        report = describe(summary=summary, crashes=Counter(testmanagerd=1))
        self.assertIn(member="Application or XCTest failure with concurrent", container=report)
        self.assertIn(member="2 failures, including 1 before", container=report)

    def test_app_crash_takes_priority_even_before_runner_connection(self):
        summary = {"failedTests": 1, "testFailures": [{"failureText": RUNNER_EXIT}]}
        report = describe(summary=summary, crashes=Counter(Hardcharger=1, SpringBoard=1))
        self.assertIn(member="Application or XCTest failure", container=report)

    def test_incomplete_result_is_undetermined(self):
        report = describe(summary={}, crashes=Counter())
        self.assertIn(member="Undetermined", container=report)
        self.assertIn(member="unavailable", container=report)

    def test_only_crashes_from_this_run_and_the_simulator_count(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            folder = root / "simctl_diagnostics" / "device"
            folder.mkdir(parents=True)
            header = {"timestamp": "2026-12-09 11:32:26.00 +0000", "bug_type": "309"}
            for file, process, extra in [
                (folder / "service.ips", "testmanagerd", {}),
                (folder / "app.ips", "Hardcharger", {}),
                (folder / "daemon.ips", "intelligencetasksd", {}),
                (folder / "old.ips", "SpringBoard", {"timestamp": "2026-12-09 11:21:56.00 +0000"}),
                (folder / "other.ips", "SpringBoard", {"bug_type": "211"}),
                (root / "unrelated.ips", "Hardcharger", {}),
            ]:
                metadata = json.dumps(obj={**header, "app_name": process, **extra})
                file.write_text(data=metadata + "\nignored stack data", encoding="utf-8")
            (folder / "partial.ips").write_text(data="{", encoding="utf-8")
            summary = {"startTime": 1796815897.633, "finishTime": 1796817232.023}
            self.assertEqual(first=crash_counts(summary=summary, diagnostics=root),
                             second=Counter(testmanagerd=1, Hardcharger=1, other=1))


if __name__ == "__main__":
    unittest.main()
