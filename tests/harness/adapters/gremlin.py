"""Gherkin adapter for the TinkerPop 3.8.3 Gremlin feature files: reads them unmodified, loads the toy graphs from
GraphSON, runs each scenario in a child process through the C API and judges it as the gremlin-python feature runner
does: values in TinkerPop's test grammar, numbers compared by family, error messages by the step's own rule.

Usage: gremlin.py --count                 check the pinned file and scenario counts
       gremlin.py --excluded              list the scenarios excluded by tag, with the tag
       gremlin.py --feature <path>        run every scenario of one feature file
"""

import argparse
import ctypes
import json
import os
import re
import subprocess
import sys
import tempfile
from collections import Counter
from collections.abc import Iterator, Sequence
from dataclasses import dataclass, field
from datetime import UTC, datetime
from decimal import Decimal
from graphlib import CycleError, TopologicalSorter
from pathlib import Path
from typing import Any

HARNESS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HARNESS))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import check  # noqa: E402 - the harness directory is added above
import tck  # noqa: E402 - the Gherkin reader is shared with the openCypher adapter
from check import Result, Value  # noqa: E402

ROOT = HARNESS.parents[1]
TINKERPOP = ROOT / "downloads" / "apache-tinkerpop-3.8.3-src" / "tinkerpop-3.8.3"
FEATURES = TINKERPOP / "gremlin-test" / "src" / "main" / "resources" / "org" / "apache" / "tinkerpop" / "gremlin"
FEATURES = FEATURES / "test" / "features"
DATA = TINKERPOP / "data"
GRAPHS = {
    "modern": "tinkerpop-modern.json", "crew": "tinkerpop-crew.json", "grateful": "grateful-dead.json",
    "sink": "tinkerpop-sink.json",
}  # fmt: skip
PIN_FILES, PIN_SCENARIOS = 159, 2095
CASE_TIMEOUT_S = 300  # Includes graph loading and the seeded path search on the grateful graph in debug builds.
EDGES_PER_STATEMENT = 256  # a list parameter of that many edges stays well under the size a bound value may have
EXIT_OK, EXIT_FAILED, EXIT_HARNESS, EXIT_CRASH = 0, 1, 2, 3
CN_LANG_OPENCYPHER, CN_LANG_GREMLIN = 1, 4
CN_OK, CN_EOF = 0, 1
WINDOWS_ERROR_MODE = 0x0001 | 0x0002 | 0x8000
# Tags whose scenarios need what the engine does not have; each is listed and counted as not passing.
EXCLUDED_TAGS = {
    "@GraphComputerOnly": "needs a GraphComputer (16-languages.md, X25)",
    "@WithVertexProgramStrategy": "needs a GraphComputer (16-languages.md, X25)",
}
# The steps named by the "Refused by name" row for Gremlin in 16-languages.md. A scenario that uses one is excluded with
# that citation.
REFUSED_STEPS = (
    (
        re.compile(r"\.\s*(shortestPath|pageRank|connectedComponent|peerPressure)\("),
        "a GraphComputer-only step (16-languages.md, Gremlin: Algorithms and search, Refused by name)",
    ),
    (re.compile(r"\.io\("), "io() to locations the host has not granted (16-languages.md, Gremlin: Refused by name)"),
)
PARAM_STEP = re.compile(r'using the (parameter|side effect) (\w+) defined as "(.*)"')
COUNT_STEP = re.compile(r'the graph should return (\d+) for count of "(.*)"')
ERROR_STEP = re.compile(
    r'the traversal will raise an error(?: with message (containing|starting with|ending with) text of "(.*)")?'
)
RESULT_COUNT_STEP = re.compile(r"the result should have a count of (\d+)")
NUMBER_SUFFIX = {
    "i": "int",
    "l": "int",
    "s": "int",
    "b": "int",
    "n": "decimal",
    "f": "float",
    "d": "float",
    "m": "decimal",
}


class HarnessError(Exception):
    """The run cannot proceed: a feature file, the counts, a graph or the library is unusable."""


class CaseError(Exception):
    """The scenario cannot pass; the message says why."""


# Toy graphs


@dataclass(slots=True)
class Graph:
    """A GraphSON graph: vertices (id, label, properties) and edges (id, label, out id, in id, properties). A vertex
    property with several values keeps them as a list."""

    vertices: list[tuple[Any, str, dict[str, Any]]] = field(default_factory=list)
    edges: list[tuple[Any, str, Any, Any, dict[str, Any]]] = field(default_factory=list)


GRAPHSON_TYPES = {
    "g:Int32": int, "g:Int64": int, "gx:Int16": int, "gx:Byte": int, "gx:BigInteger": int,
    "g:Float": float, "g:Double": float, "gx:BigDecimal": lambda value: Decimal(str(value)),
    "g:List": lambda value: [graphson_value(item) for item in value],
    "g:Set": lambda value: [graphson_value(item) for item in value],
    "g:Map": lambda value: {graphson_value(value[i]): graphson_value(value[i + 1]) for i in range(0, len(value), 2)},
}  # fmt: skip


def graphson_value(obj: Any) -> Any:
    """A GraphSON 3 value as a Python value: typed numbers unwrapped, lists and maps in place."""
    if isinstance(obj, dict) and "@type" in obj:
        convert = GRAPHSON_TYPES.get(obj["@type"])
        return convert(obj.get("@value")) if convert is not None else obj.get("@value")
    if isinstance(obj, list):
        return [graphson_value(item) for item in obj]
    if isinstance(obj, dict):
        return {key: graphson_value(item) for key, item in obj.items()}
    return obj


def load_graphson(path: Path) -> Graph:
    """The adjacency-list GraphSON of TinkerPop's data directory: one vertex per line with its outgoing edges."""
    graph = Graph()
    orders: dict[str, TopologicalSorter] = {}
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip():
            continue
        try:
            vertex = json.loads(line)
        except json.JSONDecodeError as error:
            raise HarnessError(f"{path}:{number}: {error}") from error
        props: dict[str, Any] = {}
        for key, entries in vertex.get("properties", {}).items():
            values = [graphson_value(entry["value"]) for entry in entries]
            props[key] = values[0] if len(values) == 1 else values
        vid = graphson_value(vertex["id"])
        graph.vertices.append((vid, vertex["label"], props))
        for direction in ("outE", "inE"):
            for label, edges in vertex.get(direction, {}).items():
                order = orders.setdefault(label, TopologicalSorter())
                previous = ()
                for edge in edges:
                    eid = graphson_value(edge["id"])
                    order.add(eid, *previous)
                    previous = (eid,)
        for label, edges in vertex.get("outE", {}).items():
            for edge in edges:
                edge_props = {key: graphson_value(value) for key, value in edge.get("properties", {}).items()}
                graph.edges.append((graphson_value(edge["id"]), label, vid, graphson_value(edge["inV"]), edge_props))
    # Rebuilds the insertion order from both adjacency lists. Some labels (followedBy) have conflicting constraints, so
    # those keep the outE order.
    rank: dict[Any, int] = {}
    for order in orders.values():
        try:
            rank.update({eid: i for i, eid in enumerate(order.static_order())})
        except CycleError:
            continue
    labels = {label: i for i, label in enumerate(dict.fromkeys(e[1] for e in graph.edges))}
    graph.edges.sort(key=lambda e: (labels[e[1]], rank.get(e[0], 0)))
    return graph


