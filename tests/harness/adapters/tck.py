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
import struct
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
CN_TYPE_NULL, CN_TYPE_BOOL, CN_TYPE_INT64, CN_TYPE_FLOAT64, CN_TYPE_STRING = 1, 2, 3, 4, 6
CN_TYPE_NODE, CN_TYPE_JSON = 16, 25
JAVA_ZERO_SECONDS = re.compile(r"((?:^|T)\d{2}:\d{2}):00(?![.\d])")
CN_VALUE_LARGE, CN_TEXT_PLAIN = 1, 1
CN_PART_LABELS, CN_PART_PROPERTIES = 1, 2
(
    CN_VE_SCALAR,
    CN_VE_LARGE_SCALAR,
    CN_VE_LIST_BEGIN,
    CN_VE_LIST_END,
    CN_VE_MAP_BEGIN,
    CN_VE_MAP_KEY,
    CN_VE_MAP_END,
    CN_VE_PATH_BEGIN,
    CN_VE_PATH_NODE,
    CN_VE_PATH_REL,
    CN_VE_PATH_END,
    CN_VE_END,
) = range(1, 13)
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
# dialog. Every process that the child starts inherits the error mode.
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
            # The child already gives each relationship id in a path +1 or -1 for its direction.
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


class CnValue(ctypes.Structure):
    _fields_ = (("type", ctypes.c_uint32), ("flags", ctypes.c_uint32), ("raw", ctypes.c_uint8 * 40))


