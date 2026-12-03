"""Gherkin adapter for the openCypher TCK: reads the unmodified feature files, expands them into cases, runs each
case in a child process through the C API and judges it by the TCK README's rules.

Usage: tck.py --count                 check the pinned file, definition and case counts
       tck.py --feature <path>        run every case of one feature file (one ctest each)
"""

import argparse
import ctypes
import json
import os
import re
import subprocess
import sys
import tempfile
from collections.abc import Iterator, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

HARNESS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HARNESS))

import check  # noqa: E402 - the harness directory is added above
from check import Result, Value  # noqa: E402

ROOT = HARNESS.parents[1]
TCK_ROOT = ROOT / "refs" / "openCypher" / "tck"
FEATURES = TCK_ROOT / "features"
PIN_FILES, PIN_DEFINITIONS, PIN_CASES = 220, 1615, 3897
CASE_TIMEOUT_S = 60
EXIT_OK, EXIT_FAILED, EXIT_HARNESS, EXIT_CRASH = 0, 1, 2, 3
CN_LANG_OPENCYPHER = 1
CN_OK, CN_EOF = 0, 1
PHASES = {1: "compile time", 2: "runtime"}
SIDE_EFFECTS = (
    "+nodes",
    "-nodes",
    "+relationships",
    "-relationships",
    "+labels",
    "-labels",
    "+properties",
    "-properties",
)
# SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX: a missing DLL or a crash never opens a
# dialog; the error mode is inherited by every process the child starts.
WINDOWS_ERROR_MODE = 0x0001 | 0x0002 | 0x8000
STEP = re.compile(r"(Given|When|Then|And|But) (.*)")
ERROR_STEP = re.compile(r"an? (\w+) should be raised at (compile time|runtime|any time): (\S+)")
RESULT_STEP = re.compile(r"the result should be(?:, (in any order|in order))?( \(ignoring element order for lists\))?:")
PROCEDURE_STEP = re.compile(r"there exists a procedure ([\w.]+)\(([^)]*)\) :: \(([^)]*)\)\s*:")
REQUIRED_EXPORTS = (
    "cn_open",
    "cn_close",
    "cn_connect",
    "cn_prepare",
    "cn_execute",
    "cn_result_next",
    "cn_result_column_count",
    "cn_result_column_name",
    "cn_result_close",
    "cn_error_phase",
    "cn_error_language_code",
    "cn_error_message",
)


class HarnessError(Exception):
    """The run cannot proceed: a feature file, the counts or the library is unusable."""


class CaseError(Exception):
    """The case cannot pass; the message says why."""


# Gherkin


@dataclass(slots=True)
class Step:
    keyword: str
    text: str
    doc: str | None = None
    table: list[list[str]] = field(default_factory=list)


@dataclass(slots=True)
class Definition:
    name: str
    line: int
    steps: list[Step]
    examples: list[list[list[str]]]  # each Examples block: header row, then rows
    outline: bool
    tags: tuple[str, ...]


@dataclass(frozen=True, slots=True)
class Feature:
    path: Path
    name: str
    definitions: tuple[Definition, ...]


def split_cells(line: str) -> list[str]:
    """The cells of a table row, with Gherkin's escapes \\|, \\\\ and \\n resolved."""
    cells, cell, index = [], [], line.index("|") + 1
    while index < len(line):
        char = line[index]
        if char == "\\" and index + 1 < len(line) and line[index + 1] in "|\\n":
            nxt = line[index + 1]
            cell.append("\n" if nxt == "n" else nxt)
            index += 2
            continue
        if char == "|":
            cells.append("".join(cell).strip())
            cell = []
        else:
            cell.append(char)
        index += 1
    return cells