def cypher_name(name: str) -> str:
    return "`" + name.replace("`", "``") + "`"


def load_statements(graph: Graph, ids: dict[Any, int], edge_ids: bool = False) -> Iterator[tuple[str, dict[str, Any]]]:
    """openCypher statements and their parameters that create the graph. A vertex statement returns the node's id,
    which the caller puts in ids under the vertex's GraphSON id before it takes the first edge statement. An edge
    finds its ends by those ids. The edges of one label go together, in file order, EDGES_PER_STATEMENT at a time:
    the grateful graph loads in seconds, where one statement per edge that scanned the nodes for its ends took
    minutes. With edge_ids each edge keeps its GraphSON id as its user-supplied id (@id, 06-model.md)."""
    for _, label, props in graph.vertices:
        yield f"CREATE (n:{cypher_name(label)}) SET n = $p RETURN id(n)", {"p": props}
    by_label: dict[str, list[list[Any]]] = {}
    for eid, label, out_id, in_id, props in graph.edges:
        row = [ids[out_id], ids[in_id], {**props, "@id": eid} if edge_ids else props]
        by_label.setdefault(label, []).append(row)
    for label, rows in by_label.items():
        text = "UNWIND $rows AS e MATCH (a), (b) WHERE id(a) = e[0] AND id(b) = e[1] "
        text += f"CREATE (a)-[r:{cypher_name(label)}]->(b) SET r = e[2]"
        for start in range(0, len(rows), EDGES_PER_STATEMENT):
            yield text, {"rows": rows[start : start + EDGES_PER_STATEMENT]}


# The value grammar of the feature files


@dataclass(slots=True)
class Index:
    """The loaded graph's elements by the names the feature files use: vertices by their name property, edges as
    out-label->in."""

    vertices: dict[str, int] = field(default_factory=dict)
    edges: dict[str, int] = field(default_factory=dict)
    names: dict[int, str] = field(default_factory=dict)
    cells: dict[tuple[str, int], Any] = field(default_factory=dict)  # ("node" or "rel", id): the cn_value read back


def _split_top(text: str) -> list[str]:
    """The comma-separated items of a list body, commas inside brackets and braces kept."""
    items, depth, start = [], 0, 0
    for index, char in enumerate(text):
        if char in "[{":
            depth += 1
        elif char in "]}":
            depth -= 1
        elif char == "," and depth == 0:
            items.append(text[start:index].strip())
            start = index + 1
    if text.strip():
        items.append(text[start:].strip())
    return items


def _number(body: str, suffix: str | None) -> Value:
    if body in ("NaN", "Infinity", "-Infinity"):
        return Value("float", float(body.replace("Infinity", "inf")))
    family = NUMBER_SUFFIX.get(suffix or "", "")
    if not family:
        family = "int" if re.fullmatch(r"-?\d+", body) else "float"
    if family == "int":
        return Value("int", int(Decimal(body)))
    if family == "decimal":
        return Value("decimal", str(Decimal(body).normalize()))
    number = float(body)
    return Value("float", 0.0 if number == 0 else number)


def map_key(value: Value) -> str:
    """A map key as the checker keeps it: strings as they are, any other value by its canonical form."""
    return value.payload if value.kind == "string" else json.dumps(value.canonical(), separators=(",", ":"))


def _map_value(obj: Any, index: Index) -> Value:
    """A map, list or scalar of m[...]: strings inside follow the value grammar, plain JSON numbers stay numbers."""
    if isinstance(obj, dict):
        entries = sorted((map_key(parse_value(key, index)), _map_value(item, index)) for key, item in obj.items())
        return Value("map", tuple(entries))
    if isinstance(obj, list):
        return Value("list", tuple(_map_value(item, index) for item in obj))
    if isinstance(obj, str):
        return parse_value(obj, index)
    if obj is None:
        return check.NULL
    kind = "bool" if isinstance(obj, bool) else "int" if isinstance(obj, int) else "float"
    return Value(kind, obj if kind != "float" else float(obj))


def element(kind: str, name: str, index: Index) -> int:
    table = index.vertices if kind == "v" else index.edges
    try:
        return table[name]
    except KeyError:
        raise CaseError(f"the graph has no {'vertex' if kind == 'v' else 'edge'} {name}") from None


def instant(text: str) -> str:
    """A datetime as one UTC instant, so offsets and Z compare equal."""
    return datetime.fromisoformat(text.replace("Z", "+00:00")).astimezone(UTC).isoformat()


def _element_value(prefix: str, body: str, suffix: str | None, index: Index) -> Value:
    ident = element(prefix, body, index)
    if suffix == "id":
        return Value("int", ident)
    if suffix == "sid":
        return Value("string", str(ident))
    return Value("node", (ident, (), ())) if prefix == "v" else Value("rel", (ident, "", ()))


def _set_value(body: str, index: Index) -> Value:
    items = [parse_value(item, index) for item in _split_top(body)]
    return Value("set", sorted((item.canonical() for item in items), key=json.dumps))


def _property_value(body: str, index: Index) -> Value:
    key, _, value = body.partition("->")
    return Value("property", [key, parse_value(value, index).canonical()])


def _lambda_value(*_: object) -> Value:
    raise CaseError("the scenario passes a lambda, which Gremlin text in Constellation refuses")


GRAMMAR = {
    "d": lambda body, suffix, _: _number(body, suffix),
    "v": lambda body, suffix, index: _element_value("v", body, suffix, index),
    "e": lambda body, suffix, index: _element_value("e", body, suffix, index),
    "p": lambda body, _, index: Value("path", tuple(parse_value(item, index) for item in _split_top(body))),
    "l": lambda body, _, index: Value("list", tuple(parse_value(item, index) for item in _split_top(body))),
    "s": lambda body, _, index: _set_value(body, index),
    "m": lambda body, _, index: _map_value(json.loads(body), index),
    "t": lambda body, *_: Value("string", "~" + body),
    "D": lambda body, *_: Value("string", "~" + body.lower()),
    "M": lambda body, *_: Value("string", body),
    "vp": lambda body, _, index: _property_value(body, index),
    "str": lambda body, suffix, _: Value("string", body + (f".{suffix}" if suffix else "")),
    "dt": lambda body, *_: Value("temporal", ("datetime", instant(body))),
    "uuid": lambda body, *_: Value("uuid", body.lower()),
    "c": _lambda_value,
}
WORDS = {"null": check.NULL, "true": Value("bool", True), "false": Value("bool", False)}


def parse_value(text: str, index: Index) -> Value:
    """One cell or parameter in TinkerPop's grammar: d[x].i, v[name], v[name].id, e[a-label->b], p[...], l[...],
    s[...], m[{...}], t[id], D[OUT], M[inV], vp[key->value], str[...], dt[...], uuid[...], null, true, false; any
    other text is a string. T and Direction tokens are strings with a ~ prefix and Merge tokens plain strings, as
    the lowering writes them."""
    text = text.strip()
    if text in WORDS:
        return WORDS[text]
    match = re.fullmatch(r"(\w+)\[(.*)\](?:\.(\w+))?", text, re.DOTALL)
    if match is None or match.group(1) not in GRAMMAR:
        return Value("string", text)
    prefix, body, suffix = match.groups()
    return GRAMMAR[prefix](body, suffix, index)


