"""x_harness_gremlin_values: the Gremlin adapter's value grammar, scenario reader, judging and GraphSON loader."""

import io
import sys
import unittest
import zlib
from pathlib import Path
from unittest.mock import patch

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
        self.assertEqual(self.parse("D[OUT]"), Value("string", "~out"))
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
    def test_skip_and_failure(self) -> None:
        cases = [gremlin.Scenario("skip", (), excluded=next(iter(gremlin.EXCLUDED_TAGS.values())))]
        with (
            patch.object(gremlin.tck, "parse_feature"),
            patch.object(gremlin, "scenarios", return_value=cases),
            patch("sys.stdout", new_callable=io.StringIO) as log,
        ):
            self.assertEqual(gremlin.run_feature(Path("x"), None), gremlin.EXIT_OK)
            self.assertIn("0 passed, 0 failed, 1 skipped", log.getvalue())
            cases.append(gremlin.Scenario("run", ()))
            self.assertEqual(gremlin.run_feature(Path("x"), None), gremlin.EXIT_FAILED)
            self.assertIn("0 passed, 1 failed, 1 skipped", log.getvalue())

    def test_counts_and_exclusions(self) -> None:
        features = gremlin.discover()
        self.assertEqual(gremlin.check_counts(features), (159, 2095))
        excluded = [s for f in features for s in gremlin.scenarios(f) if s.excluded]
        reasons = [f"{tag}: {why}" for tag, why in gremlin.EXCLUDED_TAGS.items()]
        reasons += [citation for _, citation in gremlin.REFUSED_STEPS]
        self.assertTrue(all(s.excluded in reasons for s in excluded))
        self.assertEqual(len(excluded), 40)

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
        tree = gremlin.Scenario("x", (), expect="tree", tree="|--v[marko]\n   |--v[josh]\n   |--v[lop]")
        leaf = Value("map", ())
        inner = Value("map", tuple(sorted((gremlin.map_key(Value("node", (i, (), ()))), leaf) for i in (4, 3))))
        rows = {"status": "ok", "rows": [Value("map", ((gremlin.map_key(Value("node", (1, (), ()))), inner),))]}
        self.assertEqual(gremlin.judge(tree, rows, index), [])
        tree.tree = "|--marko\n   |--josh\n   |--lop"
        self.assertEqual(gremlin.judge(tree, rows, index), ["the tree differs"])
        inner = Value("map", (("josh", leaf), ("lop", leaf)))
        self.assertEqual(gremlin.judge(tree, {"status": "ok", "rows": [Value("map", (("marko", inner),))]}, index), [])


class Parameters(unittest.TestCase):
    def test_elements_bind_as_their_ids(self) -> None:
        self.assertEqual(gremlin.as_id_param(Value("node", (1, (), ()))), Value("int", 1))
        self.assertEqual(gremlin.as_id_param(Value("rel", (7, "", ()))), Value("int", 7))
        listed = Value("list", (Value("rel", (7, "", ())), Value("int", 2)))
        self.assertEqual(gremlin.as_id_param(listed), Value("list", (Value("int", 7), Value("int", 2))))
        self.assertEqual(gremlin.as_id_param(Value("string", "x")), Value("string", "x"))

    def test_a_statement_gets_only_the_names_it_uses(self) -> None:
        params = {"vid1": Value("int", 1), "vid10": Value("int", 2)}
        self.assertEqual(gremlin.used_params("g.V(vid1).out()", params), {"vid1": Value("int", 1)})
        self.assertEqual(gremlin.used_params("g.V().count()", params), {})