class _FeatureReader:
    """Gherkin as the TCK uses it: Feature, Background, Scenario, Scenario Outline with Examples, tags, steps with
    doc strings and tables."""

    def __init__(self, path: Path) -> None:
        self.path, self.lines, self.index = path, path.read_text(encoding="utf-8").splitlines(), 0
        self.name, self.background, self.definitions = "", [], []
        self.tags: tuple[str, ...] = ()
        self.steps: list[Step] = self.background
        self.table: list[list[str]] | None = None

    def fail(self, what: str) -> HarnessError:
        return HarnessError(f"{self.path}:{self.index}: {what}")

    def read(self) -> Feature:
        while self.index < len(self.lines):
            raw = self.lines[self.index]
            text = raw.strip()
            self.index += 1
            if not text or text.startswith("#"):
                continue
            if text.startswith('"""'):
                self.doc(len(raw) - len(raw.lstrip()))
            elif text.startswith("|"):
                if self.table is None:
                    raise self.fail("table without a step or Examples")
                self.table.append(split_cells(text))
            elif text.startswith("@"):
                self.tags = tuple(text.split())
            else:
                self.keyword(text)
        for definition in self.definitions:
            definition.steps[:0] = [Step(s.keyword, s.text, s.doc, s.table) for s in self.background]
        return Feature(self.path, self.name, tuple(self.definitions))

    def doc(self, indent: int) -> None:
        body = []
        while self.index < len(self.lines) and self.lines[self.index].strip() != '"""':
            line = self.lines[self.index]
            body.append(line[indent:] if line[:indent].isspace() else line.lstrip())
            self.index += 1
        if self.index == len(self.lines) or not self.steps:
            raise self.fail("doc string without a step or its end")
        self.index += 1
        self.steps[-1].doc = "\n".join(body)

    def keyword(self, text: str) -> None:
        keyword, _, rest = text.partition(":")
        if keyword == "Feature":
            self.name = rest.strip()
        elif keyword == "Background":
            self.steps, self.table = self.background, None
        elif keyword in ("Scenario", "Scenario Outline"):
            definition = Definition(rest.strip(), self.index, [], [], keyword == "Scenario Outline", self.tags)
            self.definitions.append(definition)
            self.steps, self.tags, self.table = definition.steps, (), None
        elif keyword == "Examples":
            if not self.definitions or not self.definitions[-1].outline:
                raise self.fail("Examples outside a Scenario Outline")
            self.definitions[-1].examples.append([])
            self.table = self.definitions[-1].examples[-1]
        else:
            match = STEP.fullmatch(text)
            if match is None:
                raise self.fail(f"unknown line {text!r}")
            self.steps.append(Step(match.group(1), match.group(2)))
            self.table = self.steps[-1].table


def parse_feature(path: Path) -> Feature:
    return _FeatureReader(path).read()


# Cases


@dataclass(slots=True)
class Expectation:
    kind: str  # "rows", "empty" or "error"
    order: str = "bag"
    unordered_lists: bool = False
    columns: tuple[str, ...] = ()
    rows: tuple[tuple[Value, ...], ...] = ()
    error: tuple[str, str, str] | None = None  # type, phase, detail


@dataclass(slots=True)
class Case:
    case_id: str
    feature: str
    tags: tuple[str, ...]
    setup: list[str] = field(default_factory=list)
    procedures: list[dict[str, Any]] = field(default_factory=list)
    params: dict[str, Any] = field(default_factory=dict)
    query: str = ""
    controls: list[tuple[str, Expectation]] = field(default_factory=list)
    expect: Expectation | None = None
    side_effects: dict[str, int] | None = None


def substitute(text: str | None, values: dict[str, str]) -> str | None:
    if text is None:
        return None
    for key, value in values.items():
        text = text.replace(f"<{key}>", value)
    return text


def expand(feature: Feature) -> Iterator[Case]:
    """One case per Scenario, and one per Examples row of a Scenario Outline."""
    for definition in feature.definitions:
        if not definition.outline:
            yield build_case(feature, definition, definition.steps, definition.name)
            continue
        number = 0
        for block in definition.examples:
            header = block[0]
            for row in block[1:]:
                number += 1
                values = dict(zip(header, row, strict=True))
                steps = [
                    Step(
                        s.keyword,
                        substitute(s.text, values),
                        substitute(s.doc, values),
                        [[substitute(cell, values) for cell in line] for line in s.table],
                    )
                    for s in definition.steps
                ]
                yield build_case(feature, definition, steps, f"{definition.name} #{number}")


