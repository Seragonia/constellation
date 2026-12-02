"""Self-tests for run.py: case files, matrix cells, library discovery, the skip path and the child protocol."""

import contextlib
import io
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

import run
from run import Cell, HarnessError, load_case

CASE_TEXT = """
id = "c_demo_match"
language = "opencypher"
query = "MATCH (n) RETURN n.id AS id"

[expect]
status = "ok"
columns = ["id"]
rows = [[1], [2]]
"""

FAKE_CHILD = """
import json
import sys

request = json.load(sys.stdin)
with open(sys.argv[1], encoding="utf-8") as source, open(request["out"], "w", encoding="utf-8") as target:
    target.write(source.read())
sys.exit(int(sys.argv[2]))
"""

GOOD_OUTPUT = '{"status": "ok", "columns": ["id"]}\n[1]\n[2]\n{"end": true}\n'


class CaseFileTests(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.root = Path(self.directory.name)

    def tearDown(self) -> None:
        self.directory.cleanup()

    def write_case(self, text: str, name: str = "c_demo_match.toml") -> Path:
        path = self.root / name
        path.write_text(textwrap.dedent(text), encoding="utf-8")
        return path

    def test_loads_case_and_expected_rows(self) -> None:
        case = load_case(self.write_case(CASE_TEXT))
        self.assertEqual(case.case_id, "c_demo_match")
        self.assertEqual(len(case.expected.rows), 2)
        self.assertEqual(case.expected.kind, "bag")

    def test_untagged_case_has_one_cell(self) -> None:
        cells = run.expand(load_case(self.write_case(CASE_TEXT)))
        self.assertEqual(cells, [run.DEFAULT_CELL])

    def test_threads_tag_expands_to_five_cells(self) -> None:
        case = load_case(self.write_case(CASE_TEXT.replace("query", 'tags = ["threads"]\nquery')))
        self.assertEqual(len(run.expand(case)), 5)

    def test_limit_and_rewrites_tags_multiply(self) -> None:
        case = load_case(self.write_case(CASE_TEXT.replace("query", 'tags = ["limit", "rewrites"]\nquery')))
        self.assertEqual(len(run.expand(case)), 8)

    def test_limit_axis_has_the_four_documented_cells(self) -> None:
        case = load_case(self.write_case(CASE_TEXT.replace("query", 'tags = ["limit"]\nquery')))
        labels = [cell.describe() for cell in run.expand(case)]
        self.assertEqual(
            labels,
            [f"threads=1 limit={limit} rewrites=on" for limit in ("minimum", "minimum+slab", "64MiB", "4GiB")],
        )

    def test_resolve_limit_uses_minimum_and_one_slab(self) -> None:
        def minimum(threads: int) -> int:
            return 32 * run.MIB * threads

        self.assertEqual(run.resolve_limit("minimum", 2, minimum), 64 * run.MIB)
        self.assertEqual(run.resolve_limit("minimum+slab", 2, minimum), 64 * run.MIB + run.SLAB_BYTES)
        self.assertEqual(run.resolve_limit("64MiB", 2, minimum), 64 * run.MIB)
        self.assertEqual(run.resolve_limit("4GiB", 2, minimum), 4 * run.GIB)

    def test_id_must_match_file_name(self) -> None:
        with self.assertRaises(HarnessError):
            load_case(self.write_case(CASE_TEXT, name="c_other.toml"))

    def test_unknown_tag_is_rejected(self) -> None:
        with self.assertRaises(HarnessError):
            load_case(self.write_case(CASE_TEXT.replace("query", 'tags = ["speed"]\nquery')))

    def test_unknown_key_is_rejected(self) -> None:
        with self.assertRaises(HarnessError):
            load_case(self.write_case(CASE_TEXT.replace("query", "colour = 1\nquery")))

    def test_unknown_language_is_rejected(self) -> None:
        with self.assertRaises(HarnessError):
            load_case(self.write_case(CASE_TEXT.replace("opencypher", "cobol")))

    def test_row_width_must_match_columns(self) -> None:
        with self.assertRaises(HarnessError):
            load_case(self.write_case(CASE_TEXT.replace("[[1], [2]]", "[[1, 2]]")))

    def test_error_table_needs_error_status(self) -> None:
        text = CASE_TEXT + '\n[expect.error]\ncode = "E1"\n'
        with self.assertRaises(HarnessError):
            load_case(self.write_case(text))

    def test_error_case_loads(self) -> None:
        text = CASE_TEXT.replace('status = "ok"', 'status = "error"').replace('columns = ["id"]\nrows = [[1], [2]]', "")
        text += '\n[expect.error]\ncode = "E1"\nphase = "compile"\n'
        case = load_case(self.write_case(text))
        self.assertEqual(case.expected.error.code, "E1")

    def test_find_library_none_without_build(self) -> None:
        self.assertIsNone(run.find_library({}, self.root))

    def test_find_library_uses_env_path(self) -> None:
        library = self.root / "constellation.dll"
        library.write_bytes(b"")
        self.assertEqual(run.find_library({"CN_LIBRARY": str(library)}, self.root), library)
        self.assertIsNone(run.find_library({"CN_LIBRARY": str(self.root / "missing.dll")}, self.root))


class MainTests(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.root = Path(self.directory.name)
        (self.root / "c_demo_match.toml").write_text(textwrap.dedent(CASE_TEXT), encoding="utf-8")

    def tearDown(self) -> None:
        self.directory.cleanup()

    def test_missing_library_skips_with_message(self) -> None:
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            code = run.main(["--cases", str(self.root), "--library", str(self.root / "missing.dll")])
        self.assertEqual(code, run.EXIT_SKIPPED)
        self.assertIn("SKIP: constellation library not found", output.getvalue())

    def test_no_cases_with_library_is_harness_error(self) -> None:
        library = self.root / "constellation.dll"
        library.write_bytes(b"")
        empty = self.root / "empty"
        empty.mkdir()
        with contextlib.redirect_stderr(io.StringIO()):
            code = run.main(["--cases", str(empty), "--library", str(library)])
        self.assertEqual(code, run.EXIT_HARNESS)

    def test_child_without_library_is_harness_error(self) -> None:
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(run.main(["--child"]), run.EXIT_HARNESS)


class ChildProtocolTests(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.root = Path(self.directory.name)
        self.case = load_case(self._write_case())
        self.cell = Cell(threads=1, limit="4GiB", rewrites=True)
        self.script = self.root / "fake_child.py"
        self.script.write_text(FAKE_CHILD, encoding="utf-8")

    def tearDown(self) -> None:
        self.directory.cleanup()

    def _write_case(self) -> Path:
        path = self.root / "c_demo_match.toml"
        path.write_text(textwrap.dedent(CASE_TEXT), encoding="utf-8")
        return path

    def _run(self, output: str, exit_code: int = 0) -> run.Outcome:
        payload = self.root / "payload.jsonl"
        payload.write_text(output, encoding="utf-8")
        command = [sys.executable, "-I", str(self.script), str(payload), str(exit_code)]
        return run.run_case(self.case, self.cell, library=self.root, command=command)

    def test_matching_output_passes(self) -> None:
        self.assertTrue(self._run(GOOD_OUTPUT).passed)

    def test_wrong_row_fails_with_problem(self) -> None:
        outcome = self._run(GOOD_OUTPUT.replace("[2]", "[3]"))
        self.assertFalse(outcome.passed)
        self.assertIn("1 row(s) differ", outcome.problems[0])

    def test_truncated_output_fails(self) -> None:
        outcome = self._run('{"status": "ok", "columns": ["id"]}\n[1]\n[2]\n')
        self.assertFalse(outcome.passed)
        self.assertIn("end marker", outcome.problems[0])

    def test_crash_is_a_case_failure(self) -> None:
        outcome = self._run("", exit_code=1)
        self.assertFalse(outcome.passed)
        self.assertIn("child exited with code 1", outcome.problems[0])

    def test_child_harness_error_stops_the_run(self) -> None:
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(HarnessError):
            self._run("", exit_code=run.EXIT_HARNESS)

    def test_malformed_line_fails_the_case(self) -> None:
        outcome = self._run('{"status": "ok", "columns": ["id"]}\nnot json\n')
        self.assertFalse(outcome.passed)
        self.assertIn("bad result", outcome.problems[0])


class HarnessCountsTests(unittest.TestCase):
    """x_harness_counts: suite file counts equal the pinned numbers, checked before any case executes."""

    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.root = Path(self.directory.name)
        suite = self.root / "features"
        suite.mkdir()
        for name in ("A.feature", "B.feature"):
            (suite / name).write_text("Feature: f\n", encoding="utf-8")
        self.pin = run.Pin(suite="demo", root="features", pattern="**/*.feature", files=2)

    def tearDown(self) -> None:
        self.directory.cleanup()

    def test_x_harness_counts_matching_pin_passes(self) -> None:
        run.check_pins([self.pin], self.root)

    def test_x_harness_counts_extra_file_stops_the_run(self) -> None:
        (self.root / "features" / "C.feature").write_text("Feature: f\n", encoding="utf-8")
        with self.assertRaises(HarnessError):
            run.check_pins([self.pin], self.root)

    def test_x_harness_counts_missing_suite_stops_the_run(self) -> None:
        with self.assertRaises(HarnessError):
            run.check_pins([run.Pin(suite="gone", root="absent", pattern="*.feature", files=1)], self.root)

    def test_x_harness_counts_unchecked_pin_key_is_rejected(self) -> None:
        pins = self.root / "pins.toml"
        pins.write_text(
            '[suites.demo]\nroot = "features"\npattern = "*.feature"\nfiles = 2\ndefinitions = 1\n', encoding="utf-8"
        )
        with self.assertRaises(HarnessError):
            run.load_pins(pins)

    def test_x_harness_counts_repository_pin_matches_tree(self) -> None:
        run.check_pins(run.load_pins(run.PIN_FILE), run.ROOT)


if __name__ == "__main__":
    unittest.main()