class ServiceRows(unittest.TestCase):
    def setUp(self) -> None:
        self.graph = gremlin.load_graphson(gremlin.DATA / "tinkerpop-modern.json")
        ids = {"marko": 1, "vadas": 2, "lop": 3, "josh": 4, "ripple": 5, "peter": 6}
        self.index = gremlin.Index(vertices=dict(ids), names={ident: name for name, ident in ids.items()})
        self.index.edges = {"marko-knows->vadas": 7, "marko-knows->josh": 8, "marko-created->lop": 9}

    def test_degree_in_each_direction(self) -> None:
        rows = {row[0]: row[1:] for row in gremlin.degree_rows(self.graph, self.index) if row[1] is None}
        self.assertEqual(rows[1], [None, 0])
        self.assertEqual(rows[3], [None, 3])
        self.assertIn([1, "BOTH", 3], gremlin.degree_rows(self.graph, self.index))
        self.assertIn([1, "OUT", 3], gremlin.degree_rows(self.graph, self.index))

    def test_search_holds_every_term_of_a_value(self) -> None:
        rows = gremlin.search_rows(self.graph, self.index)
        marko, created = Value("node", (1, (), ())), Value("rel", (9, "", ()))
        self.assertIn(["mar", None, None, marko], rows)
        self.assertIn(["mar", None, "Vertex", marko], rows)
        self.assertIn(["0.4", None, "Edge", created], rows)
        self.assertFalse([row for row in rows if row[2] == "VertexProperty"])
        self.assertIn(["", None, None, marko], rows)


class GraphSON(unittest.TestCase):
    def test_modern(self) -> None:
        graph = gremlin.load_graphson(gremlin.DATA / "tinkerpop-modern.json")
        self.assertEqual((len(graph.vertices), len(graph.edges)), (6, 6))
        marko = next(v for v in graph.vertices if v[2].get("name") == "marko")
        self.assertEqual((marko[0], marko[1], marko[2]["age"]), (1, "person", 29))
        weights = sorted(edge[4]["weight"] for edge in graph.edges)
        self.assertEqual(weights, [0.2, 0.4, 0.4, 0.5, 1.0, 1.0])
        self.assertIn((7, "knows", 1, 2, {"weight": 0.5}), graph.edges)
        self.assertEqual([eid for eid, _, _, v, _ in graph.edges if v == 3], [9, 11, 12])
        ids = {vertex[0]: 100 + vertex[0] for vertex in graph.vertices}
        statements = list(gremlin.load_statements(graph, ids))
        # 6 vertices, then one statement per label: the 4 created edges, then the 2 knows edges
        self.assertEqual(len(statements), 8)
        self.assertTrue(statements[0][0].endswith("RETURN id(n)"))
        self.assertEqual(len(statements[6][1]["rows"]), 4)
        self.assertEqual([row[:2] for row in statements[7][1]["rows"]], [[101, 102], [101, 104]])
        with_ids = list(gremlin.load_statements(graph, ids, edge_ids=True))
        self.assertEqual(with_ids[6][1]["rows"][0][2]["@id"], graph.edges[0][0])

    def test_sink_has_self_loops(self) -> None:
        graph = gremlin.load_graphson(gremlin.DATA / "tinkerpop-sink.json")
        self.assertEqual(sorted(label for _, label, _ in graph.vertices), ["loops", "message", "message"])
        self.assertEqual(sorted((edge[2], edge[3]) for edge in graph.edges), [(1000, 1000), (2000, 2000), (2000, 2001)])
        statements = list(gremlin.load_statements(graph, {vertex[0]: vertex[0] for vertex in graph.vertices}))
        self.assertEqual(len(statements), 5)
        self.assertIn("sink", gremlin.GRAPHS)

    def test_crew_and_grateful(self) -> None:
        crew = gremlin.load_graphson(gremlin.DATA / "tinkerpop-crew.json")
        self.assertTrue(any(isinstance(value, list) for _, _, props in crew.vertices for value in props.values()))
        grateful = gremlin.load_graphson(gremlin.DATA / "grateful-dead.json")
        self.assertEqual((len(grateful.vertices), len(grateful.edges)), (808, 8049))
        names = {vid: props["name"] for vid, _, props in grateful.vertices}
        songs = [names[u] for _, label, u, v, _ in grateful.edges if label == "sungBy" and names[v] == "Bob_Dylan"]
        self.assertEqual(songs[:3], ["DEAD MAN DEAD MAN", "TOMORROW IS A LONG TIME", "I WANT YOU"])


if __name__ == "__main__":
    unittest.main()