def graph_setup(name: str) -> list[str]:
    path = TCK_ROOT / "graphs" / name / f"{name}.cypher"
    if not path.is_file():
        raise HarnessError(f"named graph {name!r} not found at {path}")
    return [path.read_text(encoding="utf-8")]


def setup_step(case: Case, step: Step) -> bool:
    """Applies a Given step or a setup And step; false when the step is not one."""
    text = step.text
    if text in ("an empty graph", "any graph"):
        return True
    if text.startswith("the ") and text.endswith(" graph"):
        case.setup += graph_setup(text[4:-6])
    elif text == "having executed:":
        case.setup.append(step.doc or "")
    elif text == "parameters are:":
        case.params = {row[0]: parse_value(row[1]) for row in step.table}
    elif (match := PROCEDURE_STEP.fullmatch(text)) is not None:
        case.procedures.append(procedure(match, step.table))
    else:
        return False
    return True


def build_case(feature: Feature, definition: Definition, steps: list[Step], name: str) -> Case:
    case = Case(f"{feature.name}: {name}", feature.path.name, definition.tags)
    where = f"{feature.path}:{definition.line}"
    pending_control: str | None = None
    for step in steps:
        text = step.text
        if setup_step(case, step):
            continue
        if text == "executing query:":
            case.query = step.doc or ""
        elif text == "executing control query:":
            pending_control = step.doc or ""
        elif text == "no side effects":
            case.side_effects = dict.fromkeys(SIDE_EFFECTS, 0)
        elif text == "the side effects should be:":
            case.side_effects = dict.fromkeys(SIDE_EFFECTS, 0) | {row[0]: int(row[1]) for row in step.table}
        elif pending_control is not None:
            case.controls.append((pending_control, parse_expectation(text, step.table, where)))
            pending_control = None
        else:
            case.expect = parse_expectation(text, step.table, where)
    if not case.query or case.expect is None:
        raise HarnessError(f"{where}: a case needs a query and an expected outcome")
    return case


def parse_expectation(text: str, table: list[list[str]], where: str) -> Expectation:
    if text == "the result should be empty":
        return Expectation("empty")
    if (match := ERROR_STEP.fullmatch(text)) is not None:
        return Expectation("error", error=(match.group(1), match.group(2), match.group(3)))
    if (match := RESULT_STEP.fullmatch(text)) is not None:
        header = tuple(table[0]) if table else ()
        return Expectation(
            "rows",
            order="ordered" if match.group(1) == "in order" else "bag",
            unordered_lists=match.group(2) is not None,
            columns=header,
            rows=tuple(tuple(parse_value(cell) for cell in row) for row in table[1:]),
        )
    raise HarnessError(f"{where}: unknown step {text!r}")


def procedure(match: re.Match[str], table: list[list[str]]) -> dict[str, Any]:
    def fields(text: str) -> list[tuple[str, str]]:
        return [tuple(part.split("::")[i].strip() for i in (0, 1)) for part in text.split(",") if part.strip()]

    inputs, outputs = fields(match.group(2)), fields(match.group(3))
    header = table[0] if table and table[0] != [] else []
    rows = [[parse_value(cell) for cell in row] for row in table[1:]]
    return {"name": match.group(1), "inputs": inputs, "outputs": outputs, "columns": header, "rows": rows}


# TCK values: null, booleans, integers, floats (NaN, Inf), strings, lists, maps, nodes, relationships and paths.


