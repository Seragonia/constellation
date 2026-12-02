"""Scenario runner: runs each cell of a case in a child process and checks its result against the case."""

import argparse
import ctypes
import itertools
import json
import os
import re
import subprocess
import sys
import tempfile
import tomllib
from collections.abc import Callable, Iterable, Iterator, Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import check
from check import ErrorInfo, FormatError, Result, Row, Value

ROOT = Path(__file__).resolve().parents[2]
CASE_DIR = Path(__file__).resolve().parent / "cases"
LIBRARY_NAMES = ("constellation.dll", "libconstellation.so", "libconstellation.dylib")
CELL_TIMEOUT_S = 600
EXIT_OK = 0
EXIT_FAILED = 1
EXIT_HARNESS = 2
EXIT_SKIPPED = 3
MIB = 1 << 20
GIB = 1 << 30
LANGUAGES = ("opencypher", "gql", "sqlpgq", "gremlin", "sparql", "graphql")
CASE_ID = re.compile(r"[ufszmcxb]_[a-z0-9]+(?:_[a-z0-9]+)*")
SLAB_BYTES = 65_536
LIMIT_AXIS = ("minimum", "minimum+slab", "64MiB", "4GiB")
LIMIT_BYTES = {"64MiB": 64 * MIB, "4GiB": 4 * GIB}
AXES: dict[str, tuple[Any, ...]] = {
    "threads": (1, 2, 3, 4, 16),
    "limit": LIMIT_AXIS,
    "rewrites": (False, True),
}
PIN_FILE = Path(__file__).resolve().parent / "pins.toml"
PIN_KEYS = frozenset({"root", "pattern", "files"})
CASE_KEYS = frozenset({"id", "language", "tags", "setup", "query", "params", "kind", "unordered_lists", "expect"})
EXPECT_KEYS = frozenset({"status", "columns", "rows", "counters", "error"})
ERROR_KEYS = frozenset({"code", "phase", "detail"})
END_MARKER = {"end": True}
REQUIRED = object()


class HarnessError(Exception):
    """The run cannot proceed: a case file, the library or the driver is unusable."""


class ProtocolError(Exception):
    """A child wrote output that is not a complete, well-formed result."""


@dataclass(frozen=True, slots=True)
class Cell:
    """One configuration a case runs under. The limit is a name from LIMIT_AXIS, resolved in the child."""

    threads: int
    limit: str
    rewrites: bool

    def describe(self) -> str:
        rewrites = "on" if self.rewrites else "off"
        return f"threads={self.threads} limit={self.limit} rewrites={rewrites}"


@dataclass(frozen=True, slots=True)
class Pin:
    suite: str
    root: str
    pattern: str
    files: int


DEFAULT_CELL = Cell(threads=1, limit="4GiB", rewrites=True)


@dataclass(frozen=True, slots=True)
class Case:
    case_id: str
    language: str
    tags: tuple[str, ...]
    setup: tuple[str, ...]
    query: str
    params: Mapping[str, Value]
    unordered_lists: bool
    expected: Result


@dataclass(frozen=True, slots=True)
class Outcome:
    passed: bool
    problems: tuple[str, ...] = ()


def load_case(path: Path) -> Case:
    """Reads one case file. Keys: id (equal to the file name, <suite>_<module>_<case>), language, tags
    (any of threads, limit, rewrites: the axes the case runs under), setup (statements run first), query,
    params (typed values by name), kind (bag, ordered or set), unordered_lists, and expect with status,
    columns, rows, counters (only listed counters are checked) and error (code, phase, detail)."""
    try:
        data = tomllib.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise HarnessError(f"{path}: {error}") from error
    try:
        return _case(data, str(path))
    except FormatError as error:
        raise HarnessError(f"{path}: {error}") from error


def load_cases(directory: Path) -> list[Case]:
    if not directory.is_dir():
        return []
    cases = [load_case(path) for path in sorted(directory.rglob("*.toml"))]
    if len({case.case_id for case in cases}) != len(cases):
        raise HarnessError(f"{directory}: two case files share an id")
    return cases


