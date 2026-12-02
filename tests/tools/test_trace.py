import contextlib
import importlib.util
import io
import tempfile
import unittest
from pathlib import Path


def load_tool():
    path = Path(__file__).resolve().parents[2] / "tools" / "trace.py"
    spec = importlib.util.spec_from_file_location("trace_tool", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


trace = load_tool()

REQUIREMENTS_HEADER = "| Id | Requirement | Met in | Tests |\n|---|---|---|---|\n"
TESTS_HEADER = "| Owner file | Test ids |\n|---|---|\n"


def write_architecture(directory, requirement_rows, owner_rows, owner_sections):
    """Write a registry and its subsystem files; owner_sections maps a file name to its Tests section ids."""
    registry = (
        "# Registry\n\n## Requirements\n\n"
        + REQUIREMENTS_HEADER
        + requirement_rows
        + "\n## Tests\n\n"
        + TESTS_HEADER
        + owner_rows
    )
    (directory / "registry.md").write_text(registry, encoding="utf-8")
    for name, test_ids in owner_sections.items():
        body = "\n".join(f"`{test_id}`" for test_id in test_ids)
        (directory / name).write_text(f"# Owner\n\n## Tests\n\n{body}\n", encoding="utf-8")


class TraceTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.directory = Path(self.temp.name)

    def tearDown(self):
        trace.owner_test_ids.cache_clear()
        self.temp.cleanup()

    def check(self, requirement_rows, owner_rows, owner_sections):
        write_architecture(self.directory, requirement_rows, owner_rows, owner_sections)
        return trace.check(self.directory)

    def test_accepts_requirements_with_owned_test_ids_and_records(self):
        problems = self.check(
            "| R1 | Engine | 00-overview.md | `u_a_one` |\n"
            "| R47 | Priority | 00-overview.md | Record: the review record |\n",
            "| 01-a.md | `u_a_one` |\n",
            {"01-a.md": ["u_a_one"]},
        )
        self.assertEqual(problems, [])

    def test_requirement_without_test_id_fails(self):
        problems = self.check(
            "| R2 | Compiler | conventions.md | - |\n",
            "| 01-a.md | `u_a_one` |\n",
            {"01-a.md": ["u_a_one"]},
        )
        self.assertEqual(problems, ["registry.md:7: R2 has no executable test id"])

    def test_record_is_allowed_only_for_rows_47_to_51(self):
        problems = self.check(
            "| R3 | Spilling | 01-memory.md | Record: the review |\n" "| R48 | Architecture | 00-overview.md | - |\n",
            "| 01-a.md | `u_a_one` |\n",
            {"01-a.md": ["u_a_one"]},
        )
        self.assertEqual(
            problems,
            [
                "registry.md:7: R3 has no executable test id",
                "registry.md:8: R48 must name a record",
            ],
        )

    def test_test_id_with_two_owner_files_fails(self):
        problems = self.check(
            "| R1 | Engine | 00-overview.md | `u_a_one` |\n",
            "| 01-a.md | `u_a_one` |\n| 02-b.md | `u_a_one` |\n",
            {"01-a.md": ["u_a_one"], "02-b.md": ["u_a_one"]},
        )
        self.assertEqual(problems, ["registry.md:14: u_a_one has more than one owner file: 01-a.md, 02-b.md"])

    def test_test_id_missing_from_owner_section_fails(self):
        problems = self.check(
            "| R1 | Engine | 00-overview.md | `u_a_one` |\n",
            "| 01-a.md | `u_a_one` |\n",
            {"01-a.md": []},
        )
        self.assertEqual(problems, ["registry.md:13: u_a_one is missing from the Tests section of 01-a.md"])

    def test_id_named_in_a_file_but_not_in_registry_fails(self):
        problems = self.check(
            "| R1 | Engine | 00-overview.md | `u_a_one` |\n",
            "| 01-a.md | `u_a_one` |\n",
            {"01-a.md": ["u_a_one"], "09-other.md": ["u_b_two"]},
        )
        self.assertEqual(
            problems,
            ["09-other.md:5: u_b_two is not listed in the Tests section of registry.md"],
        )

    def test_missing_sections_fail_with_one_message(self):
        (self.directory / "registry.md").write_text("# Registry\n", encoding="utf-8")
        self.assertEqual(
            trace.check(self.directory),
            ["registry.md: the Requirements or the Tests section is missing"],
        )

    def test_main_returns_exit_codes(self):
        write_architecture(
            self.directory,
            "| R1 | Engine | 00-overview.md | - |\n",
            "| 01-a.md | `u_a_one` |\n",
            {"01-a.md": ["u_a_one"]},
        )
        with contextlib.redirect_stdout(io.StringIO()):
            code = trace.main(["trace.py", str(self.directory)])
        self.assertEqual(code, 1)


if __name__ == "__main__":
    unittest.main()