class _ValueParser:
    def __init__(self, text: str) -> None:
        self.text, self.pos = text, 0

    def fail(self, what: str) -> HarnessError:
        return HarnessError(f"TCK value {self.text!r}: {what} at {self.pos}")

    def skip(self) -> None:
        while self.pos < len(self.text) and self.text[self.pos].isspace():
            self.pos += 1

    def peek(self, token: str) -> bool:
        self.skip()
        return self.text.startswith(token, self.pos)

    def take(self, token: str) -> None:
        if not self.peek(token):
            raise self.fail(f"expected {token!r}")
        self.pos += len(token)

    def name(self) -> str:
        self.skip()
        if self.peek("`"):
            end = self.text.index("`", self.pos + 1)
            word, self.pos = self.text[self.pos + 1 : end], end + 1
            return word
        match = re.compile(r"[A-Za-z_][A-Za-z0-9_]*").match(self.text, self.pos)
        if match is None:
            raise self.fail("expected a name")
        self.pos = match.end()
        return match.group()

    def entries(self, close: str) -> tuple[tuple[str, Value], ...]:
        pairs: list[tuple[str, Value]] = []
        while not self.peek(close):
            if pairs:
                self.take(",")
            key = self.name()
            self.take(":")
            pairs.append((key, self.value()))
        self.take(close)
        if len({key for key, _ in pairs}) != len(pairs):
            raise self.fail("duplicate key")
        return tuple(sorted(pairs))

    def node(self) -> Value:
        self.take("(")
        labels = []
        while self.peek(":"):
            self.take(":")
            labels.append(self.name())
        props: tuple[tuple[str, Value], ...] = ()
        if self.peek("{"):
            self.take("{")
            props = self.entries("}")
        self.take(")")
        return Value("node", (0, tuple(sorted(labels)), props))

    def relationship(self, ident: int) -> Value:
        self.take("[")
        self.take(":")
        rel_type = self.name()
        props: tuple[tuple[str, Value], ...] = ()
        if self.peek("{"):
            self.take("{")
            props = self.entries("}")
        self.take("]")
        return Value("rel", (ident, rel_type, props))

    def path(self) -> Value:
        self.take("<")
        steps = [self.node()]
        while not self.peek(">"):
            backward = self.peek("<-")
            self.take("<-" if backward else "-")
            rel = self.relationship(-1 if backward else 1)
            self.take("-" if backward else "->")
            steps += [rel, self.node()]
        self.take(">")
        return Value("path", tuple(steps))

    def string(self) -> Value:
        quote = self.text[self.pos]
        self.pos += 1
        out = []
        escapes = {"\\": "\\", "'": "'", '"': '"', "n": "\n", "t": "\t", "b": "\b", "f": "\f", "r": "\r"}
        while self.pos < len(self.text) and self.text[self.pos] != quote:
            char = self.text[self.pos]
            if char == "\\":
                nxt = self.text[self.pos + 1 : self.pos + 2]
                if nxt == "u":
                    out.append(chr(int(self.text[self.pos + 2 : self.pos + 6], 16)))
                    self.pos += 6
                    continue
                if nxt not in escapes:
                    raise self.fail("unknown escape")
                out.append(escapes[nxt])
                self.pos += 2
                continue
            out.append(char)
            self.pos += 1
        self.take(quote)
        return Value("string", "".join(out))

    def number(self) -> Value:
        match = re.compile(r"-?(?:Inf(?:inity)?|NaN|\d+(\.\d*)?([eE][-+]?\d+)?|\.\d+([eE][-+]?\d+)?)").match(
            self.text, self.pos
        )
        if match is None:
            raise self.fail("expected a value")
        self.pos = match.end()
        word = match.group()
        if "Inf" in word:
            return Value("float", float("-inf") if word.startswith("-") else float("inf"))
        if "NaN" in word:
            return Value("float", float("nan"))
        if any(char in word for char in ".eE"):
            number = float(word)
            return Value("float", 0.0 if number == 0 else number)
        return Value("int", int(word))

    def list_or_relationship(self) -> Value:
        if re.compile(r"\[\s*:").match(self.text, self.pos):
            return self.relationship(0)
        self.take("[")
        items: list[Value] = []
        while not self.peek("]"):
            if items:
                self.take(",")
            items.append(self.value())
        self.take("]")
        return Value("list", tuple(items))

    def map(self) -> Value:
        self.take("{")
        return Value("map", self.entries("}"))

    def value(self) -> Value:
        self.skip()
        for word, result in (("null", check.NULL), ("true", Value("bool", True)), ("false", Value("bool", False))):
            if self.text.startswith(word, self.pos):
                self.pos += len(word)
                return result
        if self.pos == len(self.text):
            raise self.fail("expected a value")
        by_first = {
            "'": self.string,
            '"': self.string,
            "[": self.list_or_relationship,
            "{": self.map,
            "(": self.node,
            "<": self.path,
        }
        return by_first.get(self.text[self.pos], self.number)()