def expand(case: Case) -> list[Cell]:
    """The cells of a case: the product of the axes its tags name. An axis without a tag keeps its default."""
    threads = AXES["threads"] if "threads" in case.tags else (DEFAULT_CELL.threads,)
    limits = AXES["limit"] if "limit" in case.tags else (DEFAULT_CELL.limit,)
    rewrites = AXES["rewrites"] if "rewrites" in case.tags else (DEFAULT_CELL.rewrites,)
    return [Cell(t, m, r) for t, m, r in itertools.product(threads, limits, rewrites)]


def resolve_limit(limit: str, threads: int, minimum: Callable[[int], int]) -> int:
    """The memory limit in bytes of a limit name. minimum(threads) is the driver's L_MIN for that thread count."""
    if limit == "minimum":
        return minimum(threads)
    if limit == "minimum+slab":
        return minimum(threads) + SLAB_BYTES
    return LIMIT_BYTES[limit]


def load_pins(path: Path) -> list[Pin]:
    """Reads the pinned file counts. A pin that names a count this module cannot check is an error."""
    if not path.is_file():
        return []
    try:
        data = tomllib.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise HarnessError(f"{path}: {error}") from error
    _only_keys(data, frozenset({"suites"}), str(path))
    pins = []
    for suite, table in _take(data, "suites", dict, str(path), {}).items():
        if not isinstance(table, dict):
            raise HarnessError(f"{path}: suite {suite!r} is not a table")
        _only_keys(table, PIN_KEYS, f"{path} [suites.{suite}]")
        pins.append(
            Pin(
                suite=suite,
                root=_take(table, "root", str, str(path)),
                pattern=_take(table, "pattern", str, str(path)),
                files=_take(table, "files", int, str(path)),
            )
        )
    return pins


def check_pins(pins: Sequence[Pin], root: Path) -> None:
    """Raises when a pinned suite holds another number of files; the run stops before any case executes."""
    for pin in pins:
        found = sum(1 for path in (root / pin.root).glob(pin.pattern) if path.is_file())
        if found != pin.files:
            raise HarnessError(f"suite {pin.suite}: {found} files under {pin.root}, pinned {pin.files}")


def find_library(environ: Mapping[str, str], root: Path) -> Path | None:
    """The library named by CN_LIBRARY, else the first build found under out/."""
    explicit = environ.get("CN_LIBRARY")
    if explicit:
        path = Path(explicit)
        return path if path.is_file() else None
    found = [path for name in LIBRARY_NAMES for path in sorted((root / "out").rglob(name))]
    return found[0] if found else None


def build_request(case: Case, cell: Cell, database: Path, out: Path) -> dict[str, Any]:
    return {
        "id": case.case_id,
        "language": case.language,
        "database": str(database),
        "out": str(out),
        "setup": list(case.setup),
        "query": case.query,
        "params": {name: value.to_json() for name, value in case.params.items()},
        "threads": cell.threads,
        "limit": cell.limit,
        "rewrites": cell.rewrites,
    }


def child_command(library: Path) -> list[str]:
    return [sys.executable, "-I", str(Path(__file__).resolve()), "--child", "--library", str(library)]


def run_case(case: Case, cell: Cell, *, library: Path, command: Sequence[str] | None = None) -> Outcome:
    """Runs one cell in a child process. A crash, a timeout or a truncated result is a failure of the case;
    a child that reports a harness error stops the run."""
    argv = list(command) if command is not None else child_command(library)
    with tempfile.TemporaryDirectory() as work:
        work_dir = Path(work)
        out = work_dir / "result.jsonl"
        request = build_request(case, cell, work_dir / "db", out)
        try:
            done = subprocess.run(  # noqa: S603 - argv is a list built here or by the caller; no shell
                argv,
                input=json.dumps(request),
                capture_output=True,
                encoding="utf-8",
                errors="replace",
                check=False,
                timeout=CELL_TIMEOUT_S,
            )
        except subprocess.TimeoutExpired:
            return Outcome(passed=False, problems=(f"timed out after {CELL_TIMEOUT_S} s",))
        if done.returncode == EXIT_HARNESS:
            raise HarnessError(done.stderr.strip() or "the child reported a harness error")
        if done.returncode != EXIT_OK:
            return Outcome(
                passed=False, problems=(f"child exited with code {done.returncode}: {done.stderr.strip()[-500:]}",)
            )
        return _judge(case, out)


