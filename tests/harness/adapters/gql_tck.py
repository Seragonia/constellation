"""Gherkin adapter for the openGQL TCK: reads the unmodified feature files with the openCypher adapter's reader, runs
each case in a child process through the C API with CN_LANG_GQL, and judges it by its exact GQLSTATUS.

A case tagged with a feature id the GQL front end refuses passes when a statement of it fails with 0A000. A setup
written in openCypher (CREATE of a pattern) runs through the openCypher front end.

Usage: gql_tck.py --count                 check the pinned file, definition and case counts
       gql_tck.py --list                  print path|cases per feature
       gql_tck.py --feature <path>        run every case of one feature file (one ctest each)
"""

import argparse
import json
import re
import subprocess
import sys
import tempfile
from collections.abc import Iterator, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parent))

import tck
from tck import CaseError, Expectation, HarnessError

TCK_ROOT = next(iter(sorted((tck.ROOT / "downloads" / "opengql-tck-d5f9e882").glob("tck-*/"))), Path("missing"))
FEATURES = TCK_ROOT / "features"
PIN_FILES, PIN_DEFINITIONS, PIN_CASES = 13, 91, 205
CN_LANG_GQL = 2
# The feature ids that the front end refuses (16-languages.md, Refused by feature id).
REFUSED = frozenset(
    {
        "GC01",
        "GG02",
        "GG03",
        "GG05",
        "GH02",
        "GQ02",
        "GQ11",
        "GQ24",
        "GS03",
        "GS04",
        "GS05",
        "GS06",
        "GS07",
        "GS08",
        "GS15",
    }
)
# A case the TCK itself marks unfinished.
TODO_TAG = "Todo"
# Cases whose expected outcome contradicts a reading of 16-languages.md, with that reading.
READINGS = {
    "Aggregation3 - Sum: [1] Sum only non-null values": (
        "42000",
        "three INSERTs of p with labels and properties: a bound variable is not created again, as in openCypher",
    ),
}
# Debug.feature repeats Create1 [4] of schemas without its feature id, so it is not a case of the suite.
SKIPPED_FILES = frozenset({"Debug.feature"})
EMPTY_STEPS = frozenset({"the omitted graph", "any graph", "an empty catalog", "the empty-person graph"})
ERROR_STEP = re.compile(r"an exception condition should be raised: (\w{5})")
TAG = re.compile(r"@([\w-]+)")
OPENCYPHER_SETUP = re.compile(
    r"\s*(CREATE|MERGE|MATCH|UNWIND)\b(?!\s+(OR\s+REPLACE\s+)?(PROPERTY\s+)?(GRAPH|SCHEMA)\b)", re.IGNORECASE
)
GRAPH_NAME = re.compile(
    r"\b(?:GRAPH|LIKE)\s+(?:IF\s+(?:NOT\s+)?EXISTS\s+)?(?!TYPE\b)(/?[A-Za-z_][\w/]*)", re.IGNORECASE
)
GRAPH_EFFECTS = ("+graphs", "-graphs")


@dataclass(slots=True)
class Case:
    case_id: str
    tags: frozenset[str]
    setup: list[tuple[int, str]] = field(default_factory=list)
    query: str = ""
    expect: Expectation | None = None
    side_effects: dict[str, int] | None = None

    @property
    def refused(self) -> bool:
        return bool(self.tags & REFUSED)

    def graph_names(self) -> list[str]:
        texts = [text for _, text in self.setup] + [self.query]
        return sorted({name for text in texts for name in GRAPH_NAME.findall(text) if name.upper() != "ANY"})


def feature_tags(path: Path) -> frozenset[str]:
    """The tags before the Feature line: the openCypher reader gives them to the first scenario only."""
    tags: set[str] = set()
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.strip().startswith("Feature:"):
            break
        if line.strip().startswith("@"):
            tags |= set(TAG.findall(line))
    return frozenset(tags)


def build_case(path: Path, feature: tck.Feature, definition: tck.Definition, steps: list[tck.Step], name: str) -> Case:
    tags = feature_tags(path) | {tag for text in definition.tags for tag in TAG.findall(text)}
    case = Case(f"{feature.name}: {name}", frozenset(tags))
    where = f"{path}:{definition.line}"
    for step in steps:
        text = step.text
        if text in EMPTY_STEPS:
            continue
        if text == "having executed:":
            doc = step.doc or ""
            lang = tck.CN_LANG_OPENCYPHER if OPENCYPHER_SETUP.match(doc) else CN_LANG_GQL
            case.setup.append((lang, doc))
        elif text == "having executed the program:":
            case.setup.append((CN_LANG_GQL, step.doc or ""))
        elif text in ("executing query:", "executing the program:"):
            case.query = step.doc or ""
        elif text == "no side effects":
            case.side_effects = dict.fromkeys(tck.SIDE_EFFECTS + GRAPH_EFFECTS, 0)
        elif text == "the side effects should be:":
            case.side_effects = dict.fromkeys(tck.SIDE_EFFECTS + GRAPH_EFFECTS, 0)
            case.side_effects |= {row[0]: int(row[1]) for row in step.table}
        elif text in ("the result should be empty", "result should be empty"):
            case.expect = Expectation("empty")
        elif (match := ERROR_STEP.fullmatch(text)) is not None:
            case.expect = Expectation("error", error=("GQLSTATUS", "any time", match.group(1)))
        elif text.startswith("the result should be"):
            case.expect = tck.parse_expectation(text, step.table, where)
        elif not case.refused:
            raise HarnessError(f"{where}: unknown step {text!r}")
    if not case.query or (case.expect is None and not case.refused):
        raise HarnessError(f"{where}: a case needs a query and an expected outcome")
    return case


