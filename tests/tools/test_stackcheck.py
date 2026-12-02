import contextlib
import importlib.util
import io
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


def su(*records):
    return "".join(f"{location}\t{size}\t{kind}\n" for location, size, kind in records)


def function(name, *callees):
    body = "".join(f"  call i32 @{callee}(i32 noundef %0)\n" for callee in callees)
    return f"define dso_local i32 @{name}(i32 noundef %0) #0 {{\n{body}  ret i32 0\n}}\n"


class ReadFramesTest(unittest.TestCase):
    def test_splits_location_from_the_right_so_drive_letters_survive(self):
        frames = stackcheck.read_frames("C:\\Program Files\\stdio.h:950:printf\t120\tstatic\n")
        self.assertEqual(frames, [("printf", stackcheck.Frame(120, False))])

    def test_marks_dynamic_frames(self):
        frames = stackcheck.read_frames("D:/x/main.c:10:main\t344\tdynamic\n")
        self.assertEqual(frames, [("main", stackcheck.Frame(344, True))])

    def test_unknown_kind_is_an_error(self):
        with self.assertRaises(ValueError):
            stackcheck.read_frames("D:/x/main.c:10:main\t344\tmystery\n")


class AnalyseTest(unittest.TestCase):
    def chain(self, limit=stackcheck.STACK_LIMIT_BYTES):
        su_text = su(("a.c:1:main", 100, "static"), ("a.c:2:mid", 50, "static"), ("a.c:3:leaf", 30, "static"))
        ir_text = function("main", "mid") + function("mid", "leaf") + function("leaf")
        return stackcheck.analyse([su_text], [ir_text], limit=limit)

    def test_sums_frames_along_the_longest_path(self):
        result = self.chain()
        self.assertEqual(result.total, 180)
        self.assertEqual(result.path, ["main", "mid", "leaf"])
        self.assertEqual(result.problems, [])

    def test_path_at_the_limit_passes_and_one_byte_more_fails(self):
        self.assertEqual(self.chain(limit=180).problems, [])
        problems = self.chain(limit=179).problems
        self.assertEqual(len(problems), 1)
        self.assertIn("the longest path uses 180 bytes, above 179", problems[0])

    def test_longest_path_wins_over_a_heavier_single_frame(self):
        su_text = su(("a.c:1:top", 10, "static"), ("a.c:2:deep", 5, "static"), ("a.c:3:wide", 40, "static"))
        ir_text = function("top", "deep", "wide") + function("deep") + function("wide")
        result = stackcheck.analyse([su_text], [ir_text])
        self.assertEqual(result.total, 50)
        self.assertEqual(result.path, ["top", "wide"])

    def test_cycle_is_reported(self):
        su_text = su(("a.c:1:ping", 10, "static"), ("a.c:2:pong", 10, "static"))
        ir_text = function("ping", "pong") + function("pong", "ping")
        problems = stackcheck.analyse([su_text], [ir_text]).problems
        self.assertEqual(problems, ["the call graph has a cycle, or a call into one: ping, pong"])

    def test_dynamic_frame_is_reported(self):
        su_text = su(("a.c:1:grow", 64, "dynamic"))
        problems = stackcheck.analyse([su_text], [function("grow")]).problems
        self.assertEqual(problems, ["grow: frame size is dynamic (VLA or alloca)"])

    def test_defined_function_without_frame_record_is_reported(self):
        su_text = su(("a.c:1:main", 10, "static"))
        ir_text = function("main", "missing") + function("missing")
        problems = stackcheck.analyse([su_text], [ir_text]).problems
        self.assertEqual(problems, ["missing: defined in the IR but has no stack record"])

    def test_external_callee_counts_nothing_and_indirect_call_adds_no_edge(self):
        su_text = su(("a.c:1:main", 10, "static"))
        ir_text = (
            "define dso_local i32 @main(i32 noundef %0) #0 {\n"
            '  %2 = call i32 (ptr, ...) @printf(ptr @"s")\n'
            "  %3 = call i32 %1(i32 noundef %0)\n"
            "  %4 = call void @llvm.memcpy.p0.p0.i64(ptr %1, ptr %0, i64 8, i1 false)\n"
            "  ret i32 0\n}\n"
        )
        result = stackcheck.analyse([su_text], [ir_text])
        self.assertEqual((result.total, result.path, result.problems), (10, ["main", "printf"], []))

    def test_copies_of_one_name_take_the_larger_frame(self):
        first = su(("a.c:1:shared", 20, "static"))
        second = su(("b.c:1:shared", 70, "static"))
        result = stackcheck.analyse([first, second], [function("shared")])
        self.assertEqual(result.total, 70)


class MainTest(unittest.TestCase):
    def run_main(self, files):
        with tempfile.TemporaryDirectory() as temp:
            paths = []
            for name, text in files.items():
                path = Path(temp, name)
                path.write_text(text, encoding="utf-8")
                paths.append(str(path))
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                code = stackcheck.main(["stackcheck.py", *paths])
            return code, output.getvalue()

    def test_passes_and_prints_the_path(self):
        code, output = self.run_main(
            {"main.su": su(("a.c:1:main", 10, "static")), "main.ll": function("main")},
        )
        self.assertEqual(code, 0)
        self.assertIn("longest path 10 bytes", output)

    def test_missing_call_graph_is_refused(self):
        code, output = self.run_main({"main.su": su(("a.c:1:main", 10, "static"))})
        self.assertEqual(code, 2)
        self.assertIn("needs .su frame records", output)
        self.assertIn("found 1 and 0", output)


if __name__ == "__main__":
    unittest.main()
