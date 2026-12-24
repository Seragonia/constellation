import contextlib
import importlib.util
import io
import json
import sys
import tempfile
import unittest
from pathlib import Path


def load_tool():
    path = Path(__file__).resolve().parents[2] / "tools" / "stackcheck.py"
    spec = importlib.util.spec_from_file_location("stackcheck_tool", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


stackcheck = load_tool()
Bounded = stackcheck.Bounded


def unit(source, *functions):
    """A unit whose functions are (name, frame size, callees), or with "internal" as a fourth item."""
    su_text = ""
    ir_text = ""
    for name, size, callees, *linkage in functions:
        su_text += f"{source}:1:{name}\t{size}\tstatic\n"
        ir_text += f"define {' '.join([*linkage, 'dso_local'])} i32 @{name}(i32 noundef %0) #0 {{\n"
        ir_text += "".join(f"  call i32 @{callee}(i32 noundef %0)\n" for callee in callees)
        ir_text += "  ret i32 0\n}\n"
    return stackcheck.Unit(source, su_text, ir_text)


def bounded(function, times):
    return Bounded(function, times, "a.c", "")


class ReadFramesTest(unittest.TestCase):
    def test_splits_location_from_the_right_so_drive_letters_survive(self):
        frames = stackcheck.read_frames("C:\\Program Files\\stdio.h:950:printf\t120\tstatic\n")
        self.assertEqual(frames, {"printf": stackcheck.Frame(120, False)})

    def test_marks_dynamic_frames(self):
        frames = stackcheck.read_frames("D:/x/main.c:10:main\t344\tdynamic\n")
        self.assertEqual(frames, {"main": stackcheck.Frame(344, True)})

    def test_unknown_kind_is_an_error(self):
        with self.assertRaises(ValueError):
            stackcheck.read_frames("D:/x/main.c:10:main\t344\tmystery\n")


class AnalyseTest(unittest.TestCase):
    def chain(self, limit=stackcheck.STACK_LIMIT_BYTES):
        return stackcheck.analyse(
            [unit("a.c", ("main", 100, ["mid"]), ("mid", 50, ["leaf"]), ("leaf", 30, []))], (), limit
        )

    def test_sums_frames_along_the_heaviest_path(self):
        self.assertEqual(self.chain(), (180, ["main 100", "mid 50", "leaf 30"], []))

    def test_path_at_the_limit_passes_and_one_byte_more_fails(self):
        self.assertEqual(self.chain(limit=180).problems, [])
        problems = self.chain(limit=179).problems
        self.assertEqual(len(problems), 1)
        self.assertIn("the heaviest path uses 180 bytes, above 179", problems[0])

    def test_heaviest_path_wins_over_a_longer_one(self):
        functions = [("top", 10, ["deep", "wide"]), ("deep", 5, ["leaf"]), ("leaf", 5, []), ("wide", 40, [])]
        result = stackcheck.analyse([unit("a.c", *functions)])
        self.assertEqual((result.total, result.path), (50, ["top 10", "wide 40"]))

    def test_dynamic_frame_is_reported(self):
        grow = unit("a.c", ("grow", 64, []))
        grow = grow._replace(su_text=grow.su_text.replace("static", "dynamic"))
        self.assertEqual(stackcheck.analyse([grow]).problems, ["grow: frame size is dynamic (VLA or alloca)"])

    def test_defined_function_without_frame_record_is_reported(self):
        lost = unit("a.c", ("main", 10, []))._replace(su_text="")
        self.assertEqual(stackcheck.analyse([lost]).problems, ["main: defined in the IR but has no stack record"])

    def test_external_callee_counts_nothing_and_indirect_call_adds_no_edge(self):
        ir_text = (
            "define dso_local i32 @main(i32 noundef %0) #0 {\n"
            '  %2 = call i32 (ptr, ...) @printf(ptr @"s")\n'
            "  %3 = call i32 %1(ptr noundef @taken)\n"
            "  %4 = call void @llvm.memcpy.p0.p0.i64(ptr %1, ptr %0, i64 8, i1 false)\n"
            "  ret i32 0\n}\n"
        )
        result = stackcheck.analyse([stackcheck.Unit("a.c", "a.c:1:main\t10\tstatic\n", ir_text)])
        self.assertEqual((result.total, result.problems), (10, []))
        self.assertNotIn("taken", " ".join(result.path))

    def test_copies_of_an_inline_function_take_the_larger_frame(self):
        result = stackcheck.analyse([unit("a.c", ("shared", 20, [])), unit("b.c", ("shared", 70, []))])
        self.assertEqual(result.total, 70)


class InternalFunctionTest(unittest.TestCase):
    def test_internal_functions_of_one_name_are_apart(self):
        first = unit("a.c", ("open", 10, ["step"]), ("step", 5, [], "internal"))
        second = unit("b.c", ("step", 7, ["open"], "internal"), ("run", 1, ["step"]))
        result = stackcheck.analyse([first, second])
        self.assertEqual(result, (23, ["run 1", "b.c:step 7", "open 10", "a.c:step 5"], []))


class RecursionTest(unittest.TestCase):
    ping_pong = unit(
        "a.c",
        ("main", 1, ["ping"]),
        ("ping", 10, ["pong"], "internal"),
        ("pong", 20, ["ping", "leaf"]),
        ("leaf", 3, []),
    )

    def test_each_cycle_is_reported_by_name(self):
        both = [self.ping_pong, unit("b.c", ("self", 5, ["self"]))]
        self.assertEqual(
            stackcheck.analyse(both).problems,
            ["recursion without a bound: a.c:ping, pong", "recursion without a bound: self"],
        )

    def test_bounded_function_multiplies_its_cycle(self):
        # pong, then ping and pong three times.
        result = stackcheck.analyse([self.ping_pong], [bounded("a.c:ping", 3)])
        self.assertEqual(result, (114, ["main 1", "{a.c:ping, pong} 110", "leaf 3"], []))

    def test_function_that_calls_only_itself(self):
        result = stackcheck.analyse([unit("a.c", ("self", 5, ["self"]))], [bounded("self", 4)])
        self.assertEqual((result.total, result.problems), (20, []))

    def test_bound_must_cut_every_cycle(self):
        three = unit("a.c", ("a", 1, ["b"]), ("b", 1, ["a", "c"]), ("c", 1, ["b"]))
        self.assertEqual(stackcheck.analyse([three], [bounded("a", 2)]).problems, ["recursion without a bound: b, c"])
        self.assertEqual(stackcheck.analyse([three], [bounded("b", 2)]).problems, [])

    def test_bound_of_a_function_in_no_cycle_is_reported(self):
        problems = stackcheck.analyse([unit("a.c", ("main", 1, []))], [bounded("main", 2), bounded("gone", 2)]).problems
        self.assertEqual(
            problems, ["gone: listed as bounded but in no cycle", "main: listed as bounded but in no cycle"]
        )

    def test_bound_whose_check_left_the_source_is_reported(self):
        with tempfile.TemporaryDirectory() as temp:
            Path(temp, "a.c").write_text("enum { DEPTH = 4 };", encoding="utf-8")
            kept, lost = Bounded("f", 4, "a.c", "DEPTH = 4 "), Bounded("g", 8, "a.c", "DEPTH = 8 ")
            problems = stackcheck.missing_checks([kept, lost], Path(temp))
        self.assertEqual(problems, ["g: a.c no longer holds 'DEPTH = 8 ', which bounds it to 8 calls"])


# Prints the .ll that stands beside the source, when it is called as the tool calls the compiler.
COMPILER = """
import sys
from pathlib import Path
assert "-S" in sys.argv and "-emit-llvm" in sys.argv and "-fstack-usage" not in sys.argv
print(Path(sys.argv[-1]).with_suffix(".ll").read_text(encoding="utf-8"))
"""


class MainTest(unittest.TestCase):
    def run_main(self, sources, *arguments):
        """Runs the tool on a tree of (target, unit) pairs."""
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve()
            compiler = root / "compiler.py"
            compiler.write_text(COMPILER, encoding="utf-8")
            commands = []
            for target, (name, su_text, ir_text) in sources:
                source = root / "src" / name
                source.parent.mkdir(parents=True, exist_ok=True)
                source.with_suffix(".ll").write_text(ir_text, encoding="utf-8")
                output = Path("CMakeFiles", f"{target}.dir", name + ".obj")
                su_path = root / output.with_suffix(".su")
                su_path.parent.mkdir(parents=True, exist_ok=True)
                su_path.write_text(su_text, encoding="utf-8")
                command = f'"{sys.executable}" "{compiler}" -fstack-usage -o {output} -c "{source}"'
                commands.append({"directory": str(root), "file": str(source), "command": command})
            (root / "compile_commands.json").write_text(json.dumps(commands), encoding="utf-8")
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                code = stackcheck.main(["stackcheck.py", *(arguments or [str(root)])], root, ())
            return code, output.getvalue()

    def test_passes_and_prints_the_path(self):
        code, output = self.run_main([("base", unit("base/a.c", ("main", 10, [])))])
        self.assertEqual((code, output), (0, "stackcheck: heaviest path 10 bytes of 196,608: main 10\n"))

    def test_problem_fails(self):
        code, output = self.run_main([("base", unit("base/a.c", ("main", 10, ["main"])))])
        self.assertEqual(code, 1)
        self.assertIn("stackcheck: recursion without a bound: main\n", output)

    def test_a_source_counts_once_and_the_simulated_os_never(self):
        name = "base/a.c"
        code, output = self.run_main(
            [
                ("unit_base", unit(name, ("main", 500, []))),
                ("base", unit(name, ("main", 10, []))),
                ("base_on_sim", unit(name, ("main", 600, []))),
                ("os_sim", unit("os_sim/b.c", ("other", 700, []))),
            ]
        )
        self.assertEqual(code, 0)
        self.assertIn("heaviest path 10 bytes", output)

    def test_build_without_engine_sources_is_refused(self):
        code, output = self.run_main([("os_sim", unit("os_sim/a.c", ("main", 10, [])))])
        self.assertEqual(code, 2)
        self.assertIn("compiles no engine source", output)

    def test_missing_build_directory_is_refused(self):
        code, _output = self.run_main([], "no such directory")
        self.assertEqual(code, 2)


if __name__ == "__main__":
    unittest.main()