def expand(path: Path) -> Iterator[Case]:
    feature = tck.parse_feature(path)
    for definition in feature.definitions:
        if not definition.outline:
            yield build_case(path, feature, definition, definition.steps, definition.name)
            continue
        number = 0
        for block in definition.examples:
            for row in block[1:]:
                number += 1
                values = dict(zip(block[0], row, strict=True))
                steps = [
                    tck.Step(
                        s.keyword,
                        tck.substitute(s.text, values),
                        tck.substitute(s.doc, values),
                        [[tck.substitute(cell, values) for cell in line] for line in s.table],
                    )
                    for s in definition.steps
                ]
                yield build_case(path, feature, definition, steps, f"{definition.name} #{number}")


def judge(case: Case, report: dict[str, Any]) -> list[str]:
    outcomes = report["setup"] + [report["query"]]
    if case.refused:
        if any(o["status"] == "error" and o["error"]["language_code"] == "0A000" for o in outcomes):
            return []
        return [f"tagged {', '.join(sorted(case.tags & REFUSED))}, but no statement was refused with 0A000"]
    for (_, text), outcome in zip(case.setup, report["setup"], strict=True):
        if outcome["status"] != "ok":
            return [f"setup failed: {outcome['error']['language_code']} {outcome['error']['message']} ({text!r})"]
    expect, outcome = case.expect, report["query"]
    if expect.kind == "error":
        if outcome["status"] != "error":
            return [f"expected {expect.error[2]}, got a result"]
        got = outcome["error"]["language_code"]
        message = outcome["error"]["message"]
        problems = [] if got == expect.error[2] else [f"expected {expect.error[2]}, got {got}: {message}"]
    else:
        problems = tck.judge_one(expect, outcome)
    if case.side_effects is not None:
        got = tck.side_effects(report["before"], report["after"])
        got["+graphs"] = len(set(report["graphs_after"]) - set(report["graphs_before"]))
        got["-graphs"] = len(set(report["graphs_before"]) - set(report["graphs_after"]))
        problems += [
            f"side effect {name}: expected {want}, got {got.get(name, 0)}"
            for name, want in case.side_effects.items()
            if got.get(name, 0) != want
        ]
    return problems


# Child: one case, with one fresh in-memory database, via the C API.


def graphs(driver: tck.Driver, names: list[str]) -> list[str]:
    """The names of the list that name a graph now."""
    return [
        name
        for name in names
        if driver.run(f"USE {name} MATCH (n) RETURN count(*) AS c", lang=CN_LANG_GQL)["status"] == "ok"
    ]


def run_request(driver: tck.Driver, request: dict[str, Any]) -> dict[str, Any]:
    error = (tck.ctypes.c_uint64 * 99)()
    status = driver.lib.cn_open(None, 0, None, tck.ctypes.byref(driver.db), error)
    if status != tck.CN_OK:
        raise CaseError(f"cn_open: {driver._failure(error, status)['error']['message']}")
    try:
        status = driver.lib.cn_connect(driver.db, tck.ctypes.byref(driver.conn), error)
        if status != tck.CN_OK:
            raise CaseError(f"cn_connect: {driver._failure(error, status)['error']['message']}")
        try:
            setup = []
            for lang, text in request["setup"]:
                setup.append(driver.run(text, lang=lang))
                if setup[-1]["status"] != "ok":
                    not_run = {"code": 0, "language_code": "", "phase": "unknown", "message": "the setup failed"}
                    return {"setup": setup, "query": {"status": "error", "error": not_run}}
            before, graphs_before = driver.snapshot(), graphs(driver, request["names"])
            query = driver.run(request["query"], lang=CN_LANG_GQL)
            return {
                "setup": setup,
                "query": query,
                "before": before,
                "after": driver.snapshot(),
                "graphs_before": graphs_before,
                "graphs_after": graphs(driver, request["names"]),
            }
        finally:
            driver.lib.cn_disconnect(driver.conn)
    finally:
        driver.lib.cn_close(driver.db)