def _judge(case: Case, out: Path) -> Outcome:
    if not out.is_file():
        return Outcome(passed=False, problems=("the child wrote no result",))
    try:
        with out.open(encoding="utf-8") as stream:
            actual = _read_actual(stream, case.expected.kind)
            problems = check.check_result(case.expected, actual, unordered_lists=case.unordered_lists)
    except (ProtocolError, ValueError) as error:
        return Outcome(passed=False, problems=(f"bad result: {error}",))
    return Outcome(passed=not problems, problems=tuple(problems))


def _read_actual(stream: Iterable[str], kind: str) -> Result:
    lines = iter(stream)
    header = json.loads(next(lines, "null"))
    if not isinstance(header, dict) or "status" not in header:
        raise ProtocolError("the first line is not a result header")
    error = header.get("error")
    if error is not None and not isinstance(error, dict):
        raise ProtocolError("the error field is not an object")
    return Result(
        status=header["status"],
        columns=tuple(header.get("columns", ())),
        rows=_read_rows(lines),
        kind=kind,
        counters=header.get("counters", {}),
        error=None if error is None else ErrorInfo(error.get("code"), error.get("phase"), error.get("detail")),
    )


def _read_rows(lines: Iterator[str]) -> Iterator[Row]:
    for line in lines:
        item = json.loads(line)
        if item == END_MARKER:
            return
        if not isinstance(item, list):
            raise ProtocolError("a row line is not a list of values")
        yield tuple(check.value_from_json(cell) for cell in item)
    raise ProtocolError("the output ended before its end marker")


class CtypesDriver:
    """Loads the library through ctypes. Its C API calls are not written yet and each stops with a harness error."""

    def __init__(self, library: Path) -> None:
        self.library = ctypes.CDLL(str(library))

    def minimum_limit(self, threads: int) -> int:
        """L_MIN for a thread count: open with a limit of 1 byte and read the value that CN_ERR_LIMIT_TOO_SMALL
        carries. Needs constellation.h."""
        raise HarnessError(f"cannot read L_MIN for threads={threads}: constellation.h does not exist")

    def run(self, request: dict[str, Any]) -> None:  # noqa: ARG002 - the statement path is not written yet
        raise HarnessError("statements cannot run yet: constellation.h does not exist")


def child_main(library: Path | None) -> int:
    """Reads one request from standard input and runs it. Exit code 2 is a harness error, anything else a crash."""
    if library is None:
        raise HarnessError("--child needs --library")
    request = json.load(sys.stdin)
    try:
        driver = CtypesDriver(library)
        request["memory_limit"] = resolve_limit(request["limit"], request["threads"], driver.minimum_limit)
        driver.run(request)
    except (OSError, HarnessError) as error:
        print(f"harness error: {error}", file=sys.stderr)
        return EXIT_HARNESS
    return EXIT_OK


def main(argv: Sequence[str] | None = None) -> int:
    args = _parse_args(argv)
    try:
        if args.child:
            return child_main(args.library)
        return _run(args)
    except (HarnessError, FormatError) as error:
        print(f"harness error: {error}", file=sys.stderr)
        return EXIT_HARNESS


