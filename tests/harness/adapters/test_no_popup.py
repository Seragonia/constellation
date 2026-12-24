"""x_harness_no_popup: the TCK child with a library whose dependency is missing and one that traps ends with no
dialog: the first as a harness error, the second as a failed case.

Usage: test_no_popup.py <library with a missing dependency> <library that traps>
"""

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import tck

# A hang net far above the second the child takes, so a busy machine never trips it.
DEADLINE_S = 120
LIBRARY_COUNT = 2  # the missing-dependency one, then the trapping one
LIBRARIES: list[Path] = []


def run_child(library: Path) -> subprocess.CompletedProcess[str]:
    with tempfile.TemporaryDirectory() as work:
        request = {"library": str(library), "out": str(Path(work) / "report.json"), "setup": []}
        # A dialog would hold the child open past the deadline, which fails the test with TimeoutExpired.
        return subprocess.run(
            [sys.executable, "-I", tck.__file__, "--child"],
            input=json.dumps(request),
            capture_output=True,
            encoding="utf-8",
            errors="replace",
            check=False,
            timeout=DEADLINE_S,
        )


class NoPopup(unittest.TestCase):
    def test_missing_dependency_is_a_harness_error(self) -> None:
        done = run_child(LIBRARIES[0])
        self.assertEqual(done.returncode, tck.EXIT_HARNESS, done.stderr)
        self.assertIn("cannot load", done.stderr)

    def test_trap_is_a_failed_case(self) -> None:
        done = run_child(LIBRARIES[1])
        self.assertNotIn(done.returncode, (tck.EXIT_OK, tck.EXIT_HARNESS), done.stderr)


if __name__ == "__main__":
    LIBRARIES[:] = [Path(arg) for arg in sys.argv[1 : 1 + LIBRARY_COUNT]]
    if len(LIBRARIES) != LIBRARY_COUNT or not all(path.is_file() for path in LIBRARIES):
        sys.exit("usage: test_no_popup.py <missing-dependency library> <trapping library>")
    unittest.main(argv=sys.argv[:1])
