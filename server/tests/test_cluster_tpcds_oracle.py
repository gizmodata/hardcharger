"""Check the comparison oracle itself: it must not hide ordering, type or value errors."""

from decimal import Decimal
from unittest.mock import Mock

import pyarrow as pa
import pytest

from test_cluster_tpcds import QueryFailure, assert_same_result, ordered_query, run_query


def test_execution_error_survives_cleanup_failure():
    document = {"statement_id": "q_test", "state": "failed", "error": {"detail": "aggregate type mismatch"}}
    session = Mock()
    session.submit.return_value.status_code = 202
    session.submit.return_value.json.return_value = document
    session.wait_done.return_value = document
    session.http.delete.side_effect = RuntimeError("cleanup unavailable")
    with pytest.raises(expected_exception=QueryFailure, match="aggregate type mismatch") as caught:
        run_query(session=session, sql="SELECT 1")
    assert caught.value.document == document
    session.http.delete.assert_called_once()


def test_floating_reduction_roundoff_is_allowed():
    assert_same_result(expected=pa.table(data={"n": [0.3, None, float("nan"), float("inf")]}),
                       actual=pa.table(data={"n": [0.1 + 0.2, None, float("nan"), float("inf")]}))


@pytest.mark.parametrize("actual", [
    pa.table(data={"n": [1, 3]}),  # wrong value
    pa.table(data={"n": [2, 1]}),  # wrong ordering
    pa.table(data={"n": [1]}),  # lost row
    pa.table(data={"n": [1, 2, 2]}),  # extra duplicate
    pa.table(data={"n": [1, None]}),  # NULL is not a value
    pa.table(data={"other": [1, 2]}),  # wrong column name
    pa.table(data={"n": [1.0, 2.0]}),  # wrong type
])
def test_exact_result_differences_are_rejected(actual):
    with pytest.raises(expected_exception=AssertionError):
        assert_same_result(expected=pa.table(data={"n": [1, 2]}), actual=actual)


def test_decimals_and_duplicate_column_names_are_not_collapsed():
    expected = pa.Table.from_arrays(arrays=[pa.array(obj=[Decimal("1.01")]), pa.array(obj=[1])], names=["n", "n"])
    actual = pa.Table.from_arrays(arrays=[pa.array(obj=[Decimal("1.02")]), pa.array(obj=[1])], names=["n", "n"])
    with pytest.raises(expected_exception=AssertionError):
        assert_same_result(expected=expected, actual=actual)


def test_material_float_differences_are_rejected():
    with pytest.raises(expected_exception=AssertionError):
        assert_same_result(expected=pa.table(data={"n": [1.0]}), actual=pa.table(data={"n": [1.0001]}))


@pytest.mark.parametrize("sql, expected", [
    ("SELECT a, b FROM (VALUES (1, 'z'), (NULL, 'b'), (1, 'a'), (NULL, 'a')) t(a,b) "
     "ORDER BY a DESC NULLS FIRST LIMIT 3", [(None, "a"), (None, "b"), (1, "a")]),
    ("SELECT 2 AS n UNION ALL SELECT 1 AS n LIMIT 1", [(1,)]),
    ("SELECT DISTINCT a FROM (VALUES (2), (1), (1)) t(a) ORDER BY a DESC LIMIT 1", [(2,)]),
    ("SELECT a, sum(b) AS n FROM (VALUES (1, 2), (1, 3), (2, 5)) t(a,b) "
     "GROUP BY a ORDER BY n DESC LIMIT 1", [(1, 5)]),
    ("SELECT a, rank() OVER (ORDER BY a DESC) AS r FROM (VALUES (1), (2)) t(a) ORDER BY r", [(2, 1), (1, 2)]),
])
def test_tie_breakers_preserve_sort_limit_and_query_semantics(launcher, sql, expected):
    session = launcher.start().admin()
    try:
        rewritten = ordered_query(session=session, sql=sql)
        table = session.query(sql=rewritten)
        rows = list(zip(*(column.to_pylist() for column in table.columns), strict=True))
        assert rows == expected, rewritten
    finally:
        session.close()
        session.client.close()
