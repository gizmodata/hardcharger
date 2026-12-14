"""The tests' own hygiene: a pytest mark only means something on a test.

A mark on a helper does nothing, and the test it was meant for silently loses it: when a
helper was inserted between `@pytest.mark.serial` and its test, the memory-limit test ran in
the parallel pool and timed out on macOS CI."""
import ast
import pathlib

from conftest import tsan_shard

TESTS = pathlib.Path(__file__).resolve().parent


def marked_non_tests(source: str) -> list[str]:
    """`name:line` of every function carrying a `pytest.mark.*` decorator that is not a test."""
    found = []
    for node in ast.walk(ast.parse(source=source)):
        if not isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)) or node.name.startswith("test"):
            continue
        for decorator in node.decorator_list:
            if ast.unparse(decorator).startswith("pytest.mark."):
                found.append(f"{node.name}:{decorator.lineno}")
    return found


def test_marks_sit_only_on_tests():
    files = sorted(TESTS.rglob("*.py"))
    assert len(files) > 100, f"found only {len(files)} files under {TESTS}"
    misplaced = {str(path.relative_to(TESTS)): found
                 for path in files if ".venv" not in path.relative_to(TESTS).parts  # a venv here (Windows CI) is not ours
                 for found in [marked_non_tests(source=path.read_text(encoding="utf-8"))] if found}
    assert not misplaced, f"pytest marks on functions that are not tests (the test below lost them): {misplaced}"


def test_the_check_finds_a_mark_on_a_helper():
    source = "import pytest\n\n@pytest.mark.serial\ndef helper():\n    pass\n\ndef test_x():\n    pass\n"
    assert marked_non_tests(source=source) == ["helper:3"]
    assert marked_non_tests(source=source.replace("def helper", "def test_helper")) == []


def test_tsan_assigns_every_module_to_one_shard_regardless_of_working_directory():
    names = {source.name for source in TESTS.glob(pattern="test_*.py")}
    first, second = ({name for name in names if tsan_shard(filename=name) == shard} for shard in (1, 2))
    assert first.isdisjoint(second) and first | second == names
    assert "test_cluster_plan_exchange.py" in first
    assert {"test_cluster_tpcds.py", "test_cluster_tpch.py"} <= second
    for name in names:
        assert tsan_shard(filename=f"server/tests/{name}") == tsan_shard(filename=name)
