"""CN_TEST(u_cli_read_error): a read that fails after a statement's first block, from -f and from redirected standard
input, exits non-zero and runs nothing of that statement; the input ending at the same byte runs it.

Usage: python cli_read_error.py <constellation program> <scratch directory>. The failure is a byte-range lock that
another handle holds on the script from the second block on: Windows refuses a read of a locked range.
"""

import msvcrt
import subprocess
import sys
import uuid
from pathlib import Path

BLOCK = 65536  # the CLI reads its inputs in blocks of one slab
RUNS = [("file", []), ("file", ["--continue-on-error"]), ("stdin", []), ("stdin", ["--continue-on-error"])]
COMMON = ["--memory-scope", "engine", "--memory", "64m", "--threads", "2", "--allow-unverified-fs"]


def cli(program, *args, stdin=None):
    return subprocess.run([program, *COMMON, *args], stdin=stdin, capture_output=True, check=False)


def run(program, db, script, how, flags):
    if how == "file":
        return cli(program, *flags, "--must-exist", "-f", str(script), str(db))
    with script.open("rb") as stdin:
        return cli(program, *flags, "--must-exist", str(db), stdin=stdin)


def prefixes(program, db):
    done = cli(program, "--must-exist", "--format", "csv", str(db), "MATCH (n:Prefix) RETURN count(n) AS c")
    assert done.returncode == 0, done.stderr
    return int(done.stdout.split()[1])


def main(program, scratch):
    scratch = Path(scratch)
    scratch.mkdir(parents=True, exist_ok=True)
    tag = uuid.uuid4().hex[:8]
    db = scratch / f"cli_read_error_{tag}.cndb"
    script = scratch / f"cli_read_error_{tag}.cy"
    prefix = b"CREATE (:Prefix)"
    # The first block ends inside the statement; the rest would make it invalid.
    script.write_bytes(b" " * (BLOCK - len(prefix)) + prefix + b" + 1;\n")
    failures = []
    try:
        assert cli(program, "--create", str(db), "RETURN 1").returncode == 0
        with script.open("rb+") as held:
            held.seek(BLOCK)
            msvcrt.locking(held.fileno(), msvcrt.LK_NBLCK, 16)
            for how, flags in RUNS:
                done = run(program, db, script, how, flags)
                if done.returncode == 0:
                    failures.append(f"{how} {flags}: a failed read exits 0")
                if prefixes(program, db) != 0:
                    failures.append(f"{how} {flags}: a failed read ran the statement it cut")
            held.seek(BLOCK)
            msvcrt.locking(held.fileno(), msvcrt.LK_UNLCK, 16)
        # The same first block as the whole input: its statement ends with the input and runs.
        with script.open("rb+") as cut:
            cut.truncate(BLOCK)
        for how, flags in RUNS:
            done = run(program, db, script, how, flags)
            if done.returncode != 0:
                failures.append(f"{how} {flags}: the input's end exits {done.returncode}: {done.stderr!r}")
        if prefixes(program, db) != len(RUNS):
            failures.append("the input's end did not run the statement it ended")
    finally:
        script.unlink(missing_ok=True)
        for leftover in scratch.glob(f"cli_read_error_{tag}.cndb*"):
            leftover.unlink()
    for failure in failures:
        print(failure)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:3]))