class CnTableProcedureDef(ctypes.Structure):
    _fields_ = (
        ("struct_size", ctypes.c_uint32),
        ("pad", ctypes.c_uint32),
        ("signature", ctypes.c_char_p),
        ("signature_len", ctypes.c_uint64),
        ("cells", ctypes.POINTER(CnValue)),
        ("rows", ctypes.c_uint64),
    )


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

        self._declare()
        self.db = ctypes.c_uint64(0)
        self.conn = ctypes.c_uint64(0)

    def _declare(self) -> None:
        handle, out, error = ctypes.c_uint64, ctypes.POINTER(ctypes.c_uint64), ctypes.c_void_p
        signatures = {
            "cn_open": (ctypes.c_char_p, ctypes.c_uint64, ctypes.c_void_p, out, error),
            "cn_close": (handle,),
            "cn_connect": (handle, out, error),
            "cn_disconnect": (handle,),
            "cn_prepare": (handle, ctypes.c_uint32, ctypes.c_char_p, ctypes.c_uint64, ctypes.c_uint32, out, error),
            "cn_stmt_close": (handle,),
            "cn_bind_value": (handle, ctypes.c_char_p, ctypes.c_uint64, ctypes.POINTER(CnValue)),
            "cn_bind_text": (
                handle,
                ctypes.c_char_p,
                ctypes.c_uint64,
                ctypes.c_uint32,
                ctypes.c_char_p,
                ctypes.c_uint64,
                error,
            ),
            "cn_execute": (handle, out, error),
            "cn_result_column_count": (handle, ctypes.POINTER(ctypes.c_uint32)),
            "cn_result_column_name": (
                handle,
                ctypes.c_uint32,
                ctypes.c_uint64,
                ctypes.c_char_p,
                ctypes.c_uint32,
                ctypes.POINTER(ctypes.c_uint32),
            ),
            "cn_result_next": (handle, out, error),
            "cn_result_close": (handle,),
            "cn_batch_rows": (handle, ctypes.POINTER(ctypes.c_uint32)),
            "cn_batch_release": (handle,),
            "cn_value_reader_open": (handle, ctypes.c_uint32, ctypes.c_uint32, out, error),
            "cn_value_reader_next": (handle, ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(CnValue), error),
            "cn_value_reader_lob": (handle, out),
            "cn_value_reader_close": (handle,),
            "cn_element_open": (
                handle,
                ctypes.POINTER(CnValue),
                ctypes.c_uint32,
                ctypes.c_char_p,
                ctypes.c_uint64,
                out,
                error,
            ),
            "cn_lob_size": (handle, out),
            "cn_lob_read": (
                handle,
                ctypes.c_uint64,
                ctypes.c_void_p,
                ctypes.c_uint32,
                ctypes.POINTER(ctypes.c_uint32),
                error,
            ),
            "cn_lob_close": (handle,),
            "cn_value_text": (
                ctypes.POINTER(CnValue),
                ctypes.c_uint32,
                ctypes.c_uint64,
                ctypes.c_char_p,
                ctypes.c_uint32,
                ctypes.POINTER(ctypes.c_uint32),
                ctypes.POINTER(ctypes.c_uint8),
            ),
            "cn_register_table_procedure": (handle, ctypes.POINTER(CnTableProcedureDef), error),
            "cn_error_phase": (error,),
            "cn_error_code": (error,),
            "cn_error_message": (error,),
            "cn_error_language_code": (error,),
        }
        for name, argtypes in signatures.items():
            function = getattr(self.lib, name)
            function.argtypes = argtypes
            function.restype = ctypes.c_uint32
        self.lib.cn_error_message.restype = ctypes.c_char_p
        self.lib.cn_error_language_code.restype = ctypes.c_char_p

    # Errors and statements

    def _failure(self, error: ctypes.Array[ctypes.c_uint64], status: int) -> dict[str, Any]:
        message = (self.lib.cn_error_message(error) or b"").decode("utf-8", "replace")
        code = (self.lib.cn_error_language_code(error) or b"").decode("utf-8", "replace")
        phase = PHASES.get(self.lib.cn_error_phase(error), "unknown")
        return {"status": "error", "error": {"code": status, "language_code": code, "phase": phase, "message": message}}

    def run(self, text: str, params: dict[str, Any] | None = None, lang: int = CN_LANG_OPENCYPHER) -> dict[str, Any]:
        """One statement in autocommit: its columns and rows as JSON values, or its error."""
        error = (ctypes.c_uint64 * 99)()
        stmt = ctypes.c_uint64(0)
        data = text.encode("utf-8")
        status = self.lib.cn_prepare(self.conn, lang, data, len(data), 0, ctypes.byref(stmt), error)
        if status != CN_OK:
            return self._failure(error, status)
        try:
            for name, value in (params or {}).items():
                status = self._bind(stmt, name, value, error)
                if status != CN_OK:
                    return self._failure(error, status)
            result = ctypes.c_uint64(0)
            status = self.lib.cn_execute(stmt, ctypes.byref(result), error)
            if status != CN_OK:
                return self._failure(error, status)
            try:
                return self._drain(result, error)
            finally:
                self.lib.cn_result_close(result)
        finally:
            self.lib.cn_stmt_close(stmt)

    def _bind(self, stmt: ctypes.c_uint64, name: str, value: Any, error: ctypes.Array[ctypes.c_uint64]) -> int:
        key = name.encode("utf-8")
        plain = plain_json(value)
        if isinstance(plain, (list, dict)):
            text = json.dumps(plain).encode("utf-8")
            return self.lib.cn_bind_text(stmt, key, len(key), CN_TYPE_JSON, text, len(text), error)
        cell, keep = scalar_value(plain)
        status = self.lib.cn_bind_value(stmt, key, len(key), ctypes.byref(cell))
        del keep
        return status

    def _drain(self, result: ctypes.c_uint64, error: ctypes.Array[ctypes.c_uint64]) -> dict[str, Any]:
        count = ctypes.c_uint32(0)
        self.lib.cn_result_column_count(result, ctypes.byref(count))
        columns = []
        buf, got = ctypes.create_string_buffer(256), ctypes.c_uint32(0)
        for index in range(count.value):
            name = b""
            while self.lib.cn_result_column_name(result, index, len(name), buf, len(buf), ctypes.byref(got)) == CN_OK:
                name += buf.raw[: got.value]
                if got.value < len(buf):
                    break
            columns.append(name.decode("utf-8", "replace"))
        rows: list[list[Any]] = []
        while True:
            batch = ctypes.c_uint64(0)
            status = self.lib.cn_result_next(result, ctypes.byref(batch), error)
            if status == CN_EOF:
                break
            if status != CN_OK:
                return self._failure(error, status)
            try:
                n = ctypes.c_uint32(0)
                self.lib.cn_batch_rows(batch, ctypes.byref(n))
                for row in range(n.value):
                    rows.append([self._cell(batch, col, row) for col in range(count.value)])
            finally:
                self.lib.cn_batch_release(batch)
        return {"status": "ok", "columns": columns, "rows": rows}

    # Values

    def _reader(self, reader: ctypes.c_uint64, batch: ctypes.c_uint64) -> Any:
        error = (ctypes.c_uint64 * 99)()
        event, cell = ctypes.c_uint32(0), CnValue()
        stack: list[Any] = []
        keys: list[str | None] = []
        done: Any = None
        finished = False

        def put(value: Any) -> None:
            nonlocal done, finished
            if not stack:
                done, finished = value, True
                return
            top = stack[-1]
            if top["t"] == "map":
                top["entries"].append([keys.pop(), value])
            else:
                top["items"].append(value)

        while not finished:
            status = self.lib.cn_value_reader_next(reader, ctypes.byref(event), ctypes.byref(cell), error)
            if status != CN_OK:
                raise CaseError(f"value reader: {self._failure(error, status)['error']['message']}")
            kind = event.value
            if kind in (CN_VE_SCALAR, CN_VE_PATH_NODE, CN_VE_PATH_REL):
                put(self._scalar(cell, batch))
            elif kind == CN_VE_LARGE_SCALAR:
                put(self._large(reader, cell))
            elif kind == CN_VE_LIST_BEGIN:
                stack.append({"t": "list", "items": []})
            elif kind == CN_VE_MAP_BEGIN:
                stack.append({"t": "map", "entries": []})
            elif kind == CN_VE_MAP_KEY:
                key = self._large(reader, cell) if cell.flags & CN_VALUE_LARGE else self._scalar(cell, batch)
                keys.append(key)
            elif kind == CN_VE_PATH_BEGIN:
                stack.append({"t": "path", "items": []})
            elif kind in (CN_VE_LIST_END, CN_VE_MAP_END, CN_VE_PATH_END):
                top = stack.pop()
                put(top["items"] if top["t"] == "list" else path_json(top) if top["t"] == "path" else top)
            elif kind == CN_VE_END:
                finished = True
            else:
                raise CaseError(f"value reader: unexpected event {kind}")
        return done

    def _cell(self, batch: ctypes.c_uint64, col: int, row: int) -> Any:
        error = (ctypes.c_uint64 * 99)()
        reader = ctypes.c_uint64(0)
        status = self.lib.cn_value_reader_open(batch, col, row, ctypes.byref(reader), error)
        if status != CN_OK:
            raise CaseError(f"value reader: {self._failure(error, status)['error']['message']}")
        try:
            return self._reader(reader, batch)
        finally:
            self.lib.cn_value_reader_close(reader)

    def _large(self, reader: ctypes.c_uint64, cell: CnValue) -> Any:
        error = (ctypes.c_uint64 * 99)()
        lob = ctypes.c_uint64(0)
        if self.lib.cn_value_reader_lob(reader, ctypes.byref(lob)) != CN_OK:
            raise CaseError("value reader: a large value has no reader")
        try:
            size = ctypes.c_uint64(0)
            self.lib.cn_lob_size(lob, ctypes.byref(size))
            buf = ctypes.create_string_buffer(max(int(size.value), 1))
            got, at = ctypes.c_uint32(0), 0
            while at < size.value:
                status = self.lib.cn_lob_read(
                    lob, at, ctypes.byref(buf, at), int(size.value) - at, ctypes.byref(got), error
                )
                if status != CN_OK or got.value == 0:
                    raise CaseError("value reader: a large value ended early")
                at += got.value
            data = buf.raw[: size.value]
        finally:
            self.lib.cn_lob_close(lob)
        return data.decode("utf-8", "replace") if cell.type == CN_TYPE_STRING else {"t": "bytes", "value": data.hex()}

    def _text(self, cell: CnValue) -> str:
        parts, at = [], 0
        buf = ctypes.create_string_buffer(256)
        got, done = ctypes.c_uint32(0), ctypes.c_uint8(0)
        while not done.value:
            if (
                self.lib.cn_value_text(
                    ctypes.byref(cell), CN_TEXT_PLAIN, at, buf, len(buf), ctypes.byref(got), ctypes.byref(done)
                )
                != CN_OK
            ):
                raise CaseError(f"cn_value_text failed on type {cell.type}")
            parts.append(buf.raw[: got.value])
            at += got.value
        return b"".join(parts).decode("utf-8", "replace")

    def _element(self, batch: ctypes.c_uint64, cell: CnValue, part: int) -> Any:
        error = (ctypes.c_uint64 * 99)()
        reader = ctypes.c_uint64(0)
        status = self.lib.cn_element_open(batch, ctypes.byref(cell), part, None, 0, ctypes.byref(reader), error)
        if status != CN_OK:
            raise CaseError(f"element: {self._failure(error, status)['error']['message']}")
        try:
            return self._reader(reader, batch)
        finally:
            self.lib.cn_value_reader_close(reader)

    def _scalar(self, cell: CnValue, batch: ctypes.c_uint64) -> Any:
        raw = bytes(cell.raw)
        match cell.type:
            case 1 | 24:
                return None
            case 2:
                return bool(raw[0])
            case 3:
                return struct.unpack_from("<q", raw)[0]
            case 4:
                return struct.unpack_from("<d", raw)[0]
            case 6 | 7:
                ptr, size = struct.unpack_from("<QQ", raw)
                data = ctypes.string_at(ptr, size) if size else b""
                return (
                    data.decode("utf-8", "replace")
                    if cell.type == CN_TYPE_STRING
                    else {"t": "bytes", "value": data.hex()}
                )
            case 5:
                return {"t": "decimal", "value": self._text(cell)}
            case 16 | 17:
                ident = struct.unpack_from("<Q", raw, 8)[0]
                names = self._element(batch, cell, CN_PART_LABELS)
                props = self._element(batch, cell, CN_PART_PROPERTIES)
                entries = props["entries"] if isinstance(props, dict) else []
                if cell.type == CN_TYPE_NODE:
                    return {"t": "node", "id": ident, "labels": names or [], "props": entries}
                start = struct.unpack_from("<Q", raw, 16)[0]
                rel_type = names[0] if names else ""
                return {"t": "rel", "id": ident, "type": rel_type, "props": entries, "start": start}
            case _:
                # Temporal values, durations and UUIDs compare by their text as the TCK writes it. That text leaves out
                # zero seconds as Java's java.time does: 12:00, not 12:00:00.
                return JAVA_ZERO_SECONDS.sub(r"\1", self._text(cell))

    # A case

    def snapshot(self) -> dict[str, Any]:
        nodes = self.run("MATCH (n) RETURN n")
        rels = self.run("MATCH ()-[r]->() RETURN r")
        if nodes["status"] != "ok" or rels["status"] != "ok":
            raise CaseError("the graph snapshot query failed")
        return {
            "nodes": [[cell["id"], cell["labels"], cell["props"]] for (cell,) in nodes["rows"]],
            "relationships": [[cell["id"], cell["type"], cell["props"]] for (cell,) in rels["rows"]],
        }

    def register(self, proc: dict[str, Any]) -> None:
        def fields(pairs: list[list[str]]) -> str:
            return ", ".join(f"{name} :: {kind}" for name, kind in pairs)

        signature = f"{proc['name']}({fields(proc['inputs'])}) :: ({fields(proc['outputs'])})".encode()
        order = [name for name, _ in proc["inputs"]] + [name for name, _ in proc["outputs"]]
        where = {name: index for index, name in enumerate(proc["columns"])}
        cells = (CnValue * max(len(proc["rows"]) * len(order), 1))()
        keep = []
        for row_index, row in enumerate(proc["rows"]):
            for col_index, name in enumerate(order):
                value, held = scalar_value(plain_json(row[where[name]]))
                cells[row_index * len(order) + col_index] = value
                keep.append(held)
        definition = CnTableProcedureDef(
            ctypes.sizeof(CnTableProcedureDef),
            0,
            signature,
            len(signature),
            ctypes.cast(cells, ctypes.POINTER(CnValue)),
            len(proc["rows"]),
        )
        error = (ctypes.c_uint64 * 99)()
        status = self.lib.cn_register_table_procedure(self.db, ctypes.byref(definition), error)
        if status != CN_OK:
            raise CaseError(f"procedure {proc['name']}: {self._failure(error, status)['error']['message']}")

    def run_case(self, request: dict[str, Any]) -> dict[str, Any]:
        error = (ctypes.c_uint64 * 99)()
        status = self.lib.cn_open(None, 0, None, ctypes.byref(self.db), error)
        if status != CN_OK:
            raise CaseError(f"cn_open: {self._failure(error, status)['error']['message']}")
        try:
            status = self.lib.cn_connect(self.db, ctypes.byref(self.conn), error)
            if status != CN_OK:
                raise CaseError(f"cn_connect: {self._failure(error, status)['error']['message']}")
            try:
                for proc in request["procedures"]:
                    self.register(proc)
                for text in request["setup"]:
                    outcome = self.run(text)
                    if outcome["status"] != "ok":
                        raise CaseError(f"setup failed: {outcome['error']['message']}")
                before = self.snapshot()
                query = self.run(request["query"], request["params"])
                controls = [self.run(text) for text in request["controls"]]
                return {"query": query, "controls": controls, "before": before, "after": self.snapshot()}
            finally:
                self.lib.cn_disconnect(self.conn)
        finally:
            self.lib.cn_close(self.db)


