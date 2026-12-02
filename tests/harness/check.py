"""Result model and checker: rows as bags, sets or ordered lists, values compared by their typed form."""

import heapq
import json
import tempfile
from collections.abc import Callable, Iterable, Iterator, Mapping
from contextlib import ExitStack
from dataclasses import dataclass, field
from decimal import Decimal, InvalidOperation
from itertools import groupby, pairwise, zip_longest
from pathlib import Path
from typing import Any

RUN_ROWS = 100_000
MAX_REPORTED = 5
STATUSES = ("ok", "error")
RESULT_KINDS = ("bag", "ordered", "set")
TEMPORAL_TYPES = ("date", "local_time", "time", "local_datetime", "datetime", "duration")
RDF_KINDS = ("iri", "blank", "literal")
PLAIN_KINDS = frozenset({"null", "bool", "int", "string", "float"})
REQUIRED = object()
PAIR_LENGTH = 2


class FormatError(ValueError):
    """A value, expectation or result that does not follow the encoding of this module."""


@dataclass(frozen=True, slots=True)
class Value:
    """One typed cell. Payloads are normalized when decoded: float zero has no sign, decimals have
    no trailing zeros, and map and property entries are sorted by key."""

    kind: str
    payload: Any = None

    def canonical(self, *, unordered_lists: bool = False) -> list[Any]:
        """A JSON-ready form that is equal for equal values; with unordered_lists, list elements are sorted."""
        match self.kind:
            case "float":
                body: Any = repr(self.payload)
            case "list":
                body = [item.canonical(unordered_lists=unordered_lists) for item in self.payload]
                if unordered_lists:
                    body.sort(key=_dump)
            case "path" | "vector":
                body = [item.canonical(unordered_lists=unordered_lists) for item in self.payload]
            case "map":
                body = _canonical_entries(self.payload, unordered_lists)
            case "node":
                ident, labels, props = self.payload
                body = [ident, list(labels), _canonical_entries(props, unordered_lists)]
            case "rel":
                ident, rel_type, props = self.payload
                body = [ident, rel_type, _canonical_entries(props, unordered_lists)]
            case "temporal" | "rdf":
                body = list(self.payload)
            case _:
                body = self.payload
        return [self.kind, body]

    def to_json(self) -> object:
        """The plain or typed JSON form that value_from_json reads back to an equal value."""
        if self.kind in PLAIN_KINDS:
            return self.payload
        if self.kind == "list":
            return [item.to_json() for item in self.payload]
        return {"t": self.kind, **_typed_fields(self.kind, self.payload)}


NULL = Value("null")


def value_from_json(obj: object) -> Value:
    """Decodes a plain JSON value, or a typed object whose "t" key names its kind."""
    decode = _PLAIN_DECODERS.get(type(obj))
    if decode is None:
        raise FormatError(f"not a value: {obj!r}")
    return decode(obj)


def _typed_from_json(obj: dict[str, Any]) -> Value:
    kind = obj.get("t")
    decode = _TYPED_DECODERS.get(kind) if isinstance(kind, str) else None
    if decode is None:
        raise FormatError(f"unknown value type {kind!r}")
    return Value(kind, decode(obj))


def _decimal_text(text: str) -> str:
    try:
        number = Decimal(text)
    except InvalidOperation as error:
        raise FormatError(f"not a decimal: {text!r}") from error
    if not number.is_finite():
        raise FormatError(f"not a finite decimal: {text!r}")
    sign, digits, exponent = number.as_tuple()
    all_digits = "".join(map(str, digits))
    significant = all_digits.rstrip("0")
    if not significant:
        return "0"
    # Trailing zeros move into the exponent, so 1.50 and 1.5 are one value.
    exponent += len(all_digits) - len(significant)
    if exponent >= 0:
        text_value = significant + "0" * exponent
    else:
        point = len(significant) + exponent
        text_value = f"{significant[:point]}.{significant[point:]}" if point > 0 else "0." + "0" * -point + significant
    return f"-{text_value}" if sign else text_value


def _decode_path(obj: dict[str, Any]) -> tuple[Value, ...]:
    steps = tuple(value_from_json(item) for item in _items(obj, "items"))
    alternating = ("node", "rel")
    if len(steps) % 2 == 0 or any(step.kind != alternating[index % 2] for index, step in enumerate(steps)):
        raise FormatError("a path is nodes and relationships in turn, starting and ending with a node")
    return steps


def _entries(obj: dict[str, Any], key: str) -> tuple[tuple[str, Value], ...]:
    pairs = []
    for item in _items(obj, key):
        if not (isinstance(item, list) and len(item) == PAIR_LENGTH and isinstance(item[0], str)):
            raise FormatError(f"{key!r} holds [key, value] pairs, got {item!r}")
        pairs.append((item[0], value_from_json(item[1])))
    pairs.sort(key=lambda pair: pair[0])
    if any(left[0] == right[0] for left, right in pairwise(pairs)):
        raise FormatError(f"duplicate key in {key!r}")
    return tuple(pairs)


