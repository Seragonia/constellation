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
        # check reads the tests of the tree two levels up.
        self.directory = Path(self.temp.name) / "docs" / "architecture"
        self.directory.mkdir(parents=True)

    def tearDown(self):
        trace.owner_test_ids.cache_clear()
        self.temp.cleanup()

    def check(self, requirement_rows, owner_rows, owner_sections):
        write_architecture(self.directory, requirement_rows, owner_rows, owner_sections)
        return trace.check(self.directory)

    def test_accepts_requirements_with_owned_test_ids_and_records(self):
        problems = self.check(
            "| R1 | Engine | 00-overview.md | `u_a_one` |\n"
            "| R47 | Priority | 00-overview.md | Record: the gates |\n",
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

    def test_record_is_allowed_only_for_three_rows(self):
        problems = self.check(
            "| R3 | Spilling | 01-memory.md | Record: the gates |\n" "| R47 | Priority | 00-overview.md | - |\n",
            "| 01-a.md | `u_a_one` |\n",
            {"01-a.md": ["u_a_one"]},
        )
        self.assertEqual(
            problems,
            [
                "registry.md:7: R3 has no executable test id",
                "registry.md:8: R47 must name a record",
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

    def check_tree(self, sources, listed):
        """Check a tree of sources whose registry lists the ids under one owner file."""
        architecture = self.directory / "docs" / "architecture"
        architecture.mkdir(parents=True)
        for name, text in sources.items():
            (self.directory / name).parent.mkdir(parents=True, exist_ok=True)
            (self.directory / name).write_text(text, encoding="utf-8")
        write_architecture(
            architecture,
            f"| R1 | Engine | 00-overview.md | `{listed[0]}` |\n",
            "| 04-format.md | " + ", ".join(f"`{test_id}`" for test_id in listed) + " |\n",
            {"04-format.md": listed},
        )
        return [problem.replace(f"{self.directory.as_posix()}/", "") for problem in trace.check(architecture)]

    def test_listed_id_without_a_test_and_test_without_a_listing_fail(self):
        problems = self.check_tree(
            {
                "tests/unit/fmt/codec.c": "CN_TEST(u_fmt_codec)\n\nCN_TEST(u_fmt_unlisted)\n",
                "tests/unit/fmt/fuzz/z_fmt_page.c": "",
                "tests/models/commit_queue.c": "",
            },
            ["u_fmt_codec", "z_fmt_page", "m_commit_queue", "u_fmt_missing", "m_gone"],
        )
        self.assertEqual(
            problems,
            [
                "tests/unit/fmt/codec.c:3: u_fmt_unlisted is not listed in the Tests section of registry.md",
                "registry.md:13: m_gone is listed but no test defines it",
                "registry.md:13: u_fmt_missing is listed but no test defines it",
            ],
        )

    def test_java_and_python_ids_come_from_comment_markers(self):
        problems = self.check_tree(
            {
                "tests/bindings/ConnTest.java": "// CN_TEST(u_java_open) CN_TEST(u_java_close)\nclass ConnTest {}\n",
                "tests/bindings/test_conn.py": "# CN_TEST(u_py_open)\nTEXT = 'CN_TEST(u_py_quoted)'\n",
            },
            ["u_java_open", "u_java_close", "u_py_open", "u_py_quoted"],
        )
        self.assertEqual(problems, ["registry.md:13: u_py_quoted is listed but no test defines it"])

    def test_cmake_defines_named_tests_and_conformance_families(self):
        problems = self.check_tree(
            {
                "tests/CMakeLists.txt": "",
                "src/api/CMakeLists.txt": "cn_add_test(u_api_exports COMMAND x)\n"
                "    cn_timed_test(c_gql_tck_${name} COMMAND x)\n"
                "cn_add_test(u_cli_${script} COMMAND x)\n"
                "# CN_TEST(x_fmt_run)\n",
            },
            ["u_api_exports", "c_gql_tck", "x_fmt_run"],
        )
        self.assertEqual(problems, [])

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