def plain_json(obj: Any) -> Any:
    """A request value as plain JSON: typed maps become objects; scalars stay."""
    if isinstance(obj, list):
        return [plain_json(item) for item in obj]
    if isinstance(obj, dict) and obj.get("t") == "map":
        return {key: plain_json(value) for key, value in obj["entries"]}
    if isinstance(obj, dict) and obj.get("t") == "null":
        return None
    if isinstance(obj, dict):
        raise CaseError(f"a parameter or procedure value of kind {obj.get('t')} cannot be bound")
    return obj


def scalar_value(obj: Any) -> tuple[CnValue, Any]:
    """A cn_value for a plain scalar, and the buffer its pointer borrows."""
    cell, held = CnValue(), None
    if obj is None:
        cell.type = CN_TYPE_NULL
    elif isinstance(obj, bool):
        cell.type, cell.raw[0] = CN_TYPE_BOOL, int(obj)
    elif isinstance(obj, int):
        cell.type = CN_TYPE_INT64
        struct.pack_into("<q", cell.raw, 0, obj)
    elif isinstance(obj, float):
        cell.type = CN_TYPE_FLOAT64
        struct.pack_into("<d", cell.raw, 0, obj)
    elif isinstance(obj, str):
        held = ctypes.create_string_buffer(obj.encode("utf-8"))
        cell.type = CN_TYPE_STRING
        struct.pack_into("<QQ", cell.raw, 0, ctypes.addressof(held), len(held) - 1)
    else:
        raise CaseError(f"{obj!r} is not a scalar")
    return cell, held


def path_json(path: dict[str, Any]) -> dict[str, Any]:
    """A path's steps with each relationship id +1 when it points along the path and -1 when against it."""
    items, previous = [], None
    for step in path["items"]:
        if step.get("t") == "rel":
            items.append(
                {"t": "rel", "id": 1 if step["start"] == previous else -1, "type": step["type"], "props": step["props"]}
            )
        else:
            previous = step["id"]
            items.append(step)
    return {"t": "path", "items": items}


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
        # On Windows ctypes converts a trap or access violation in the library into OSError. In this case the state of
        # the process is no longer trusted, and the case terminates as a crash.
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
    names = ("constellation.dll", "libconstellation.so", "libconstellation.dylib")
    found = [path for name in names for path in sorted((ROOT / "out").rglob(name))]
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
            done = subprocess.run(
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


# Compile-time details that only a parser must raise. The other compile-time errors may come from the binder.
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
