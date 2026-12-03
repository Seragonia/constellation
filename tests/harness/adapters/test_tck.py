"""x_cypher_harness_selftest: the TCK adapter against hand-written right and wrong results, and x_harness_counts."""

import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

import tck
from check import Value
from tck import Expectation, HarnessError, parse_value

FEATURE = '''
Feature: Demo1 - outline and background

  Background:
    Given an empty graph

  Scenario: [1] Plain
    And having executed:
      """
      CREATE (:A {v: 1})
      """
    When executing query:
      """
      MATCH (a)
        RETURN a.v AS v
      """
    Then the result should be, in any order:
      | v |
      | 1 |
    And no side effects

  @ignore
  Scenario Outline: [2] Outline <x>
    And parameters are:
      | p | <x> |
    When executing query:
      """
      RETURN $p AS p
      """
    Then the result should be, in order (ignoring element order for lists):
      | p   |
      | <x> |
    And the side effects should be:
      | +nodes | 1 |

    Examples:
      | x   |
      | 1   |
      | 'a' |

    Examples:
      | x    |
      | null |
'''


def node(labels: tuple[str, ...] = (), **props: object) -> dict:
    return {"t": "node", "id": 7, "labels": list(labels), "props": [[k, v] for k, v in props.items()]}


def ok(columns: list[str], rows: list[list[object]]) -> dict:
    return {"status": "ok", "columns": columns, "rows": rows}


def snapshot(nodes: list[list[object]], rels: list[list[object]] | None = None) -> dict:
    return {"nodes": nodes, "relationships": rels or []}


class Gherkin(unittest.TestCase):
    def setUp(self) -> None:
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.path = Path(work.name) / "Demo1.feature"
        self.path.write_text(FEATURE, encoding="utf-8")

    def test_expansion(self) -> None:
        feature = tck.parse_feature(self.path)
        self.assertEqual(len(feature.definitions), 2)
        cases = list(tck.expand(feature))
        self.assertEqual(len(cases), 4)
        self.assertEqual(cases[0].query, "MATCH (a)\n  RETURN a.v AS v")
        self.assertEqual(cases[0].setup, ["CREATE (:A {v: 1})"])
        self.assertEqual(cases[0].side_effects, dict.fromkeys(tck.SIDE_EFFECTS, 0))
        self.assertEqual(cases[2].params, {"p": Value("string", "a")})
        self.assertEqual(cases[3].case_id, "Demo1 - outline and background: [2] Outline <x> #3")
        self.assertEqual(cases[1].expect.order, "ordered")
        self.assertTrue(cases[1].expect.unordered_lists)
        self.assertEqual(cases[1].side_effects["+nodes"], 1)
        self.assertEqual(cases[1].tags, ("@ignore",))

    def test_cells(self) -> None:
        self.assertEqual(tck.split_cells(r"| a\|b | c\\d | e\nf |"), ["a|b", "c\\d", "e\nf"])

    def test_unknown_step_stops(self) -> None:
        self.path.write_text("Feature: X\n  Scenario: s\n    When frobbing\n", encoding="utf-8")
        with self.assertRaisesRegex(HarnessError, "unknown step"):
            list(tck.expand(tck.parse_feature(self.path)))
        self.path.write_text("Feature: X\n  Scenario: s\n    Whenever\n", encoding="utf-8")
        with self.assertRaisesRegex(HarnessError, "unknown line"):
            tck.parse_feature(self.path)

    def test_counts(self) -> None:
        """x_harness_counts: the pinned TCK, 220 files, 1,615 definitions, 3,897 cases."""
        self.assertEqual(tck.check_counts(tck.discover()), (220, 1615, 3897))
        with self.assertRaisesRegex(HarnessError, "pinned"):
            tck.check_counts(tck.discover()[1:])


class Values(unittest.TestCase):
    def test_scalars(self) -> None:
        self.assertEqual(parse_value("-0.0"), Value("float", 0.0))
        self.assertEqual(parse_value("1e308"), Value("float", 1e308))
        self.assertEqual(parse_value("-Inf"), Value("float", float("-inf")))
        self.assertEqual(parse_value("NaN").canonical(), Value("float", float("nan")).canonical())
        self.assertEqual(parse_value("-12"), Value("int", -12))
        self.assertEqual(parse_value(r"'a\\b\'é'"), Value("string", "a\\b'é"))

    def test_entities(self) -> None:
        self.assertEqual(
            parse_value("(:B:A {y: 2, x: 'a'})"),
            Value("node", (0, ("A", "B"), (("x", Value("string", "a")), ("y", Value("int", 2))))),
        )
        self.assertEqual(parse_value("[:T]"), Value("rel", (0, "T", ())))
        path = parse_value("<(:A)-[:T]->()<-[:U {k: 1}]-(:B)>")
        self.assertEqual([step.payload[0] for step in path.payload], [0, 1, 0, -1, 0])
        self.assertEqual(parse_value("[[:T], {`a b`: [1, 2.5]}]").payload[1].payload[0][0], "a b")

    def test_refusals(self) -> None:
        for text in ("(:A", "[1,", "'a", "1 2", "{a: 1, a: 2}", r"'\q'"):
            with self.subTest(text=text), self.assertRaises(HarnessError):
                parse_value(text)