# Scenarios


@dataclass(slots=True)
class Scenario:
    case_id: str
    tags: tuple[str, ...]
    graph: str | None = None
    initializer: str = ""
    params: list[tuple[str, str]] = field(default_factory=list)
    side_effects: list[tuple[str, str]] = field(default_factory=list)
    traversal: str = ""
    action: str = "list"  # "list" or "next"
    expect: str = ""  # unordered, ordered, of, empty, count, error, tree, nothing
    table: list[str] = field(default_factory=list)
    count: int | None = None
    error: tuple[str, str] | None = None  # rule, text
    tree: str = ""
    subgraph: dict[str, list[str]] = field(default_factory=dict)  # "vertices" or "edges": cells
    graph_counts: list[tuple[int, str]] = field(default_factory=list)
    excluded: str = ""


def _graph(scenario: Scenario, _step: tck.Step, match: re.Match[str]) -> None:
    scenario.graph = None if match.group(1) == "empty" else match.group(1)


def _param(scenario: Scenario, _step: tck.Step, match: re.Match[str]) -> None:
    target = scenario.params if match.group(1) == "parameter" else scenario.side_effects
    target.append((match.group(2), match.group(3).replace('\\"', '"')))


def _rows(scenario: Scenario, step: tck.Step, match: re.Match[str]) -> None:
    scenario.expect, scenario.table = match.group(1), [row[0] for row in step.table[1:]]


def _count(scenario: Scenario, _step: tck.Step, match: re.Match[str]) -> None:
    scenario.count = int(match.group(1))
    scenario.expect = scenario.expect or "count"


def _error(scenario: Scenario, _step: tck.Step, match: re.Match[str]) -> None:
    scenario.expect, scenario.error = "error", (match.group(1) or "", match.group(2) or "")


def _subgraph(scenario: Scenario, step: tck.Step, _match: re.Match[str]) -> None:
    scenario.expect = "subgraph"
    scenario.subgraph[step.table[0][0]] = [row[0] for row in step.table[1:]]


def _graph_count(scenario: Scenario, _step: tck.Step, match: re.Match[str]) -> None:
    scenario.graph_counts.append((int(match.group(1)), match.group(2).replace('\\"', '"')))


def _set(name: str, value: Any) -> Any:
    def apply(scenario: Scenario, step: tck.Step, _match: re.Match[str]) -> None:
        setattr(scenario, name, step.doc or "" if value is None else value)

    return apply


STEPS = (
    (re.compile("the (.*) graph"), _graph),
    (re.compile("the graph initializer of"), _set("initializer", None)),
    (PARAM_STEP, _param),
    (re.compile("the traversal of"), _set("traversal", None)),
    (re.compile("iterated to list"), _set("action", "list")),
    (re.compile("iterated next"), _set("action", "next")),
    (re.compile("the result should be (unordered|ordered|of)"), _rows),
    (re.compile("the result should be empty"), _set("expect", "empty")),
    (RESULT_COUNT_STEP, _count),
    (ERROR_STEP, _error),
    (re.compile("the result should be a tree with a structure of"), _set("expect", "tree")),
    (re.compile("the result should be a subgraph with the following"), _subgraph),
    (COUNT_STEP, _graph_count),
)


def local_scenario(name: str, scenario: Scenario) -> Scenario:
    """The GLV placeholders have names and explanations but no executable steps."""
    write = re.fullmatch(r"g_io_write(_withXwriter_)?X?(kryo|gryo|graphson|graphml)X", name)
    if write:
        codec = write[2]
        option = f".with(IO.writer,IO.{codec})" if write[1] else ""
        scenario.traversal = f"g.io('modern.{codec}'){option}.write()"
        scenario.expect = "error"
        scenario.error = ("containing", "io() reads and writes files, which the host has not granted")
        return scenario

    scenario.graph = "modern"
    scenario.expect = "unordered"
    if name == "g_V_group_byXbothE_countX_byXgroup_byXlabelXX":
        scenario.traversal = "g.V().group().by(bothE().count()).by(group().by(label))"
        scenario.table = [
            'm[{"d[1].i":{"software":["v[ripple]"],"person":["v[vadas]","v[peter]"]},'
            '"d[3].i":{"software":["v[lop]"],"person":["v[marko]","v[josh]"]}}]'
        ]
    elif name == (
        "g_V_repeatXunionXoutXknowsX_groupXaX_byXageX__outXcreatedX_groupXbX_byXnameX_"
        "byXcountXX_groupXaX_byXnameXX_timesX2X_capXa_bX"
    ):
        scenario.traversal = (
            "g.V().repeat(union(out('knows').group('a').by('age'),out('created').group('b').by('name')"
            ".by(count())).group('a').by('name')).times(2).cap('a','b')"
        )
        scenario.table = [
            'm[{"a":{"d[32].i":["v[josh]"],"d[27].i":["v[vadas]"],"josh":["v[josh]"],'
            '"ripple":["v[ripple]","v[ripple]"],"lop":["v[lop]","v[lop]","v[lop]","v[lop]"],'
            '"vadas":["v[vadas]"]},"b":{"ripple":2,"lop":4}}]'
        ]
    elif name == "g_injectXg_VX1X_propertiesXnameX_nextX_value":
        # A property cannot be bound through the C API, so it is resolved inside the traversal.
        scenario.traversal = "g.inject(1).map(V().has('name','marko').properties('name')).value()"
        scenario.table = ["marko"]
    elif name in (
        "g_V_hasXageX_properties_hasXid_nameIdX_value",
        "g_V_hasXageX_properties_hasXid_nameIdAsStringX_value",
    ):
        scenario.tags += ("@UserSuppliedVertexPropertyIds",)
        ident = "'0'" if "AsString" in name else "0"  # marko's name property in tinkerpop-modern.json
        scenario.traversal = f"g.V().has('age').properties().has(T.id,{ident}).value()"
        scenario.table = ["marko"]
    else:
        raise HarnessError(f"unknown upstream placeholder: {name}")
    return scenario


def build_scenario(feature: tck.Feature, definition: tck.Definition) -> Scenario:
    scenario = Scenario(f"{feature.name}: {definition.name}", definition.tags)
    if [step.text for step in definition.steps] == ["an unsupported test", "nothing should happen because"]:
        return local_scenario(definition.name, scenario)
    for step in definition.steps:
        for pattern, apply in STEPS:
            if (match := pattern.fullmatch(step.text)) is not None:
                apply(scenario, step, match)
                if scenario.expect == "tree" and not scenario.tree:
                    scenario.tree = step.doc or ""
                break
        else:
            raise HarnessError(f"{feature.path}:{definition.line}: unknown step {step.text!r}")
    for tag in definition.tags:
        if tag in EXCLUDED_TAGS:
            scenario.excluded = f"{tag}: {EXCLUDED_TAGS[tag]}"
    for pattern, citation in REFUSED_STEPS:
        if not scenario.excluded and pattern.search(scenario.traversal or ""):
            scenario.excluded = citation
    if not scenario.excluded and (not scenario.traversal or not scenario.expect):
        raise HarnessError(f"{feature.path}:{definition.line}: a scenario needs a traversal and an outcome")
    return scenario