def _field(obj: dict[str, Any], key: str, valid: Callable[[object], bool], label: str, default: object) -> Any:
    if key not in obj:
        if default is REQUIRED:
            raise FormatError(f"missing {key!r}")
        return default
    value = obj[key]
    if not valid(value):
        raise FormatError(f"{key!r} must be {label}")
    return value


def _text(obj: dict[str, Any], key: str, default: object = REQUIRED) -> str:
    return _field(obj, key, lambda value: isinstance(value, str), "a string", default)


def _integer(obj: dict[str, Any], key: str) -> int:
    return _field(obj, key, lambda value: type(value) is int, "an integer", REQUIRED)


def _items(obj: dict[str, Any], key: str) -> list[Any]:
    return _field(obj, key, lambda value: isinstance(value, list), "a list", REQUIRED)


def _choice(obj: dict[str, Any], key: str, choices: tuple[str, ...]) -> str:
    value = _text(obj, key)
    if value not in choices:
        raise FormatError(f"{key!r} must be one of {', '.join(choices)}, got {value!r}")
    return value


def _names(obj: dict[str, Any], key: str) -> tuple[str, ...]:
    items = _items(obj, key)
    if not all(isinstance(item, str) for item in items):
        raise FormatError(f"{key!r} must hold strings")
    return tuple(items)


def _dump(obj: object) -> str:
    return json.dumps(obj, ensure_ascii=True, separators=(",", ":"))


def _canonical_entries(entries: tuple[tuple[str, Value], ...], unordered_lists: bool) -> list[Any]:
    return [[key, value.canonical(unordered_lists=unordered_lists)] for key, value in entries]


def _entries_json(entries: tuple[tuple[str, Value], ...]) -> list[Any]:
    return [[key, value.to_json()] for key, value in entries]


def _typed_fields(kind: str, payload: Any) -> dict[str, Any]:
    fields: dict[str, Any]
    match kind:
        case "temporal":
            fields = {"type": payload[0], "text": payload[1]}
        case "rdf":
            term_kind, lexical, datatype, lang, direction = payload
            fields = {
                "kind": term_kind,
                "lexical": lexical,
                "datatype": datatype,
                "lang": lang,
                "direction": direction,
            }
        case "node":
            ident, labels, props = payload
            fields = {"id": ident, "labels": list(labels), "props": _entries_json(props)}
        case "rel":
            ident, rel_type, props = payload
            fields = {"id": ident, "type": rel_type, "props": _entries_json(props)}
        case "path":
            fields = {"items": [step.to_json() for step in payload]}
        case "vector":
            fields = {"value": [item.to_json() for item in payload]}
        case "map":
            fields = {"entries": _entries_json(payload)}
        case "unbound":
            fields = {}
        case _:
            fields = {"value": payload}
    return fields


_PLAIN_DECODERS: dict[type, Callable[[Any], Value]] = {
    type(None): lambda _: NULL,
    bool: lambda obj: Value("bool", obj),
    int: lambda obj: Value("int", obj),
    float: lambda obj: Value("float", 0.0 if obj == 0 else obj),
    str: lambda obj: Value("string", obj),
    list: lambda obj: Value("list", tuple(value_from_json(item) for item in obj)),
    dict: _typed_from_json,
}

_TYPED_DECODERS: dict[str, Callable[[dict[str, Any]], Any]] = {
    "null": lambda _: None,
    "unbound": lambda _: None,
    "decimal": lambda obj: _decimal_text(_text(obj, "value")),
    "bytes": lambda obj: bytes.fromhex(_text(obj, "value")).hex(),
    "uuid": lambda obj: _text(obj, "value").lower(),
    "temporal": lambda obj: (_choice(obj, "type", TEMPORAL_TYPES), _text(obj, "text")),
    "rdf": lambda obj: (
        _choice(obj, "kind", RDF_KINDS),
        _text(obj, "lexical"),
        _text(obj, "datatype", ""),
        _text(obj, "lang", ""),
        _text(obj, "direction", ""),
    ),
    "node": lambda obj: (_integer(obj, "id"), tuple(sorted(_names(obj, "labels"))), _entries(obj, "props")),
    "rel": lambda obj: (_integer(obj, "id"), _text(obj, "type"), _entries(obj, "props")),
    "path": _decode_path,
    "vector": lambda obj: tuple(value_from_json(item) for item in _items(obj, "value")),
    "map": lambda obj: _entries(obj, "entries"),
}


@dataclass(frozen=True, slots=True)
class ErrorInfo:
    """An error to match. A field left None is not checked."""

    code: str | None = None
    phase: str | None = None
    detail: str | None = None


Row = tuple[Value, ...]