class Judging(unittest.TestCase):
    def rows(self, order: str = "bag", unordered: bool = False, *cells: str) -> Expectation:
        return Expectation("rows", order, unordered, ("x",), tuple((parse_value(c),) for c in cells))

    def test_bag_and_order(self) -> None:
        bag = self.rows("bag", False, "1", "2")
        self.assertEqual(tck.judge_one(bag, ok(["x"], [[2], [1]])), [])
        self.assertTrue(tck.judge_one(self.rows("ordered", False, "1", "2"), ok(["x"], [[2], [1]])))
        self.assertTrue(tck.judge_one(bag, ok(["x"], [[1], [2], [2]])))
        self.assertTrue(tck.judge_one(bag, ok(["y"], [[1], [2]])))

    def test_typed_numbers(self) -> None:
        self.assertEqual(tck.judge_one(self.rows("bag", False, "0.0"), ok(["x"], [[-0.0]])), [])
        self.assertTrue(tck.judge_one(self.rows("bag", False, "1"), ok(["x"], [[1.0]])))

    def test_lists(self) -> None:
        self.assertTrue(tck.judge_one(self.rows("bag", False, "[1, 2]"), ok(["x"], [[[2, 1]]])))
        self.assertEqual(tck.judge_one(self.rows("bag", True, "[1, 2]"), ok(["x"], [[[2, 1]]])), [])

    def test_entities_ignore_identity(self) -> None:
        expect = self.rows("bag", False, "(:A {k: 1})")
        self.assertEqual(tck.judge_one(expect, ok(["x"], [[node(("A",), k=1)]])), [])
        self.assertTrue(tck.judge_one(expect, ok(["x"], [[node(("A",), k=2)]])))

    def test_empty(self) -> None:
        self.assertEqual(tck.judge_one(Expectation("empty"), ok(["a"], [])), [])
        self.assertTrue(tck.judge_one(Expectation("empty"), ok(["a"], [[1]])))

    def test_errors(self) -> None:
        error = {"status": "error", "error": {"language_code": "TypeError.InvalidArgumentType", "phase": "runtime"}}
        expect = Expectation("error", error=("TypeError", "runtime", "InvalidArgumentType"))
        self.assertEqual(tck.judge_one(expect, error), [])
        for want in (
            ("TypeError", "compile time", "InvalidArgumentType"),
            ("SyntaxError", "runtime", "*"),
            ("TypeError", "runtime", "InvalidArgumentValue"),
        ):
            with self.subTest(want=want):
                self.assertEqual(len(tck.judge_one(Expectation("error", error=want), error)), 1)
        self.assertEqual(tck.judge_one(Expectation("error", error=("TypeError", "any time", "*")), error), [])
        self.assertTrue(tck.judge_one(expect, ok([], [])))
        self.assertTrue(tck.judge_one(Expectation("empty"), error))


class SideEffects(unittest.TestCase):
    def test_counters(self) -> None:
        before = snapshot([[1, ["A"], [["k", 1]]], [2, ["A", "B"], []]])
        after = snapshot([[1, ["A", "C"], [["k", 2], ["j", "x"]]], [3, [], []]], [[9, "T", [["w", 1]]]])
        self.assertEqual(
            tck.side_effects(before, after),
            {
                "+nodes": 1,
                "-nodes": 1,
                "+relationships": 1,
                "-relationships": 0,
                "+labels": 1,
                "-labels": 1,
                "+properties": 3,
                "-properties": 1,
            },
        )

    def test_same_value_is_no_change(self) -> None:
        """openCypher#277: setting a property to its current value changes nothing."""
        graph = snapshot([[1, ["A"], [["k", 1]]]])
        self.assertEqual(set(tck.side_effects(graph, graph).values()), {0})
        retyped = snapshot([[1, ["A"], [["k", 1.0]]]])
        self.assertEqual(tck.side_effects(graph, retyped)["+properties"], 1)


class Children(unittest.TestCase):
    def case(self) -> tck.Case:
        case = tck.Case("demo", "Demo1.feature", ())
        case.query, case.expect = "RETURN 1 AS x", Expectation("rows", columns=("x",), rows=((Value("int", 1),),))
        return case

    def script(self, body: str) -> list[str]:
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        path = Path(work.name) / "child.py"
        path.write_text(textwrap.dedent(body), encoding="utf-8")
        return [sys.executable, "-I", str(path)]

    def test_report_judged(self) -> None:
        child = self.script("""
            import json, sys
            request = json.load(sys.stdin)
            report = {"query": {"status": "ok", "columns": ["x"], "rows": [[2]]}, "controls": []}
            open(request["out"], "w").write(json.dumps(report))
        """)
        self.assertTrue(tck.run_case(self.case(), Path("lib"), child))

    def test_crash_is_a_case_failure(self) -> None:
        child = self.script("import sys; sys.exit(5)")
        self.assertIn("code 0x5", tck.run_case(self.case(), Path("lib"), child)[0])

    def test_load_error_stops_the_run(self) -> None:
        child = self.script("import sys; print('no dll', file=sys.stderr); sys.exit(2)")
        with self.assertRaisesRegex(HarnessError, "no dll"):
            tck.run_case(self.case(), Path("lib"), child)


if __name__ == "__main__":
    unittest.main()