def parse_value(text: str) -> Value:
    parser = _ValueParser(text)
    value = parser.value()
    parser.skip()
    if parser.pos != len(text):
        raise parser.fail("trailing text")
    return value


# Judging


def actual_value(obj: Any) -> Value:
    """An engine value from the child's JSON, with identities dropped as the TCK compares: nodes and relationships
    by labels, type and properties; a path relationship keeps only its direction (+1 forward, -1 backward)."""
    value = check.value_from_json(obj)
    return _strip_ids(value)


def _strip_ids(value: Value) -> Value:
    match value.kind:
        case "node":
            return Value("node", (0, *value.payload[1:]))
        case "rel":
            return Value("rel", (0, *value.payload[1:]))
        case "list":
            return Value("list", tuple(_strip_ids(item) for item in value.payload))
        case "map":
            return Value("map", tuple((key, _strip_ids(item)) for key, item in value.payload))
        case "path":
            # The child gives each path relationship id +1 or -1 for its direction already.
            return Value("path", tuple(_strip_ids(item) if item.kind == "node" else item for item in value.payload))
        case _:
            return value


def judge_one(expect: Expectation, outcome: dict[str, Any]) -> list[str]:
    if expect.kind == "error":
        if outcome["status"] != "error":
            return [f"expected {expect.error[0]} at {expect.error[1]}, got a result"]
        want_type, want_phase, want_detail = expect.error
        got = outcome["error"]
        got_type, _, got_detail = got.get("language_code", "").partition(".")
        problems = []
        if got_type != want_type:
            problems.append(f"error type: expected {want_type}, got {got_type or 'none'} ({got.get('message', '')})")
        if want_phase != "any time" and got.get("phase") != want_phase:
            problems.append(f"error phase: expected {want_phase}, got {got.get('phase')}")
        if want_detail not in ("*", got_detail):
            problems.append(f"error detail: expected {want_detail}, got {got_detail or 'none'}")
        return problems
    if outcome["status"] != "ok":
        error = outcome["error"]
        return [f"unexpected error {error.get('language_code') or error.get('code')}: {error.get('message', '')}"]
    rows = [tuple(actual_value(cell) for cell in row) for row in outcome["rows"]]
    if expect.kind == "empty":
        return [] if not rows else [f"expected no rows, got {len(rows)}"]
    expected = Result("ok", expect.columns, expect.rows, expect.order)
    actual = Result("ok", tuple(outcome["columns"]), rows, expect.order)
    return check.check_result(expected, actual, unordered_lists=expect.unordered_lists)


def side_effects(before: dict[str, Any], after: dict[str, Any]) -> dict[str, int]:
    """The eight net counters from two graph snapshots, as the TCK computes them: entities by identity, label names
    present in the graph, and properties as (entity, key, value) triples, so a changed value counts +1 and -1."""

    def ids(snapshot: dict[str, Any], kind: str) -> set[int]:
        return {entity[0] for entity in snapshot[kind]}

    def labels(snapshot: dict[str, Any]) -> set[str]:
        return {label for node in snapshot["nodes"] for label in node[1]}

    def properties(snapshot: dict[str, Any]) -> set[tuple[str, int, str, str]]:
        return {
            (kind, entity[0], key, check.row_key((check.value_from_json(value),)))
            for kind in ("nodes", "relationships")
            for entity in snapshot[kind]
            for key, value in entity[2]
        }

    counts = {}
    for name, extract in (
        ("nodes", lambda s: ids(s, "nodes")),
        ("relationships", lambda s: ids(s, "relationships")),
        ("labels", labels),
        ("properties", properties),
    ):
        old, new = extract(before), extract(after)
        counts[f"+{name}"], counts[f"-{name}"] = len(new - old), len(old - new)
    return counts


def judge(case: Case, report: dict[str, Any]) -> list[str]:
    problems = judge_one(case.expect, report["query"])
    for (_, expect), outcome in zip(case.controls, report["controls"], strict=True):
        problems += [f"control query: {problem}" for problem in judge_one(expect, outcome)]
    if case.side_effects is not None:
        got = side_effects(report["before"], report["after"])
        problems += [
            f"side effect {name}: expected {want}, got {got[name]}"
            for name, want in case.side_effects.items()
            if got[name] != want
        ]
    return problems


