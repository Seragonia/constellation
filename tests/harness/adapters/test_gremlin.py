"""x_harness_gremlin_values: the Gremlin adapter's value grammar, scenario reader, judging and GraphSON loader."""

import sys
import unittest
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))  # -I leaves the script's directory off the path

import gremlin
from check import Value


class AnyName(dict):
    """Element names the toy graphs may hold: each gets a stable made-up id."""

    def __missing__(self, key: str) -> int:
        return zlib.crc32(key.encode("utf-8"))


def modern_index() -> gremlin.Index:
    names = {"marko": 1, "vadas": 2, "lop": 3, "josh": 4, "ripple": 5, "peter": 6}
    index = gremlin.Index(vertices=dict(names), names={ident: name for name, ident in names.items()})
    index.edges = {"marko-knows->vadas": 7, "marko-knows->josh": 8, "marko-created->lop": 9}
    return index


class ValueGrammar(unittest.TestCase):
    def setUp(self) -> None:
        self.index = modern_index()

    def parse(self, text: str) -> Value:
        return gremlin.parse_value(text, self.index)

    def test_numbers_by_family(self) -> None:
        self.assertEqual(self.parse("d[29].i"), Value("int", 29))
        self.assertEqual(self.parse("d[29].l"), Value("int", 29))
        self.assertEqual(self.parse("d[0.5].d"), Value("float", 0.5))
        self.assertEqual(self.parse("d[1.0].f"), Value("float", 1.0))
        self.assertEqual(self.parse("d[-0.0].d"), Value("float", 0.0))
        self.assertEqual(self.parse("d[1.50].m"), Value("decimal", "1.5"))
        self.assertEqual(self.parse("d[NaN]").kind, "float")
        self.assertEqual(self.parse("d[-Infinity]").payload, float("-inf"))

    def test_elements(self) -> None:
        self.assertEqual(self.parse("v[marko]"), Value("node", (1, (), ())))
        self.assertEqual(self.parse("v[marko].id"), Value("int", 1))
        self.assertEqual(self.parse("v[marko].sid"), Value("string", "1"))
        self.assertEqual(self.parse("e[marko-knows->vadas]"), Value("rel", (7, "", ())))
        self.assertEqual(self.parse("e[marko-created->lop].id"), Value("int", 9))
        with self.assertRaises(gremlin.CaseError):
            self.parse("v[nobody]")

    def test_containers(self) -> None:
        self.assertEqual(self.parse("l[]"), Value("list", ()))
        self.assertEqual(self.parse("l[d[1].i,a]"), Value("list", (Value("int", 1), Value("string", "a"))))
        self.assertEqual(self.parse("s[b,a]"), self.parse("s[a,b]"))
        path = self.parse("p[v[marko],v[lop],lop]")
        self.assertEqual(path.kind, "path")
        self.assertEqual(path.payload[2], Value("string", "lop"))
        nested = self.parse('m[{"a": "l[d[1].i,d[2].i]", "v[marko]": "d[2].l", "n": 3}]')
        keys = [key for key, _ in nested.payload]
        self.assertEqual(sorted(keys), keys)
        self.assertIn(("a", Value("list", (Value("int", 1), Value("int", 2)))), nested.payload)
        self.assertIn(("n", Value("int", 3)), nested.payload)
        self.assertIn((gremlin.map_key(Value("node", (1, (), ()))), Value("int", 2)), nested.payload)

    def test_tokens_and_text(self) -> None:
        self.assertEqual(self.parse("t[id]"), Value("string", "~id"))
        self.assertEqual(self.parse("D[OUT]"), Value("string", "~OUT"))
        self.assertEqual(self.parse("str[ marko]"), Value("string", " marko"))
        self.assertEqual(self.parse("null"), Value("null"))
        self.assertEqual(self.parse("true"), Value("bool", True))
        self.assertEqual(self.parse("marko"), Value("string", "marko"))
        self.assertEqual(self.parse("dt[2023-08-02T00:00:00-07:00]"), self.parse("dt[2023-08-02T07:00:00Z]"))
        self.assertEqual(self.parse("uuid[F47AF10B-58CC-4372-A567-0F02B2F3D479]").payload[:8], "f47af10b")
        with self.assertRaises(gremlin.CaseError):
            self.parse("c[it.get()]")

    def test_every_cell_of_the_suite_parses(self) -> None:
        index = gremlin.Index(vertices=AnyName(), edges=AnyName())
        cells = 0
        for feature in gremlin.discover():
            for scenario in gremlin.scenarios(feature):
                texts = [*scenario.table, *(text for _, text in scenario.params)]
                texts += [cell for part in scenario.subgraph.values() for cell in part]
                for text in texts:
                    try:
                        gremlin.parse_value(text, index)
                    except gremlin.CaseError as error:
                        self.assertIn("lambda", str(error), text)
                    cells += 1
        self.assertGreater(cells, 4000)


