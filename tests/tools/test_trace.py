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

    def test_listed_id_without_a_test_fails_unless_a_later_layer_runs_it(self):
        architecture = self.directory / "docs" / "architecture"
        architecture.mkdir(parents=True)
        for name, text in {
            "src/fmt/fmt.c": "",
            "tests/unit/fmt/codec.c": "CN_TEST(u_fmt_codec)\n",
            "tests/unit/fmt/fuzz/z_fmt_page.c": "",
            "tests/models/commit_queue.c": "",
        }.items():
            (self.directory / name).parent.mkdir(parents=True, exist_ok=True)
            (self.directory / name).write_text(text, encoding="utf-8")
        listed = ["u_fmt_codec", "z_fmt_page", "m_commit_queue", "u_fmt_missing", "m_gone", "u_bt_unbuilt", "x_fmt_run"]
        write_architecture(
            architecture,
            "| R1 | Engine | 00-overview.md | `u_fmt_codec` |\n",
            "| 04-format.md | " + ", ".join(f"`{test_id}`" for test_id in [*listed, "u_fmt_owned"]) + " |\n",
            {"04-format.md": listed},
        )
        with (architecture / "04-format.md").open("a", encoding="utf-8") as owner:
            owner.write("`u_fmt_owned` (later layer: needs trees)\n")
        self.assertEqual(
            trace.check(architecture),
            [
                "04-format.md:8: u_fmt_missing is listed but no test defines it",
                "04-format.md:9: m_gone is listed but no test defines it",
            ],
        )

    def test_java_and_python_ids_come_from_comment_markers(self):
        architecture = self.directory / "docs" / "architecture"
        architecture.mkdir(parents=True)
        for name, text in {
            "src/api/api.c": "",
            "src/bindings/jni.c": "",
            "src/cli/cli.c": "",
            "src/lang/lang.c": "",
            "tests/bindings/ConnTest.java": "// CN_TEST(u_java_open)\nclass ConnTest {}\n",
            "tests/bindings/test_conn.py": "# CN_TEST(u_py_open)\nTEXT = 'CN_TEST(u_py_quoted)'\n",
            "tests/unit/cli/shell.c": "CN_TEST(u_cli_history)\n",
        }.items():
            (self.directory / name).parent.mkdir(parents=True, exist_ok=True)
            (self.directory / name).write_text(text, encoding="utf-8")
        listed = ["u_java_open", "u_py_open", "u_cli_history", "u_cli_missing", "u_gremlin_missing", "u_py_quoted"]
        write_architecture(
            architecture,
            "| R1 | Engine | 00-overview.md | `u_java_open` |\n",
            "| 20-c-api.md | " + ", ".join(f"`{test_id}`" for test_id in listed) + " |\n",
            {"20-c-api.md": listed},
        )
        self.assertEqual(
            trace.check(architecture),
            [
                "20-c-api.md:8: u_cli_missing is listed but no test defines it",
                "20-c-api.md:9: u_gremlin_missing is listed but no test defines it",
                "20-c-api.md:10: u_py_quoted is listed but no test defines it",
            ],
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