# Child: one case, one fresh in-memory database, through the C API.


def child_prepare_process(sanitizer_dir: str | None) -> None:
    """Before any library load: no dialog on a missing DLL or a crash, and the sanitizer runtime reachable, which
    PATH no longer provides to ctypes since Python 3.8."""
    if sys.platform == "win32":
        ctypes.windll.kernel32.SetErrorMode(WINDOWS_ERROR_MODE)
        if sanitizer_dir:
            os.add_dll_directory(sanitizer_dir)


class Driver:
    """The C API of 20-c-api.md through ctypes."""

    def __init__(self, lib: ctypes.CDLL) -> None:
        self.lib = lib
        if not hasattr(self.lib, "cn_abi_version"):
            raise CaseError("the library lacks cn_abi_version")
        self.lib.cn_abi_version.restype = ctypes.c_uint32
        if self.lib.cn_abi_version() == 0:
            raise CaseError("the library reports ABI version 0")
        missing = [name for name in REQUIRED_EXPORTS if not hasattr(self.lib, name)]
        if missing:
            raise CaseError(f"the library lacks the C API: {', '.join(missing)}")

    def run_case(self, request: dict[str, Any]) -> dict[str, Any]:
        # The value reader, parameter binding and table procedures need the cn_value and cn_table_procedure_def
        # layouts, which 11-values-api.md and 20-c-api.md have not frozen yet.
        raise CaseError(f"the C API value layouts are not frozen; {len(request['setup'])} setup statement(s) unrun")


def child_main() -> int:
    request = json.load(sys.stdin)
    child_prepare_process(os.environ.get("CN_SANITIZER_DLL_DIR"))
    try:
        lib = ctypes.CDLL(request["library"])
    except OSError as error:
        print(f"harness error: cannot load {request['library']}: {error}", file=sys.stderr)
        return EXIT_HARNESS
    try:
        report = Driver(lib).run_case(request)
    except OSError as error:
        # On Windows ctypes turns a trap or access violation inside the library into OSError; the process state is
        # no longer trusted, so the case ends as a crash.
        print(f"crash in the library: {error}", file=sys.stderr)
        return EXIT_CRASH
    except CaseError as failure:
        report = {"failure": str(failure)}
    Path(request["out"]).write_text(json.dumps(report), encoding="utf-8")
    return EXIT_OK


# Parent


def discover(root: Path = FEATURES) -> list[Feature]:
    return [parse_feature(path) for path in sorted(root.rglob("*.feature"))]


def check_counts(features: Sequence[Feature]) -> tuple[int, int, int]:
    """Fails the run before any case executes when the suite is not the pinned one."""
    files = len(features)
    definitions = sum(len(feature.definitions) for feature in features)
    cases = sum(1 for feature in features for _ in expand(feature))
    if (files, definitions, cases) != (PIN_FILES, PIN_DEFINITIONS, PIN_CASES):
        raise HarnessError(
            f"TCK counts {files}/{definitions}/{cases}, pinned {PIN_FILES}/{PIN_DEFINITIONS}/{PIN_CASES}"
        )
    return files, definitions, cases


def find_library() -> Path | None:
    explicit = os.environ.get("CN_LIBRARY")
    if explicit:
        return Path(explicit)
    found = sorted((ROOT / "out").rglob("constellation.dll")) + sorted((ROOT / "out").rglob("libconstellation.so"))
    return found[0] if found else None


