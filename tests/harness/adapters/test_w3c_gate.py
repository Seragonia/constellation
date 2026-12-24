"""x_harness_w3c_gate: a known W3C failure whose case crashes the child fails the gate, as an unknown failure does.

Usage: test_w3c_gate.py <library that traps>
"""

import contextlib
import io
import sys
import unittest
from pathlib import Path

import w3c

LIBRARY: list[Path] = []
CASE = "http://example.org/w3c-gate#crash"


class Gate(unittest.TestCase):
    def run_gate(self, known: dict[str, str]) -> tuple[int, str]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = w3c.gate([{"name": CASE}], known, str(LIBRARY[0]))
        return code, out.getvalue()

    def test_known_case_that_crashes_fails(self) -> None:
        code, out = self.run_gate({CASE: "wrong answer"})
        self.assertEqual(code, 1, out)
        self.assertIn(f"CRASH {CASE}", out)

    def test_unknown_case_that_crashes_fails(self) -> None:
        code, out = self.run_gate({})
        self.assertEqual(code, 1, out)
        self.assertIn(f"FAIL {CASE}", out)


if __name__ == "__main__":
    LIBRARY[:] = [Path(arg) for arg in sys.argv[1:2]]
    if len(LIBRARY) != 1 or not LIBRARY[0].is_file():
        sys.exit("usage: test_w3c_gate.py <trapping library>")
    unittest.main(argv=sys.argv[:1])
