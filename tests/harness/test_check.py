"""Self-tests for check.py: value encoding, the x_checker_selftest rules, and sorted runs."""

import unittest

from check import ErrorInfo, FormatError, Result, Value, check_result, sorted_keys, value_from_json

NODE = {"t": "node", "id": 1, "labels": ["B", "A"], "props": [["k", 1]]}
REL = {"t": "rel", "id": 2, "type": "T", "props": []}
SAMPLES = [
    None,
    True,
    3,
    2.5,
    "text",
    [1, [2, 3]],
    {"t": "decimal", "value": "1.50"},
    {"t": "bytes", "value": "00ff"},
    {"t": "uuid", "value": "ABCD"},
    {"t": "unbound"},
    {"t": "temporal", "type": "date", "text": "2020-01-01"},
    {"t": "rdf", "kind": "literal", "lexical": "1", "datatype": "xsd:integer"},
    NODE,
    REL,
    {"t": "path", "items": [NODE, REL, NODE]},
    {"t": "vector", "value": [1.5, 2.5]},
    {"t": "map", "entries": [["b", 1], ["a", 2]]},
]


def rows(*plain_rows: list) -> list[tuple[Value, ...]]:
    return [tuple(value_from_json(cell) for cell in row) for row in plain_rows]


def result(*plain_rows: list, kind: str = "bag", columns: tuple[str, ...] = ("x",), **extra) -> Result:
    return Result(status="ok", columns=columns, rows=rows(*plain_rows), kind=kind, **extra)


def temporal(kind: str, text: str) -> dict:
    return {"t": "temporal", "type": kind, "text": text}


class EncodingTests(unittest.TestCase):
    def test_every_kind_round_trips(self) -> None:
        for sample in SAMPLES:
            with self.subTest(sample=sample):
                value = value_from_json(sample)
                again = value_from_json(value.to_json())
                self.assertEqual(value.canonical(), again.canonical())

    def test_map_entries_are_order_free(self) -> None:
        left = value_from_json({"t": "map", "entries": [["a", 1], ["b", 2]]})
        right = value_from_json({"t": "map", "entries": [["b", 2], ["a", 1]]})
        self.assertEqual(left.canonical(), right.canonical())

    def test_rejects_unknown_type(self) -> None:
        with self.assertRaises(FormatError):
            value_from_json({"t": "widget"})

    def test_rejects_duplicate_map_key(self) -> None:
        with self.assertRaises(FormatError):
            value_from_json({"t": "map", "entries": [["a", 1], ["a", 2]]})

    def test_rejects_path_that_does_not_alternate(self) -> None:
        with self.assertRaises(FormatError):
            value_from_json({"t": "path", "items": [NODE, NODE]})

    def test_rejects_bad_decimal(self) -> None:
        with self.assertRaises(FormatError):
            value_from_json({"t": "decimal", "value": "one"})