def run_case(case: Case, library: Path, command: Sequence[str] | None = None) -> list[str]:
    """Problems of one case run in a child; a crash or a timeout is a failure of the case, a load failure stops
    the run."""
    argv = list(command) if command else [sys.executable, "-I", str(Path(__file__).resolve()), "--child"]
    with tempfile.TemporaryDirectory() as work:
        out = Path(work) / "report.json"
        request = {
            "library": str(library),
            "out": str(out),
            "setup": case.setup,
            "procedures": [{**p, "rows": [[v.to_json() for v in row] for row in p["rows"]]} for p in case.procedures],
            "params": {name: value.to_json() for name, value in case.params.items()},
            "query": case.query,
            "controls": [text for text, _ in case.controls],
            "language": CN_LANG_OPENCYPHER,
        }
        try:
            done = subprocess.run(  # noqa: S603 - argv is built here; no shell
                argv,
                input=json.dumps(request),
                capture_output=True,
                encoding="utf-8",
                errors="replace",
                check=False,
                timeout=CASE_TIMEOUT_S,
            )
        except subprocess.TimeoutExpired:
            return [f"timed out after {CASE_TIMEOUT_S} s"]
        if done.returncode == EXIT_HARNESS:
            raise HarnessError(done.stderr.strip())
        if done.returncode != EXIT_OK:
            return [f"child ended with code {done.returncode:#x}: {done.stderr.strip()[-300:]}"]
        report = json.loads(out.read_text(encoding="utf-8")) if out.is_file() else {"failure": "no report written"}
    if "failure" in report:
        return [report["failure"]]
    return judge(case, report)


def run_feature(path: Path, library: Path | None) -> int:
    feature = parse_feature(path)
    cases = list(expand(feature))
    failed = 0
    for case in cases:
        problems = ["no constellation library is built"] if library is None else run_case(case, library)
        failed += bool(problems)
        print(f"{'FAIL' if problems else 'PASS'} {case.case_id}")
        for problem in problems:
            print(f"    {problem}")
    print(f"{path.name}: {len(cases)} case(s), {len(cases) - failed} passed, {failed} failed")
    return EXIT_FAILED if failed else EXIT_OK


# Compile-time details a parser alone must raise; the other compile-time errors may come from the binder.
SYNTAX_DETAILS = frozenset(
    {"UnexpectedSyntax", "InvalidUnicodeLiteral", "InvalidUnicodeCharacter", "InvalidNumberLiteral"}
)


def corpus_lines(features: Sequence[Feature]) -> Iterator[str]:
    """kind TAB case TAB statement TAB error, one per distinct statement; kind accept, reject or any; error the
    expected compile-time error as Type.Detail, ~Type.Detail for an error that may come at compile time or at run time,
    else -."""

    def escape(text: str) -> str:
        return text.replace("\\", "\\\\").replace("\n", "\\n").replace("\r", "\\r").replace("\t", "\\t")

    seen: set[str] = set()
    for feature in features:
        for case in expand(feature):
            expect = case.expect
            kind, error = "accept", "-"
            if expect is not None and expect.kind == "error" and expect.error is not None:
                kind = "any"
                if expect.error[1] == "any time":
                    error = f"~{expect.error[0]}.{expect.error[2]}"
                if expect.error[1] == "compile time":
                    error = f"{expect.error[0]}.{expect.error[2]}"
                    if expect.error[0] == "SyntaxError" and expect.error[2] in SYNTAX_DETAILS:
                        kind = "reject"
            statements = [(kind, case.query, error)] + [("accept", text, "-") for text in case.setup]
            statements += [("accept", text, "-") for text, _ in case.controls]
            for statement_kind, text, statement_error in statements:
                if text in seen:
                    continue
                seen.add(text)
                yield f"{statement_kind}\t{escape(case.case_id)}\t{escape(text)}\t{statement_error}"


def report(args: argparse.Namespace) -> None:
    """--count, --list and --corpus: facts about the suite itself."""
    features = discover()
    files, definitions, cases = check_counts(features)
    if args.count:
        print(f"TCK files {files}, definitions {definitions}, cases {cases}")
    if args.list:
        for feature in features:
            print(f"{feature.path.as_posix()}|{sum(1 for _ in expand(feature))}")
    if args.corpus:
        args.corpus.write_text("\n".join(corpus_lines(features)) + "\n", encoding="utf-8")


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="openCypher TCK adapter")
    parser.add_argument("--count", action="store_true", help="check the pinned counts")
    parser.add_argument("--list", action="store_true", help="after the count check, print path|cases per feature")
    parser.add_argument("--corpus", type=Path, help="write every TCK statement with what a parser must do")
    parser.add_argument("--feature", type=Path, help="run one feature file")
    parser.add_argument("--child", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    try:
        if args.child:
            return child_main()
        if args.count or args.list or args.corpus:
            report(args)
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