def scenarios(feature: tck.Feature) -> list[Scenario]:
    return [build_scenario(feature, definition) for definition in feature.definitions]


def discover(root: Path = FEATURES) -> list[tck.Feature]:
    return [tck.parse_feature(path) for path in sorted(root.rglob("*.feature"))]


def check_counts(features: Sequence[tck.Feature]) -> tuple[int, int]:
    files, total = len(features), sum(len(feature.definitions) for feature in features)
    if (files, total) != (PIN_FILES, PIN_SCENARIOS):
        raise HarnessError(f"TinkerPop counts {files}/{total}, pinned {PIN_FILES}/{PIN_SCENARIOS}")
    return files, total


# Judging


def tree_lines(text: str) -> dict[str, Any]:
    """The expected tree, |--name lines indented three spaces per level, as nested dicts."""
    root: dict[str, Any] = {}
    stack: list[tuple[int, dict[str, Any]]] = [(-1, root)]
    for line in text.splitlines():
        if "|--" not in line:
            continue
        depth = line.index("|--") // 3
        while stack[-1][0] >= depth:
            stack.pop()
        node: dict[str, Any] = {}
        stack[-1][1][line.split("|--", 1)[1].strip()] = node
        stack.append((depth, node))
    return root


def same_tree(expected: dict[str, Any], actual: Value, index: Index) -> bool:
    if actual.kind != "map" or len(actual.payload) != len(expected):
        return False
    branches = dict(actual.payload)
    for name, child in expected.items():
        key = map_key(parse_value(name, index))
        if key not in branches or not same_tree(child, branches[key], index):
            return False
    return True


def message_matches(rule: str, want: str, got: str) -> bool:
    if rule == "starting with":
        return got.startswith(want)
    if rule == "ending with":
        return got.endswith(want)
    return want in got


def subgraph_problems(scenario: Scenario, rows: list[Value], index: Index) -> list[str]:
    """A subgraph is a list of relationships with their end nodes (16-languages.md), which iterated next reads item by
    item; its vertices are the ends of its edges, named out-label->in in the index. Each part is compared as a bag."""
    names = {ident: name for name, ident in index.edges.items()}
    if any(row.kind != "rel" or row.payload[0] not in names for row in rows):
        return ["expected one subgraph value"]
    ends = {end for row in rows for end in re.fullmatch(r"(.+?)-.+->(.+)", names[row.payload[0]]).groups()}
    parts = {"edges": rows, "vertices": [Value("node", (index.vertices[end], (), ())) for end in ends]}
    problems = []
    for part, cells in scenario.subgraph.items():
        items = parts.get(part, [])
        expected = Result("ok", ("result",), [(parse_value(cell, index),) for cell in cells])
        actual = Result("ok", ("result",), [(item,) for item in items])
        problems += [f"subgraph {part}: {problem}" for problem in check.check_result(expected, actual)]
    return problems


def error_problems(scenario: Scenario, outcome: dict[str, Any]) -> list[str]:
    if outcome["status"] != "error":
        return ["expected an error, got a result"]
    rule, want = scenario.error or ("", "")
    if want and not message_matches(rule, want, outcome["message"]):
        return [f"error message: expected {rule or 'containing'} {want!r}, got {outcome['message']!r}"]
    return []


def row_problems(scenario: Scenario, rows: list[Value], index: Index) -> list[str]:
    problems = []
    if scenario.count is not None and len(rows) != scenario.count:
        problems.append(f"count: expected {scenario.count}, got {len(rows)}")
    if scenario.expect == "empty" and rows:
        problems.append(f"expected no result, got {len(rows)}")
    if scenario.expect in ("unordered", "ordered"):
        want = [(parse_value(cell, index),) for cell in scenario.table]
        kind = "ordered" if scenario.expect == "ordered" else "bag"
        expected = Result("ok", ("result",), want, kind)
        actual = Result("ok", ("result",), [(row,) for row in rows], kind)
        problems += check.check_result(expected, actual)
    elif scenario.expect == "of":
        allowed = {check.row_key((parse_value(cell, index),)) for cell in scenario.table}
        problems += [f"unexpected result {row.canonical()}" for row in rows if check.row_key((row,)) not in allowed]
    return problems


def judge(scenario: Scenario, outcome: dict[str, Any], index: Index) -> list[str]:
    """Problems of one outcome: {"status": "ok", "rows": [Value...]} or {"status": "error", "message": text}."""
    if scenario.expect == "error":
        return error_problems(scenario, outcome)
    if outcome["status"] != "ok":
        return [f"unexpected error: {outcome['message']}"]
    rows: list[Value] = outcome["rows"]
    if scenario.expect == "tree":
        expected = tree_lines(scenario.tree)
        return [] if len(rows) == 1 and same_tree(expected, rows[0], index) else ["the tree differs"]
    if scenario.expect == "subgraph":
        return subgraph_problems(scenario, rows, index)
    return row_problems(scenario, rows, index)


# Child: one scenario, one fresh in-memory database, through the C API.


class CnValue(ctypes.Structure):
    _fields_ = (("type", ctypes.c_uint32), ("flags", ctypes.c_uint32), ("raw", ctypes.c_uint8 * 40))

    def word(self, index: int) -> int:
        return int.from_bytes(bytes(self.raw[index * 8 : index * 8 + 8]), "little")

    def signed(self) -> int:
        return int.from_bytes(bytes(self.raw[0:8]), "little", signed=True)

    def double(self) -> float:
        return ctypes.c_double.from_buffer_copy(bytes(self.raw[0:8])).value


class Handle(ctypes.Structure):
    _fields_ = (("v", ctypes.c_uint64),)


class CnError(ctypes.Structure):
    _fields_ = (("opaque", ctypes.c_uint64 * 99),)  # cn_error: 792 bytes


CN_TYPE = {
    "NULL": 1, "BOOL": 2, "INT64": 3, "FLOAT64": 4, "DECIMAL": 5, "STRING": 6, "BYTES": 7, "DATE": 8,
    "LOCAL_TIME": 9, "TIME": 10, "LOCAL_DATETIME": 11, "DATETIME": 12, "DURATION": 13, "UUID": 14, "VECTOR": 15,
    "NODE": 16, "RELATIONSHIP": 17, "PATH": 18, "LIST": 19, "SET": 20, "MAP": 21, "JSON": 25, "PROPERTY": 26,
}  # fmt: skip
VE_SCALAR, VE_LARGE, VE_MAP_KEY, VE_PATH_NODE, VE_PATH_REL, VE_END = 1, 2, 6, 9, 10, 12
BEGIN_EVENTS = {3: "list", 5: "map", 8: "path"}
CN_TEXT_PLAIN = 1
CN_PART_LABELS, CN_PART_PROPERTY = 1, 3
TEMPORAL = {8: "date", 9: "local_time", 10: "time", 11: "local_datetime", 12: "datetime", 13: "duration"}
REQUIRED_EXPORTS = (
    "cn_open", "cn_close", "cn_connect", "cn_disconnect", "cn_prepare", "cn_stmt_close", "cn_bind_value",
    "cn_bind_text", "cn_execute", "cn_result_next", "cn_result_close", "cn_batch_rows", "cn_batch_value",
    "cn_batch_release", "cn_value_reader_open", "cn_value_reader_next", "cn_value_reader_close", "cn_value_text",
    "cn_element_open", "cn_error_message",
)  # fmt: skip