@dataclass(frozen=True, slots=True)
class Result:
    """A statement result, or the expected one. Rows are consumed once. Kind picks the comparison:
    bag ignores row order, set also ignores duplicates, ordered compares row by row."""

    status: str
    columns: tuple[str, ...] = ()
    rows: Iterable[Row] = ()
    kind: str = "bag"
    counters: Mapping[str, int] = field(default_factory=dict)
    error: ErrorInfo | None = None

    def __post_init__(self) -> None:
        if self.status not in STATUSES:
            raise FormatError(f"status must be one of {', '.join(STATUSES)}, got {self.status!r}")
        if self.kind not in RESULT_KINDS:
            raise FormatError(f"kind must be one of {', '.join(RESULT_KINDS)}, got {self.kind!r}")


def row_key(row: Row, *, unordered_lists: bool = False) -> str:
    """One line of text per row; equal rows give equal keys."""
    return _dump([value.canonical(unordered_lists=unordered_lists) for value in row])


def sorted_keys(keys: Iterable[str], *, run_size: int = RUN_ROWS) -> Iterator[str]:
    """Yields the keys in sorted order. Every run_size keys are sorted in memory and spilled to disk,
    then the runs are merged, so the size of the input is not limited by memory."""
    runs: list[Path] = []
    batch: list[str] = []
    with tempfile.TemporaryDirectory() as work:
        work_dir = Path(work)
        for key in keys:
            batch.append(key)
            if len(batch) == run_size:
                runs.append(_spill(batch, work_dir / f"run{len(runs)}.txt"))
                batch = []
        if not runs:
            yield from sorted(batch)
            return
        if batch:
            runs.append(_spill(batch, work_dir / f"run{len(runs)}.txt"))
        with ExitStack() as stack:
            streams = [stack.enter_context(run.open(encoding="utf-8")) for run in runs]
            # Keys are JSON, which escapes newlines, so one key is always one line.
            for line in heapq.merge(*streams):
                yield line.rstrip("\n")


def _spill(keys: list[str], path: Path) -> Path:
    with path.open("w", encoding="utf-8") as out:
        out.writelines(f"{key}\n" for key in sorted(keys))
    return path


def check_result(
    expected: Result,
    actual: Result,
    *,
    unordered_lists: bool = False,
    run_size: int = RUN_ROWS,
) -> list[str]:
    """The differences between the expected and the actual result. An empty list means they match."""
    if expected.status != actual.status:
        return [f"status: expected {expected.status}, got {actual.status}"]
    if expected.status == "error":
        return _error_problems(expected.error, actual.error)
    problems: list[str] = []
    if expected.columns != actual.columns:
        problems.append(f"columns: expected {list(expected.columns)}, got {list(actual.columns)}")
    problems.extend(_counter_problems(expected.counters, actual.counters))
    problems.extend(
        _row_problems(
            expected.rows, actual.rows, kind=expected.kind, unordered_lists=unordered_lists, run_size=run_size
        )
    )
    return problems


def _error_problems(expected: ErrorInfo | None, actual: ErrorInfo | None) -> list[str]:
    if expected is None:
        return []
    if actual is None:
        return ["error: expected an error, got none"]
    problems = []
    for name in ("code", "phase", "detail"):
        want = getattr(expected, name)
        got = getattr(actual, name)
        if want is not None and want != got:
            problems.append(f"error {name}: expected {want!r}, got {got!r}")
    return problems


def _counter_problems(expected: Mapping[str, int], actual: Mapping[str, int]) -> list[str]:
    problems = []
    for name, want in expected.items():
        got = actual.get(name)
        if got != want:
            problems.append(f"counter {name}: expected {want}, got {got}")
    return problems


def _row_problems(
    expected_rows: Iterable[Row],
    actual_rows: Iterable[Row],
    *,
    kind: str,
    unordered_lists: bool,
    run_size: int,
) -> list[str]:
    expected_keys = (row_key(row, unordered_lists=unordered_lists) for row in expected_rows)
    actual_keys = (row_key(row, unordered_lists=unordered_lists) for row in actual_rows)
    if kind == "ordered":
        return _lockstep(expected_keys, actual_keys, position="row")
    expected_sorted = _as_multiset(expected_keys, kind, run_size)
    actual_sorted = _as_multiset(actual_keys, kind, run_size)
    return _lockstep(expected_sorted, actual_sorted, position="sorted row")


def _as_multiset(keys: Iterable[str], kind: str, run_size: int) -> Iterator[str]:
    ordered = sorted_keys(keys, run_size=run_size)
    if kind == "set":
        return (key for key, _ in groupby(ordered))
    return ordered


def _lockstep(expected: Iterable[str], actual: Iterable[str], *, position: str) -> list[str]:
    total = 0
    shown: list[str] = []
    for index, (want, got) in enumerate(zip_longest(expected, actual), start=1):
        if want == got:
            continue
        total += 1
        if len(shown) < MAX_REPORTED:
            shown.append(f"{position} {index}: expected {_show(want)}, got {_show(got)}")
    if total == 0:
        return []
    return [f"{total} row(s) differ", *shown]


def _show(key: str | None) -> str:
    return "no row" if key is None else key