class CheckerSelftestTests(unittest.TestCase):
    """x_checker_selftest: bag, ordered and nested comparisons, float and temporal rules, on right and wrong results."""

    def test_x_checker_selftest_bag_ignores_row_order(self) -> None:
        self.assertEqual(check_result(result([1], [2]), result([2], [1])), [])

    def test_x_checker_selftest_bag_counts_duplicates(self) -> None:
        self.assertTrue(check_result(result([1], [2]), result([1], [1], [2])))

    def test_x_checker_selftest_ordered_accepts_same_order(self) -> None:
        self.assertEqual(check_result(result([1], [2], kind="ordered"), result([1], [2], kind="ordered")), [])

    def test_x_checker_selftest_ordered_rejects_reversed_rows(self) -> None:
        self.assertTrue(check_result(result([1], [2], kind="ordered"), result([2], [1], kind="ordered")))

    def test_x_checker_selftest_ordered_rejects_missing_row(self) -> None:
        problems = check_result(result([1], [2], kind="ordered"), result([1], kind="ordered"))
        self.assertIn("1 row(s) differ", problems[0])

    def test_x_checker_selftest_set_ignores_duplicates(self) -> None:
        self.assertEqual(check_result(result([1], [2], kind="set"), result([1], [1], [2], kind="set")), [])

    def test_x_checker_selftest_null_matches_only_null(self) -> None:
        self.assertEqual(check_result(result([None]), result([None])), [])
        self.assertTrue(check_result(result([None]), result([{"t": "unbound"}])))

    def test_x_checker_selftest_nested_list_order_counts_unless_unordered(self) -> None:
        self.assertTrue(check_result(result([[1, 2]]), result([[2, 1]])))
        self.assertEqual(check_result(result([[1, 2]]), result([[2, 1]]), unordered_lists=True), [])

    def test_x_checker_selftest_nested_list_values_still_count_when_unordered(self) -> None:
        self.assertTrue(check_result(result([[1, 2]]), result([[1, 3]]), unordered_lists=True))

    def test_x_checker_selftest_nested_map_entries_are_order_free(self) -> None:
        expected = result([[{"t": "map", "entries": [["a", 1], ["b", 2]]}]])
        same = result([[{"t": "map", "entries": [["b", 2], ["a", 1]]}]])
        other = result([[{"t": "map", "entries": [["b", 2], ["a", 9]]}]])
        self.assertEqual(check_result(expected, same), [])
        self.assertTrue(check_result(expected, other))

    def test_x_checker_selftest_float_negative_zero_matches_zero(self) -> None:
        self.assertEqual(check_result(result([-0.0]), result([0.0])), [])

    def test_x_checker_selftest_float_nan_matches_nan_not_zero(self) -> None:
        self.assertEqual(check_result(result([float("nan")]), result([float("nan")])), [])
        self.assertTrue(check_result(result([float("nan")]), result([0.0])))

    def test_x_checker_selftest_float_neighbours_differ(self) -> None:
        self.assertTrue(check_result(result([1.0]), result([1.0000000000000002])))

    def test_x_checker_selftest_float_infinities_differ(self) -> None:
        self.assertTrue(check_result(result([float("inf")]), result([float("-inf")])))

    def test_x_checker_selftest_integer_and_float_differ(self) -> None:
        self.assertTrue(check_result(result([1]), result([1.0])))

    def test_x_checker_selftest_temporal_same_type_and_text_match(self) -> None:
        self.assertEqual(
            check_result(result([temporal("date", "2020-01-01")]), result([temporal("date", "2020-01-01")])), []
        )

    def test_x_checker_selftest_temporal_different_text_differs(self) -> None:
        self.assertTrue(
            check_result(result([temporal("date", "2020-01-01")]), result([temporal("date", "2020-01-02")]))
        )

    def test_x_checker_selftest_temporal_different_type_differs_for_same_text(self) -> None:
        self.assertTrue(
            check_result(result([temporal("date", "2020-01-01")]), result([temporal("local_datetime", "2020-01-01")]))
        )

    def test_x_checker_selftest_temporal_compares_text_not_instant(self) -> None:
        self.assertTrue(
            check_result(
                result([temporal("datetime", "2020-01-01T00:00:00Z")]),
                result([temporal("datetime", "2020-01-01T01:00:00+01:00")]),
            )
        )

    def test_x_checker_selftest_temporal_inside_list_is_compared(self) -> None:
        self.assertEqual(
            check_result(result([[temporal("duration", "P1M")]]), result([[temporal("duration", "P1M")]])), []
        )
        self.assertTrue(check_result(result([[temporal("duration", "P1M")]]), result([[temporal("duration", "P30D")]])))

    def test_x_checker_selftest_error_fields_left_none_are_not_checked(self) -> None:
        expected = Result(status="error", error=ErrorInfo(code="E1"))
        actual = Result(status="error", error=ErrorInfo("E1", "compile", "detail"))
        self.assertEqual(check_result(expected, actual), [])

    def test_x_checker_selftest_wrong_error_code_is_reported(self) -> None:
        expected = Result(status="error", error=ErrorInfo(code="E1"))
        self.assertTrue(check_result(expected, Result(status="error", error=ErrorInfo(code="E2"))))

    def test_x_checker_selftest_missing_error_is_reported(self) -> None:
        expected = Result(status="error", error=ErrorInfo(code="E1"))
        self.assertTrue(check_result(expected, Result(status="error")))

    def test_x_checker_selftest_status_mismatch_is_reported(self) -> None:
        self.assertEqual(check_result(Result(status="ok"), Result(status="error")), ["status: expected ok, got error"])

    def test_x_checker_selftest_columns_mismatch_is_reported(self) -> None:
        problems = check_result(result([1], columns=("x",)), result([1], columns=("y",)))
        self.assertTrue(any(problem.startswith("columns") for problem in problems))

    def test_x_checker_selftest_only_listed_counters_are_checked(self) -> None:
        expected = result([1], counters={"+nodes": 1})
        self.assertEqual(check_result(expected, result([1], counters={"+nodes": 1, "-nodes": 0})), [])
        self.assertTrue(check_result(expected, result([1], counters={"+nodes": 2})))

    def test_x_checker_selftest_large_bag_goes_through_sorted_runs(self) -> None:
        values = [(index * 37) % 50 for index in range(50)]
        expected = result(*[[value] for value in sorted(values)])
        actual = result(*[[value] for value in values])
        self.assertEqual(check_result(expected, actual, run_size=3), [])
        self.assertTrue(check_result(expected, result(*[[value] for value in values[:-1]]), run_size=3))


class SortedKeysTests(unittest.TestCase):
    def test_spilled_runs_merge_to_sorted_order(self) -> None:
        keys = [f"k{(index * 37) % 101:03d}" for index in range(60)]
        self.assertEqual(list(sorted_keys(keys, run_size=7)), sorted(keys))

    def test_small_input_is_sorted_in_memory(self) -> None:
        self.assertEqual(list(sorted_keys(["b", "a", "c"])), ["a", "b", "c"])


if __name__ == "__main__":
    unittest.main()