def _parse_args(argv: Sequence[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Run harness cases through the constellation C API.")
    parser.add_argument("--cases", type=Path, default=CASE_DIR, help="directory of case files")
    parser.add_argument(
        "--library", type=Path, help="constellation shared library (default: CN_LIBRARY or a build under out/)"
    )
    parser.add_argument("--only", default="", help="run only cases whose id contains this text")
    parser.add_argument("--child", action="store_true", help=argparse.SUPPRESS)
    return parser.parse_args(argv)


def _run(args: argparse.Namespace) -> int:
    cases = load_cases(args.cases)
    check_pins(load_pins(PIN_FILE), ROOT)
    library = args.library or find_library(os.environ, ROOT)
    if library is None or not library.is_file():
        print(f"SKIP: constellation library not found ({_library_source(args)}); no case was run")
        return EXIT_SKIPPED
    selected = [case for case in cases if args.only in case.case_id]
    if not selected:
        raise HarnessError(f"no cases found in {args.cases}")
    failed = 0
    plan = [(case, cell) for case in selected for cell in expand(case)]
    for case, cell in plan:
        outcome = run_case(case, cell, library=library)
        status = "PASS" if outcome.passed else "FAIL"
        print(f"{status} {case.case_id} [{cell.describe()}]")
        for problem in outcome.problems:
            print(f"    {problem}")
        if not outcome.passed:
            failed += 1
    print(f"{len(plan)} cell(s): {len(plan) - failed} passed, {failed} failed")
    return EXIT_FAILED if failed else EXIT_OK


def _library_source(args: argparse.Namespace) -> str:
    if args.library:
        return f"--library {args.library}"
    if os.environ.get("CN_LIBRARY"):
        return f"CN_LIBRARY={os.environ['CN_LIBRARY']}"
    return "CN_LIBRARY unset and no build under out/"


def _case(data: dict[str, Any], where: str) -> Case:
    _only_keys(data, CASE_KEYS, where)
    case_id = _take(data, "id", str, where)
    if not CASE_ID.fullmatch(case_id) or f"{case_id}.toml" != Path(where).name:
        raise HarnessError(f"{where}: id {case_id!r} must equal the file name and be <suite>_<module>_<case>")
    tags = _strings(data, "tags", where, default=())
    unknown = [tag for tag in tags if tag not in AXES]
    if unknown:
        raise HarnessError(f"{where}: unknown tags {unknown}; allowed: {', '.join(AXES)}")
    language = _take(data, "language", str, where)
    if language not in LANGUAGES:
        raise HarnessError(f"{where}: language {language!r} is not one of {', '.join(LANGUAGES)}")
    params = {name: check.value_from_json(value) for name, value in _take(data, "params", dict, where, {}).items()}
    return Case(
        case_id=case_id,
        language=language,
        tags=tags,
        setup=_strings(data, "setup", where, default=()),
        query=_take(data, "query", str, where),
        params=params,
        unordered_lists=_take(data, "unordered_lists", bool, where, False),
        expected=_expected(_take(data, "expect", dict, where), where, _take(data, "kind", str, where, "bag")),
    )


def _expected(table: dict[str, Any], where: str, kind: str) -> Result:
    _only_keys(table, EXPECT_KEYS, where)
    status = _take(table, "status", str, where)
    error = _error(_take(table, "error", dict, where, None), where)
    if status == "ok" and error is not None:
        raise HarnessError(f'{where}: an error table needs status = "error"')
    columns = _strings(table, "columns", where, default=())
    rows = tuple(_row(item, len(columns), where) for item in _take(table, "rows", list, where, []))
    counters = _take(table, "counters", dict, where, {})
    if not all(type(value) is int for value in counters.values()):
        raise HarnessError(f"{where}: counters are integers")
    return Result(status=status, columns=columns, rows=rows, kind=kind, counters=counters, error=error)


def _error(table: dict[str, Any] | None, where: str) -> ErrorInfo | None:
    if table is None:
        return None
    _only_keys(table, ERROR_KEYS, where)
    return ErrorInfo(
        code=_take(table, "code", str, where, None),
        phase=_take(table, "phase", str, where, None),
        detail=_take(table, "detail", str, where, None),
    )


def _row(item: object, width: int, where: str) -> Row:
    if not isinstance(item, list) or len(item) != width:
        raise HarnessError(f"{where}: each row lists one value per column ({width})")
    return tuple(check.value_from_json(cell) for cell in item)


def _only_keys(table: dict[str, Any], allowed: frozenset[str], where: str) -> None:
    unknown = sorted(set(table) - allowed)
    if unknown:
        raise HarnessError(f"{where}: unknown keys {unknown}")


def _take(table: dict[str, Any], key: str, kinds: type | tuple[type, ...], where: str, default: Any = REQUIRED) -> Any:
    if key not in table:
        if default is REQUIRED:
            raise HarnessError(f"{where}: missing {key!r}")
        return default
    value = table[key]
    if not isinstance(value, kinds):
        raise HarnessError(f"{where}: {key!r} has the wrong type")
    return value


def _strings(table: dict[str, Any], key: str, where: str, default: Any = REQUIRED) -> tuple[str, ...]:
    items = _take(table, key, list, where, default)
    if not all(isinstance(item, str) for item in items):
        raise HarnessError(f"{where}: {key!r} holds strings")
    return tuple(items)


if __name__ == "__main__":
    sys.exit(main())