def closed(frame: list[Any]) -> Value:
    """The value of a finished container frame [kind, items, type, key]."""
    kind, items, declared, _ = frame
    if kind == "map":
        return Value("map", tuple(sorted(items)))
    if declared == CN_TYPE["SET"]:
        return Value("set", sorted((item.canonical() for item in items), key=json.dumps))
    return Value(kind, tuple(items))


def _float(value: float) -> Value:
    return Value("float", 0.0 if value == 0 else value)


SCALARS = {
    CN_TYPE["NULL"]: lambda _driver, _value: check.NULL,
    CN_TYPE["BOOL"]: lambda _driver, value: Value("bool", bool(value.raw[0])),
    CN_TYPE["INT64"]: lambda _driver, value: Value("int", value.signed()),
    CN_TYPE["FLOAT64"]: lambda _driver, value: _float(value.double()),
    CN_TYPE["DECIMAL"]: lambda driver, value: Value("decimal", str(Decimal(driver.text(value)).normalize())),
    CN_TYPE["STRING"]: lambda driver, value: Value("string", driver.text(value)),
    CN_TYPE["UUID"]: lambda driver, value: Value("uuid", driver.text(value).lower()),
    CN_TYPE["DATETIME"]: lambda driver, value: Value("temporal", ("datetime", instant(driver.text(value)))),
    CN_TYPE["NODE"]: lambda _driver, value: Value("node", (value.word(1), (), ())),
    CN_TYPE["RELATIONSHIP"]: lambda _driver, value: Value("rel", (value.word(1), "", ())),
}