def child_main() -> int:
    request = json.load(sys.stdin)
    tck.child_prepare_process(tck.os.environ.get("CN_SANITIZER_DLL_DIR"))
    try:
        lib = tck.ctypes.CDLL(request["library"])
    except OSError as error:
        print(f"harness error: cannot load {request['library']}: {error}", file=sys.stderr)
        return tck.EXIT_HARNESS
    try:
        report = run_request(tck.Driver(lib), request)
    except OSError as error:
        print(f"crash in the library: {error}", file=sys.stderr)
        return tck.EXIT_CRASH
    except CaseError as failure:
        report = {"failure": str(failure)}
    Path(request["out"]).write_text(json.dumps(report), encoding="utf-8")
    return tck.EXIT_OK


# Parent


def discover() -> list[Path]:
    return [path for path in sorted(FEATURES.rglob("*.feature")) if path.name not in SKIPPED_FILES]


def check_counts(paths: Sequence[Path]) -> tuple[int, int, int]:
    definitions = sum(len(tck.parse_feature(path).definitions) for path in paths)
    cases = sum(1 for path in paths for _ in expand(path))
    if (len(paths), definitions, cases) != (PIN_FILES, PIN_DEFINITIONS, PIN_CASES):
        raise HarnessError(
            f"openGQL TCK counts {len(paths)}/{definitions}/{cases}, pinned {PIN_FILES}/{PIN_DEFINITIONS}/{PIN_CASES}"
        )
    return len(paths), definitions, cases


def run_case(case: Case, library: Path) -> list[str]:
    argv = [sys.executable, "-I", str(Path(__file__).resolve()), "--child"]
    with tempfile.TemporaryDirectory() as work:
        out = Path(work) / "report.json"
        request = {
            "library": str(library),
            "out": str(out),
            "setup": case.setup,
            "query": case.query,
            "names": case.graph_names(),
        }
        try:
            done = subprocess.run(
                argv,
                input=json.dumps(request),
                capture_output=True,
                encoding="utf-8",
                errors="replace",
                check=False,
                timeout=tck.CASE_TIMEOUT_S,
            )
        except subprocess.TimeoutExpired:
            return [f"timed out after {tck.CASE_TIMEOUT_S} s"]
        if done.returncode == tck.EXIT_HARNESS:
            raise HarnessError(done.stderr.strip())
        if done.returncode != tck.EXIT_OK:
            return [f"child ended with code {done.returncode:#x}: {done.stderr.strip()[-300:]}"]
        report = json.loads(out.read_text(encoding="utf-8")) if out.is_file() else {"failure": "no report written"}
    if "failure" in report:
        return [report["failure"]]
    if case.case_id in READINGS:
        code, reading = READINGS[case.case_id]
        outcomes = report["setup"] + [report["query"]]
        if any(o["status"] == "error" and o["error"]["language_code"] == code for o in outcomes):
            return []
        return [f"the reading gives {code}, which no statement raised ({reading})"]
    return judge(case, report)


def run_feature(path: Path, library: Path | None) -> int:
    cases = list(expand(path))
    counts = dict.fromkeys(("PASS", "REFUSED", "TODO", "READING", "FAIL"), 0)
    for case in cases:
        if TODO_TAG in case.tags:
            verdict, problems = "TODO", []
        else:
            problems = ["no constellation library is built"] if library is None else run_case(case, library)
            verdict = "FAIL" if problems else "REFUSED" if case.refused else "PASS"
            verdict = "READING" if verdict == "PASS" and case.case_id in READINGS else verdict
        counts[verdict] += 1
        print(f"{verdict} {case.case_id}")
        for problem in problems:
            print(f"    {problem}")
    print(
        f"{path.name}: {len(cases)} case(s), {counts['PASS']} passed, {counts['REFUSED']} refused by feature id, "
        f"{counts['TODO']} marked Todo, {counts['READING']} taken by a reading, {counts['FAIL']} failed"
    )
    return tck.EXIT_FAILED if counts["FAIL"] else tck.EXIT_OK


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="openGQL TCK adapter")
    parser.add_argument("--count", action="store_true", help="check the pinned counts")
    parser.add_argument("--list", action="store_true", help="after the count check, print path|cases per feature")
    parser.add_argument("--feature", type=Path, help="run one feature file")
    parser.add_argument("--child", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    try:
        if args.child:
            return child_main()
        if args.count or args.list:
            paths = discover()
            files, definitions, cases = check_counts(paths)
            if args.count:
                print(f"openGQL TCK files {files}, definitions {definitions}, cases {cases}")
            if args.list:
                for path in paths:
                    print(f"{path.as_posix()}|{sum(1 for _ in expand(path))}")
            return tck.EXIT_OK
        if args.feature:
            return run_feature(args.feature, tck.find_library())
    except HarnessError as error:
        print(f"harness error: {error}", file=sys.stderr)
        return tck.EXIT_HARNESS
    parser.print_usage()
    return tck.EXIT_HARNESS


if __name__ == "__main__":
    sys.exit(main())
