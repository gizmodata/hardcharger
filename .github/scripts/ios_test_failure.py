"""Summarize a failed XCTest run without publishing raw exception text."""

from __future__ import annotations

import datetime
import json
import sys
from collections import Counter
from pathlib import Path


# Other simulated OS processes also crash in healthy runs. Report them separately
# so a background daemon does not turn an app assertion into a runner failure.
SERVICES = {
    "SimLaunchHost.arm64", "SimLaunchHost.x86_64", "CoreSimulatorService",
    "com.apple.CoreSimulator.CoreSimulatorService", "launchd_sim", "SpringBoard",
    "backboardd", "testmanagerd", "runningboardd", "SimulatorTrampoline",
}


def crash_counts(summary: dict, diagnostics: Path) -> Counter:
    counts = Counter()
    for path in diagnostics.rglob(pattern="*.ips"):
        if "simctl_diagnostics" not in path.parts:
            continue
        try:
            # The first line is the IPS metadata. Never read stacks or app data.
            with path.open(encoding="utf-8") as report:
                header = json.loads(s=report.readline(16384))
            if header["bug_type"] != "309":
                continue
            when = datetime.datetime.strptime(header["timestamp"], "%Y-%m-%d %H:%M:%S.%f %z")
            if not summary["startTime"] <= when.timestamp() <= summary["finishTime"]:
                continue  # Xcode also exports reports from before this test run.
            process = header["app_name"]
            counts[process if process in SERVICES or process == "Hardcharger" else "other"] += 1
        except (KeyError, ValueError, TypeError, OSError):
            continue
    return counts


def describe(summary: dict, crashes: Counter) -> str:
    failures = summary.get("testFailures", [])
    runner_lost = sum(
        "before establishing connection" in failure.get("failureText", "").lower()
        and "test crashed" in failure.get("failureText", "").lower()
        for failure in failures
    )
    failed = max(summary.get("failedTests", 0), len(failures))
    services = [name for name in sorted(SERVICES) if crashes[name]]
    if crashes["Hardcharger"] or failed > runner_lost:
        reason = "Application or XCTest failure"
        if services:
            reason += " with concurrent simulator service crashes"
    elif services and runner_lost:
        reason = "Simulator service crash detected"
    elif runner_lost:
        reason = "Test runner exited before connecting"
    else:
        reason = "Undetermined simulator, build or test failure"
    if not summary:
        return (
            f"### iOS tests failed — {reason}\n\n"
            "The XCTest summary was unavailable. Crash timing could not be verified. "
            "Check the failed build step and ios-simulator-diagnostics artifact."
        )
    names = ", ".join(f"{name} ({crashes[name]})" for name in services)
    evidence = (
        f"Simulator services with crash reports during the run include {names}."
        if names else "No simulator service crash was confirmed during the run."
    )
    return (
        f"### iOS tests failed — {reason}\n\n"
        f"XCTest recorded {failed} failure{'s' if failed != 1 else ''}, "
        f"including {runner_lost} before the runner connected.\n\n"
        f"{evidence}\n\n"
        f"Hardcharger crash reports total {crashes['Hardcharger']}. "
        f"Other processes contributed {crashes['other']} reports.\n\n"
        "A coincident crash does not establish the cause. Inspect the ios-test-results "
        "and ios-simulator-diagnostics artifacts. "
        "The original failure still blocks release."
    )


def main(summary_path: Path, diagnostics: Path) -> None:
    try:
        summary = json.loads(s=summary_path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        summary = {}  # xcodebuild can fail before it writes a usable xcresult.
    counts = crash_counts(summary=summary, diagnostics=diagnostics)
    print(describe(summary=summary, crashes=counts))


if __name__ == "__main__":
    main(summary_path=Path(sys.argv[1]), diagnostics=Path(sys.argv[2]))