class Driver:
    """The C API of 20-c-api.md through ctypes: statements, parameters, results and value readers."""

    def __init__(self, lib: ctypes.CDLL) -> None:
        missing = [name for name in REQUIRED_EXPORTS if not hasattr(lib, name)]
        if missing:
            raise CaseError(f"the library lacks the C API: {', '.join(missing)}")
        self.lib = lib
        self.properties: dict[bytes, Value] = {}
        lib.cn_error_message.restype = ctypes.c_char_p
        self.error = CnError()
        self.db, self.conn = Handle(), Handle()
        self.call("cn_open", None, ctypes.c_uint64(0), None, ctypes.byref(self.db), ctypes.byref(self.error))
        self.call("cn_connect", self.db, ctypes.byref(self.conn), ctypes.byref(self.error))

    def close(self) -> None:
        self.lib.cn_disconnect(self.conn)
        self.lib.cn_close(self.db)

    def call(self, name: str, *args: Any) -> int:
        status = getattr(self.lib, name)(*args)
        if status not in (CN_OK, CN_EOF):
            message = self.lib.cn_error_message(ctypes.byref(self.error)).decode("utf-8", "replace")
            # The generic sentence says nothing about the cause, but the status does.
            raise EngineError(f"{message} (status {status})" if message == "the statement failed" else message)
        return status

    def text(self, value: CnValue) -> str:
        buf, n, done, out = ctypes.create_string_buffer(4096), ctypes.c_uint32(), ctypes.c_uint8(), b""
        offset = 0
        while not done.value:
            self.call("cn_value_text", ctypes.byref(value), CN_TEXT_PLAIN, ctypes.c_uint64(offset), buf, 4096,
                      ctypes.byref(n), ctypes.byref(done))  # fmt: skip
            out += buf.raw[: n.value]
            offset += n.value
        return out.decode("utf-8")

    def scalar(self, value: CnValue) -> Value:
        if value.type == CN_TYPE["PROPERTY"]:
            identity = ctypes.string_at(value.word(0), value.word(1))
            return self.properties.get(identity, Value("property", identity))
        convert = SCALARS.get(value.type)
        if convert is not None:
            return convert(self, value)
        if value.type in TEMPORAL:
            return Value("temporal", (TEMPORAL[value.type], self.text(value)))
        raise CaseError(f"a result value of type {value.type} the adapter does not read")

    def read(self, batch: Handle, col: int, row: int) -> Value:
        top = CnValue()
        self.call("cn_batch_value", batch, col, row, ctypes.byref(top))
        if top.type not in (CN_TYPE["LIST"], CN_TYPE["SET"], CN_TYPE["MAP"], CN_TYPE["PATH"]):
            return self.scalar(top)
        reader = Handle()
        self.call("cn_value_reader_open", batch, col, row, ctypes.byref(reader), ctypes.byref(self.error))
        try:
            return self.walk(reader)
        finally:
            self.lib.cn_value_reader_close(reader)

    def walk(self, reader: Handle) -> Value:
        """A container from its events: lists, sets, maps and paths nest on a stack of [kind, items, type, key]."""
        stack: list[list[Any]] = []
        event, value = ctypes.c_uint32(), CnValue()
        while True:
            self.call("cn_value_reader_next", reader, ctypes.byref(event), ctypes.byref(value),
                      ctypes.byref(self.error))  # fmt: skip
            code = event.value
            if code == VE_END:
                return check.NULL
            if code == VE_LARGE:
                raise CaseError("a large value inside a container")
            if code in BEGIN_EVENTS:
                stack.append([BEGIN_EVENTS[code], [], value.type, None])
                continue
            done = (
                self.scalar(value)
                if code in (VE_SCALAR, VE_MAP_KEY, VE_PATH_NODE, VE_PATH_REL)
                else closed(stack.pop())
            )
            if not stack:
                return done
            frame = stack[-1]
            if frame[0] != "map":
                frame[1].append(done)
            elif frame[3] is None:
                frame[3] = map_key(done)
            else:
                frame[1].append((frame[3], done))
                frame[3] = None

    def bind(self, stmt: Handle, name: str, value: Value) -> None:
        raw = name.encode("utf-8")
        if value.kind in ("list", "map", "set"):
            text = json.dumps(plain_json(value))
            data = text.encode("utf-8")
            self.call("cn_bind_text", stmt, raw, ctypes.c_uint64(len(raw)), CN_TYPE["JSON"], data,
                      ctypes.c_uint64(len(data)), ctypes.byref(self.error))  # fmt: skip
            return
        if value.kind == "decimal":
            data = value.payload.encode("utf-8")
            self.call("cn_bind_text", stmt, raw, ctypes.c_uint64(len(raw)), CN_TYPE["DECIMAL"], data,
                      ctypes.c_uint64(len(data)), ctypes.byref(self.error))  # fmt: skip
            return
        cell, keep = CnValue(), None
        match value.kind:
            case "null":
                cell.type = CN_TYPE["NULL"]
            case "bool":
                cell.type, cell.raw[0] = CN_TYPE["BOOL"], int(value.payload)
            case "int":
                cell.type = CN_TYPE["INT64"]
                ctypes.memmove(cell.raw, ctypes.byref(ctypes.c_int64(value.payload)), 8)
            case "float":
                cell.type = CN_TYPE["FLOAT64"]
                ctypes.memmove(cell.raw, ctypes.byref(ctypes.c_double(value.payload)), 8)
            case "string":
                keep = ctypes.create_string_buffer(value.payload.encode("utf-8"))
                cell.type = CN_TYPE["STRING"]
                length = len(value.payload.encode("utf-8"))
                ctypes.memmove(cell.raw, ctypes.byref(ctypes.c_void_p(ctypes.addressof(keep))), 8)
                ctypes.memmove(ctypes.addressof(cell.raw) + 8, ctypes.byref(ctypes.c_uint64(length)), 8)
            case _:
                raise CaseError(f"a parameter of kind {value.kind} the adapter cannot bind")
        self.call("cn_bind_value", stmt, raw, ctypes.c_uint64(len(raw)), ctypes.byref(cell))
        del keep

    def run(
        self, lang: int, text: str, params: dict[str, Value], limit: int | None = None, values: bool = True
    ) -> list[list[Value]]:
        """Every row of one statement, at most limit; values=False counts rows without reading them, for rows such
        as property values that the adapter does not read."""
        data = text.encode("utf-8")
        stmt, result, batch = Handle(), Handle(), Handle()
        self.call("cn_prepare", self.conn, lang, data, ctypes.c_uint64(len(data)), 0, ctypes.byref(stmt),
                  ctypes.byref(self.error))  # fmt: skip
        rows: list[list[Value]] = []
        try:
            for name, value in params.items():
                self.bind(stmt, name, value)
            self.call("cn_execute", stmt, ctypes.byref(result), ctypes.byref(self.error))
            try:
                while limit is None or len(rows) < limit:
                    status = self.call("cn_result_next", result, ctypes.byref(batch), ctypes.byref(self.error))
                    if status == CN_EOF:
                        break
                    try:
                        count = ctypes.c_uint32()
                        self.call("cn_batch_rows", batch, ctypes.byref(count))
                        rows += [[self.read(batch, 0, row) if values else None] for row in range(count.value)]
                    finally:
                        self.lib.cn_batch_release(batch)
            finally:
                self.lib.cn_result_close(result)
        finally:
            self.lib.cn_stmt_close(stmt)
        return rows if limit is None else rows[:limit]

    def element_text(self, batch: Handle, cell: CnValue, part: int, key: str) -> str | None:
        reader, raw = Handle(), key.encode("utf-8")
        self.call("cn_element_open", batch, ctypes.byref(cell), part, raw, ctypes.c_uint64(len(raw)),
                  ctypes.byref(reader), ctypes.byref(self.error))  # fmt: skip
        try:
            value = self.walk(reader)
        finally:
            self.lib.cn_value_reader_close(reader)
        if value.kind == "list" and value.payload:
            value = value.payload[0]
        return value.payload if value.kind == "string" else None

    def index(self) -> Index:
        """The vertices by name and the edges as out-label->in, read back through openCypher."""
        index = Index()
        for text, kind in (("MATCH (n) RETURN n", "v"), ("MATCH ()-[r]->() RETURN r", "e")):
            data = text.encode("utf-8")
            stmt, result, batch = Handle(), Handle(), Handle()
            self.call("cn_prepare", self.conn, CN_LANG_OPENCYPHER, data, ctypes.c_uint64(len(data)), 0,
                      ctypes.byref(stmt), ctypes.byref(self.error))  # fmt: skip
            self.call("cn_execute", stmt, ctypes.byref(result), ctypes.byref(self.error))
            while self.call("cn_result_next", result, ctypes.byref(batch), ctypes.byref(self.error)) != CN_EOF:
                count = ctypes.c_uint32()
                self.call("cn_batch_rows", batch, ctypes.byref(count))
                for row in range(count.value):
                    cell = CnValue()
                    self.call("cn_batch_value", batch, 0, row, ctypes.byref(cell))
                    ident = cell.word(1)
                    index.cells[("node" if kind == "v" else "rel", ident)] = tck.CnValue.from_buffer_copy(cell)
                    if kind == "v":
                        name = self.element_text(batch, cell, CN_PART_PROPERTY, "name")
                        if name is not None:
                            index.vertices.setdefault(name, ident)
                            index.names[ident] = name
                        continue
                    label = self.element_text(batch, cell, CN_PART_LABELS, "") or ""
                    out_name = index.names.get(cell.word(2), str(cell.word(2)))
                    in_name = index.names.get(cell.word(3), str(cell.word(3)))
                    index.edges[f"{out_name}-{label}->{in_name}"] = ident
                self.lib.cn_batch_release(batch)
            self.lib.cn_result_close(result)
            self.lib.cn_stmt_close(stmt)
        return index


class EngineError(Exception):
    """The engine returned an error; the message is its text."""


def plain_json(value: Value) -> Any:
    """A list, set or map parameter as the plain JSON that cn_bind_text reads; a set's elements are canonical."""
    if value.kind == "set":
        return [json_of(item) for item in value.payload]
    if value.kind == "list":
        return [plain_json(item) for item in value.payload]
    if value.kind == "map":
        return {key: plain_json(item) for key, item in value.payload}
    if value.kind in ("null", "bool", "int", "float", "string"):
        return value.payload
    raise CaseError(f"a parameter of kind {value.kind} inside a list or map the adapter cannot bind")


TOKEN_TEXT = {"~label": "T.label", "~id": "T.id", "~key": "T.key", "~value": "T.value",
              "~out": "Direction.OUT", "~in": "Direction.IN",
              "~both": "Direction.BOTH", "~from": "Direction.from", "~to": "Direction.to"}  # fmt: skip


def gremlin_literal(value: Value) -> str:
    """A side effect's value as Gremlin text: Gremlin.g4 takes only a literal in withSideEffect()."""
    match value.kind:
        case "null":
            return "null"
        case "bool":
            return "true" if value.payload else "false"
        case "int":
            return str(value.payload)
        case "float":
            return f"{value.payload!r}d"
        case "decimal":
            return f"{value.payload}m"
        case "string":
            return TOKEN_TEXT.get(value.payload) or json.dumps(value.payload)
        case "list":
            return "[" + ", ".join(gremlin_literal(item) for item in value.payload) + "]"
        case "set":
            items = (Value(kind, float(body) if kind == "float" else body) for kind, body in value.payload)
            return "{" + ", ".join(gremlin_literal(item) for item in items) + "}"
        case "map":
            entries = [f"{f'({TOKEN_TEXT[key]})' if key in TOKEN_TEXT else json.dumps(key)}: {gremlin_literal(item)}"
                       for key, item in value.payload]  # fmt: skip
            return "[" + ", ".join(entries) + "]" if entries else "[:]"
    raise CaseError(f"a side effect of kind {value.kind} the adapter cannot write as Gremlin text")