class Scenarios(unittest.TestCase):
    def test_counts_and_exclusions(self) -> None:
        features = gremlin.discover()
        self.assertEqual(gremlin.check_counts(features), (159, 2095))
        excluded = [s for f in features for s in gremlin.scenarios(f) if s.excluded]
        self.assertTrue(all(s.excluded for s in excluded))
        self.assertLess(len(excluded), 100)

    def test_judging(self) -> None:
        index = modern_index()
        scenario = gremlin.Scenario("x", (), expect="unordered", table=["v[marko]", "d[1].i"])
        good = {"status": "ok", "rows": [Value("int", 1), Value("node", (1, (), ()))]}
        self.assertEqual(gremlin.judge(scenario, good, index), [])
        scenario.expect = "ordered"
        self.assertNotEqual(gremlin.judge(scenario, good, index), [])
        scenario.expect = "of"
        self.assertEqual(gremlin.judge(scenario, {"status": "ok", "rows": [Value("int", 1)]}, index), [])
        float_row = {"status": "ok", "rows": [Value("float", 1.0)]}
        self.assertNotEqual(gremlin.judge(scenario, float_row, index), [], "numbers compare by family")
        error = gremlin.Scenario("x", (), expect="error", error=("containing", "Not a legal range"))
        failed = {"status": "error", "message": "Not a legal range: [2, 1]"}
        self.assertEqual(gremlin.judge(error, failed, index), [])
        self.assertTrue(gremlin.message_matches("starting with", "Not", "Not a"))
        self.assertFalse(gremlin.message_matches("ending with", "Not", "Not a"))
        tree = gremlin.Scenario("x", (), expect="tree", tree="|--marko\n   |--josh\n   |--lop")
        leaf = Value("map", ())
        inner = Value("map", tuple(sorted((gremlin.map_key(Value("node", (i, (), ()))), leaf) for i in (4, 3))))
        rows = {"status": "ok", "rows": [Value("map", ((gremlin.map_key(Value("node", (1, (), ()))), inner),))]}
        self.assertEqual(gremlin.judge(tree, rows, index), [])


class GraphSON(unittest.TestCase):
    def test_modern(self) -> None:
        graph = gremlin.load_graphson(gremlin.DATA / "tinkerpop-modern.json")
        self.assertEqual((len(graph.vertices), len(graph.edges)), (6, 6))
        marko = next(v for v in graph.vertices if v[2].get("name") == "marko")
        self.assertEqual((marko[0], marko[1], marko[2]["age"]), (1, "person", 29))
        weights = sorted(edge[4]["weight"] for edge in graph.edges)
        self.assertEqual(weights, [0.2, 0.4, 0.4, 0.5, 1.0, 1.0])
        self.assertIn((7, "knows", 1, 2, {"weight": 0.5}), graph.edges)
        statements = list(gremlin.load_statements(graph))
        self.assertEqual(len(statements), 13)
        self.assertEqual(statements[0][1]["p"]["_tid"], 1)
        self.assertTrue(statements[-1][0].startswith("MATCH (n) REMOVE"))

    def test_crew_and_grateful(self) -> None:
        crew = gremlin.load_graphson(gremlin.DATA / "tinkerpop-crew.json")
        self.assertTrue(any(isinstance(value, list) for _, _, props in crew.vertices for value in props.values()))
        grateful = gremlin.load_graphson(gremlin.DATA / "grateful-dead.json")
        self.assertEqual((len(grateful.vertices), len(grateful.edges)), (808, 8049))


if __name__ == "__main__":
    unittest.main()