def hidden_key_literal(text: str, index: Index) -> str | None:
    """A map parameter with a string key in the hidden namespace ("~id", where t[id] is the token) as Gremlin text.
    Bound as JSON the key would read as the token, so the parameter is written inline, where it stays a string."""
    match = re.fullmatch(r"m\[(.*)\]", text.strip(), re.DOTALL)
    entries = json.loads(match.group(1)) if match else None
    if not isinstance(entries, dict) or not any(key.startswith("~") for key in entries):
        return None
    keys = {key: json.dumps(key) if key.startswith("~") else f"({gremlin_literal(parse_value(key, index))})"
            for key in entries}  # fmt: skip
    return (
        "["
        + ", ".join(f"{keys[key]}: {gremlin_literal(_map_value(item, index))}" for key, item in entries.items())
        + "]"
    )


def json_of(canonical: list[Any]) -> Any:
    """A set element's canonical form back to plain JSON, for scalar elements."""
    kind, body = canonical
    return None if kind == "null" else body


def load_graph(driver: Driver, name: str, edge_ids: bool = False, property_ids: bool = False) -> None:
    if name not in GRAPHS:
        raise CaseError(f"no loader for the {name} graph")
    graph = load_graphson(DATA / GRAPHS[name])
    ids: dict[Any, int] = {}
    vertices = iter(graph.vertices)
    for text, params in load_statements(graph, ids, edge_ids):
        values = {key: _map_value(value, Index()) for key, value in params.items()}
        rows = driver.run(CN_LANG_OPENCYPHER, text, values)
        if rows:
            ids[next(vertices)[0]] = rows[0][0].payload
    if name != "crew" and not property_ids:
        return
    # GraphSON keeps the identity and metadata of a vertex property alongside each individual value.
    for line in (DATA / GRAPHS[name]).read_text(encoding="utf-8").splitlines():
        vertex = graphson_value(json.loads(line))
        props = vertex.get("properties", {})
        start = f"g.V({ids[vertex['id']]})"
        for key, entries in props.items():
            text = start
            for i, entry in enumerate(entries):
                args = [
                    "list" if i else "single",
                    json.dumps(key),
                    json.dumps(entry["value"]),
                    "T.id",
                    json.dumps(entry["id"]),
                ]
                for name, value in entry.get("properties", {}).items():
                    args.extend([json.dumps(name), json.dumps(value)])
                text += f".property({', '.join(args)})"
            rows = driver.run(CN_LANG_GREMLIN, text + f".properties({json.dumps(key)})", {})
            for (identity,), entry in zip(rows, entries, strict=True):
                owner = props["name"][0]["value"]
                value = _map_value(entry["value"], Index())
                driver.properties[identity.payload] = Value("property", [f"{owner}-{key}", value.canonical()])


def as_id_param(value: Value) -> Value:
    """A vertex or edge parameter bound as its id: cn_bind_value has no node or relationship kind, and the lowering
    takes an id where TinkerPop takes the element (g.V(v) is g.V(id), from() and to() resolve an id too)."""
    if value.kind in ("node", "rel"):
        return Value("int", value.payload[0])
    if value.kind == "list":
        return Value("list", tuple(as_id_param(item) for item in value.payload))
    if value.kind == "map":
        return Value("map", tuple((key, as_id_param(item)) for key, item in value.payload))
    return value


def used_params(text: str, params: dict[str, Value]) -> dict[str, Value]:
    """The parameters a statement names: the engine refuses a bind of a name the statement does not use."""
    return {name: value for name, value in params.items() if re.search(rf"\b{re.escape(name)}\b", text)}


# The TinkerGraph services of the Call feature, registered as table procedures with the rows of the loaded graph. The
# search rows hold every term of each property value, so a search term answers with the elements whose values contain
# it. A regex has no rows. TinkerGraph yields the matching property and a host procedure cannot, so a row yields its
# element, which element() keeps. The degree rows hold the edges of each vertex in each direction.
SERVICE_SEARCH = (
    "tinker.search(search = NULL :: STRING?, regex = NULL :: STRING?, type = NULL :: STRING?) :: (element :: ANY)"
)
SERVICE_DEGREE = "tinker.degree.centrality(id = NULL :: INTEGER?, direction = NULL :: STRING?) :: (degree :: INTEGER)"


def property_texts(props: dict[str, Any]) -> list[str]:
    values = [item for value in props.values() for item in (value if isinstance(value, list) else [value])]
    return [str(value) for value in values]


def substrings(text: str) -> set[str]:
    return {text[start:end] for start in range(len(text) + 1) for end in range(start, len(text) + 1)}


def vertex_names(graph: Graph) -> dict[Any, str]:
    return {vid: props["name"] for vid, _, props in graph.vertices if "name" in props}


def search_rows(graph: Graph, index: Index) -> list[list[Any]]:
    """Rows of (search, regex, type, element): every term of a property value of a vertex or an edge, typed Vertex
    or Edge, and untyped for both."""
    names = vertex_names(graph)
    owners: list[tuple[str, dict[str, Any], Value]] = []
    for vid, _, props in graph.vertices:
        if vid in names and names[vid] in index.vertices:
            owners.append(("Vertex", props, Value("node", (index.vertices[names[vid]], (), ()))))
    for _, label, out_id, in_id, props in graph.edges:
        ident = index.edges.get(f"{names.get(out_id)}-{label}->{names.get(in_id)}")
        if ident is not None:
            owners.append(("Edge", props, Value("rel", (ident, "", ()))))
    found: set[tuple[str, str | None, Value]] = set()
    for kind, props, element in owners:
        for text in property_texts(props):
            for term in substrings(text):
                found.add((term, None, element))
                found.add((term, kind, element))
    ordered = sorted(found, key=lambda row: (row[0], row[1] or "", row[2].kind, row[2].payload[0]))
    return [[term, None, kind, element] for term, kind, element in ordered]


def degree_rows(graph: Graph, index: Index) -> list[list[Any]]:
    """Rows of (id, direction, degree): IN is the default, so a null direction gives the in-degree."""
    names = vertex_names(graph)
    out_degree: Counter[str] = Counter()
    in_degree: Counter[str] = Counter()
    for _, _, out_id, in_id, _ in graph.edges:
        if out_id in names:
            out_degree[names[out_id]] += 1
        if in_id in names:
            in_degree[names[in_id]] += 1
    rows: list[list[Any]] = []
    for name, ident in index.vertices.items():
        inbound, outbound = in_degree[name], out_degree[name]
        both = inbound + outbound
        rows += [[ident, None, inbound], [ident, "IN", inbound], [ident, "OUT", outbound], [ident, "BOTH", both]]
    return rows


def register_service(driver: Driver, signature: str, rows: list[list[Any]], index: Index) -> None:
    """A node or relationship cell is the cn_value the index read back; another cell is a plain scalar."""
    data = signature.encode("utf-8")
    flat = [value for row in rows for value in row]
    cells = (tck.CnValue * max(len(flat), 1))()
    keep = []
    for position, value in enumerate(flat):
        if isinstance(value, Value):
            cells[position], held = index.cells[(value.kind, value.payload[0])], None
        else:
            cells[position], held = tck.scalar_value(value)
        keep.append(held)
    definition = tck.CnTableProcedureDef(ctypes.sizeof(tck.CnTableProcedureDef), 0, data, len(data),
                                         ctypes.cast(cells, ctypes.POINTER(tck.CnValue)), len(rows))  # fmt: skip
    driver.call("cn_register_table_procedure", driver.db, ctypes.byref(definition), ctypes.byref(driver.error))
    del keep


def run_scenario(driver: Driver, scenario: Scenario) -> list[str]:
    graph = Graph()
    if scenario.graph is not None:
        load_graph(
            driver,
            scenario.graph,
            "@UserSuppliedEdgeIds" in scenario.tags,
            "@UserSuppliedVertexPropertyIds" in scenario.tags,
        )
        graph = load_graphson(DATA / GRAPHS[scenario.graph])
    if scenario.initializer:
        driver.run(CN_LANG_GREMLIN, scenario.initializer, {})
    index = driver.index()
    register_service(driver, SERVICE_SEARCH, search_rows(graph, index), index)
    register_service(driver, SERVICE_DEGREE, degree_rows(graph, index), index)
    params = {name: as_id_param(parse_value(text, index)) for name, text in scenario.params}
    traversal = scenario.traversal
    if "@DisallowNullPropertyValues" in scenario.tags:
        traversal = re.sub(r"^g\.", 'g.with("gremlin.tinkergraph.allowNullPropertyValues",false).', traversal.lstrip())
    # gremlin-python sets side effects on the source. Here they are withSideEffect() with the value written inline.
    for name, text in scenario.side_effects:
        literal = gremlin_literal(parse_value(text, index))
        traversal = re.sub(r"^g\.", lambda _: f'g.withSideEffect("{name}", {literal}).', traversal.lstrip())
    for name, text in scenario.params:
        literal = hidden_key_literal(text, index)
        if literal is not None:
            traversal = re.sub(rf"\b{re.escape(name)}\b", lambda _: literal, traversal)
    try:
        limit = 1 if scenario.action == "next" else None
        rows = driver.run(CN_LANG_GREMLIN, traversal, used_params(traversal, params), limit)
        values = [row[0] for row in rows]
        if scenario.action == "next" and values and values[0].kind in ("list", "path"):
            values = list(values[0].payload)
        elif scenario.action == "next" and scenario.expect != "tree" and values and values[0].kind == "map":
            # TinkerPop's test runner iterates over a map result as its entries.
            values = [Value("map", (entry,)) for entry in values[0].payload]
        outcome: dict[str, Any] = {"status": "ok", "rows": values}
    except EngineError as error:
        outcome = {"status": "error", "message": str(error)}
    problems = judge(scenario, outcome, index)
    for want, text in scenario.graph_counts:
        got = len(driver.run(CN_LANG_GREMLIN, text, used_params(text, params), values=False))
        if got != want:
            problems.append(f"graph count of {text}: expected {want}, got {got}")
    return problems


def child_main() -> int:
    request = json.load(sys.stdin)
    if sys.platform == "win32":
        ctypes.windll.kernel32.SetErrorMode(WINDOWS_ERROR_MODE)
        if os.environ.get("CN_SANITIZER_DLL_DIR"):
            os.add_dll_directory(os.environ["CN_SANITIZER_DLL_DIR"])
    try:
        lib = ctypes.CDLL(request["library"])
    except OSError as error:
        print(f"harness error: cannot load {request['library']}: {error}", file=sys.stderr)
        return EXIT_HARNESS
    feature = tck.parse_feature(Path(request["feature"]))
    scenario = scenarios(feature)[request["index"]]
    try:
        driver = Driver(lib)
        try:
            problems = run_scenario(driver, scenario)
        finally:
            driver.close()
    except OSError as error:
        print(f"crash in the library: {error}", file=sys.stderr)
        return EXIT_CRASH
    except (CaseError, EngineError) as failure:
        problems = [str(failure)]
    Path(request["out"]).write_text(json.dumps(problems), encoding="utf-8")
    return EXIT_OK


# Parent


def find_library() -> Path | None:
    return tck.find_library()


def run_child(path: Path, index: int, library: Path) -> list[str]:
    argv = [sys.executable, "-I", str(Path(__file__).resolve()), "--child"]
    with tempfile.TemporaryDirectory() as work:
        out = Path(work) / "problems.json"
        request = {"library": str(library), "feature": str(path), "index": index, "out": str(out)}
        try:
            done = subprocess.run(
                argv, input=json.dumps(request), capture_output=True, encoding="utf-8", errors="replace",
                check=False, timeout=CASE_TIMEOUT_S,
            )  # fmt: skip
        except subprocess.TimeoutExpired:
            return [f"timed out after {CASE_TIMEOUT_S} s"]
        if done.returncode == EXIT_HARNESS:
            raise HarnessError(done.stderr.strip())
        if done.returncode != EXIT_OK:
            return [f"child ended with code {done.returncode:#x}: {done.stderr.strip()[-300:]}"]
        return json.loads(out.read_text(encoding="utf-8")) if out.is_file() else ["no report written"]


def run_feature(path: Path, library: Path | None) -> int:
    feature = tck.parse_feature(path)
    failed = excluded = 0
    cases = scenarios(feature)
    for index, scenario in enumerate(cases):
        if scenario.excluded:
            excluded += 1
            print(f"SKIP {scenario.case_id} ({scenario.excluded})")
            continue
        problems = ["no constellation library is built"] if library is None else run_child(path, index, library)
        failed += bool(problems)
        print(f"{'FAIL' if problems else 'PASS'} {scenario.case_id}")
        for problem in problems:
            print(f"    {problem}")
    passed = len(cases) - failed - excluded
    print(f"{path.name}: {len(cases)} scenario(s), {passed} passed, {failed} failed, {excluded} skipped")
    return EXIT_FAILED if failed else EXIT_OK


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="TinkerPop Gremlin feature adapter")
    parser.add_argument("--count", action="store_true", help="check the pinned counts")
    parser.add_argument("--list", action="store_true", help="after the count check, print path|scenarios per file")
    parser.add_argument("--excluded", action="store_true", help="list the scenarios excluded by tag")
    parser.add_argument("--feature", type=Path, help="run one feature file")
    parser.add_argument("--child", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    try:
        if args.child:
            return child_main()
        if args.count or args.list or args.excluded:
            features = discover()
            files, total = check_counts(features)
            if args.count:
                print(f"TinkerPop files {files}, scenarios {total}")
            for feature in features:
                if args.list:
                    print(f"{feature.path.as_posix()}|{len(feature.definitions)}")
                for scenario in scenarios(feature) if args.excluded else ():
                    if scenario.excluded:
                        print(f"{scenario.case_id}\t{scenario.excluded}")
            return EXIT_OK
        if args.feature:
            return run_feature(args.feature, find_library())
    except HarnessError as error:
        print(f"harness error: {error}", file=sys.stderr)
        return EXIT_HARNESS
    parser.print_usage()
    return EXIT_HARNESS


if __name__ == "__main__":
    sys.exit(main())
