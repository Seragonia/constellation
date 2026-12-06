"""Check that every requirement in the architecture registry names an executable test, and that tests define the
ids the subsystem files list."""

import functools
import re
import sys
from pathlib import Path

ARCHITECTURE_DIR = Path(__file__).resolve().parent.parent / "docs" / "architecture"
CN_TEST = re.compile(r"CN_TEST\(([a-z0-9_]+)\)")
# Java, Python and CMake-script tests carry their ids as CN_TEST markers in comments.
TEST_MARKERS = {
    ".c": CN_TEST,
    ".java": re.compile(r"(?://|/\*|^\s*\*).*?CN_TEST\(([a-z0-9_]+)\)"),
    ".py": re.compile(r"^\s*#.*?CN_TEST\(([a-z0-9_]+)\)"),
    ".cmake": re.compile(r"^\s*#.*?CN_TEST\(([a-z0-9_]+)\)"),
}
RECORD_ONLY = frozenset(f"R{number}" for number in range(47, 52))
REQUIREMENT_ID = re.compile(r"R\d+")
TEST_ID = re.compile(r"`([ufzsxbcm]_[a-z0-9_]+)`")
LATER_LAYER = "later layer"
OWNER_IDS_COLUMN = 1
REQUIREMENT_TESTS_COLUMN = 3


def split_sections(lines):
    """Map each level-two heading to the (line number, text) pairs below it."""
    sections = {}
    current = None
    for number, line in enumerate(lines, start=1):
        if line.startswith("## "):
            current = sections.setdefault(line[3:].strip(), [])
        elif current is not None:
            current.append((number, line))
    return sections


def table_rows(section):
    """Return (line number, cells) for each table row, leaving out the separator rows."""
    rows = []
    for number, line in section:
        stripped = line.strip()
        if not stripped.startswith("|"):
            continue
        cells = [cell.strip() for cell in stripped.strip("|").split("|")]
        if not all(cell and set(cell) <= set("-:") for cell in cells):
            rows.append((number, cells))
    return rows


def owners_by_test(section):
    """Map each test id of the registry's Tests section to the (owner file, line) pairs that list it."""
    owners = {}
    for number, cells in table_rows(section):
        if len(cells) > OWNER_IDS_COLUMN and cells[0].endswith(".md"):
            for test_id in TEST_ID.findall(cells[OWNER_IDS_COLUMN]):
                owners.setdefault(test_id, []).append((cells[0], number))
    return owners


def requirement_problems(section):
    problems = []
    for number, cells in table_rows(section):
        if len(cells) <= REQUIREMENT_TESTS_COLUMN or not REQUIREMENT_ID.fullmatch(cells[0]):
            continue
        requirement, tests = cells[0], cells[REQUIREMENT_TESTS_COLUMN]
        if requirement in RECORD_ONLY:
            if not tests.startswith("Record:"):
                problems.append(f"registry.md:{number}: {requirement} must name a record")
        elif not TEST_ID.search(tests):
            problems.append(f"registry.md:{number}: {requirement} has no executable test id")
    return problems


@functools.cache
def owner_test_ids(path):
    """Return the test ids named in the Tests section of one subsystem file."""
    lines = path.read_text(encoding="utf-8").splitlines()
    section = split_sections(lines).get("Tests", [])
    return frozenset(test_id for _, line in section for test_id in TEST_ID.findall(line))


def owner_problems(owners, architecture_dir):
    problems = []
    for test_id, entries in sorted(owners.items()):
        if len(entries) > 1:
            names = ", ".join(owner for owner, _ in entries)
            problems.append(f"registry.md:{entries[1][1]}: {test_id} has more than one owner file: {names}")
        for owner, number in entries:
            if test_id not in owner_test_ids(architecture_dir / owner):
                problems.append(f"registry.md:{number}: {test_id} is missing from the Tests section of {owner}")
    return problems


# Review records keep the ids of tests that later decisions removed.
HISTORY_FILES = {"decisions.md"}


def named_problems(architecture_dir, owners):
    problems = []
    for path in sorted(architecture_dir.glob("*.md")):
        if path.name in HISTORY_FILES:
            continue
        lines = path.read_text(encoding="utf-8").splitlines()
        for number, line in enumerate(lines, start=1):
            for test_id in TEST_ID.findall(line):
                if test_id not in owners:
                    problems.append(
                        f"{path.name}:{number}: {test_id} is not listed in the Tests section of registry.md"
                    )
    return problems


def test_files(tests_dir):
    """Return (path, marker pattern) for each test source, in path order."""
    paths = (path for suffix in TEST_MARKERS for path in tests_dir.rglob(f"*{suffix}"))
    return [(path, TEST_MARKERS[path.suffix]) for path in sorted(paths)]


def code_problems(tests_dir, owners):
    problems = []
    for path, marker in test_files(tests_dir):
        text = path.read_text(encoding="utf-8")
        for number, line in enumerate(text.splitlines(), start=1):
            for test_id in marker.findall(line):
                if test_id not in owners:
                    problems.append(
                        f"{path.as_posix()}:{number}: {test_id} is not listed in the Tests section of registry.md"
                    )
    return problems


def defined_test_ids(tests_dir):
    """Return the ids tests define: CN_TEST names, fuzz target files (z_) and model files (m_)."""
    ids = set()
    for path, marker in test_files(tests_dir):
        for line in path.read_text(encoding="utf-8").splitlines():
            ids.update(marker.findall(line))
        if path.suffix == ".c" and path.stem.startswith("z_"):
            ids.add(path.stem)
    ids.update(f"m_{path.stem}" for path in (tests_dir / "models").glob("*.c"))
    return ids


# The module that runs each test-id word; a word missing here is reported, so no id goes unchecked.
MODULES = "base os os_sim fmt mem sch buf tmp sm bt sort pc log txn ckpt val store plan exec opt lang alg fts vec io ld"
MODULES += " api cli bindings"
MODULE_OF = {m: m for m in MODULES.split()} | {
    "lob": "bt",
    "tree": "bt",
    "drain": "bt",
    "seq": "ckpt",
    "outcome": "ckpt",
    "recover": "ckpt",
    "recovery": "ckpt",
    "model": "store",
    "check": "store",
    "op": "exec",
    "fn": "exec",
    "path": "exec",
    "job": "alg",
    "sparql": "lang",
    "gremlin": "lang",
    "graphql": "lang",
    "cypher": "lang",
    "opencypher": "lang",
    "pgq": "lang",
    "bind": "lang",
    "search": "fts",
    "stats": "opt",
    "py": "bindings",
    "java": "bindings",
}
# Words whose tests run in harnesses outside tests/*.c.
HARNESS_WORDS = {"reuse", "sec", "tgen", "bench"}


def undefined_problems(architecture_dir, tests_dir, src_dir):
    """Report ids a Tests section lists that no test defines. A u_ or z_ id is checked once its module (the word after
    the prefix) has code in src; a line that says "later layer" names ids that a layer built later runs. Other kinds
    run in harnesses outside tests/*.c."""
    defined = defined_test_ids(tests_dir)
    modules = {path.name for path in src_dir.iterdir() if path.is_dir() and any(path.glob("*.c"))}
    problems = []
    for path in sorted(architecture_dir.glob("*.md")):
        if path.name in HISTORY_FILES or path.name == "registry.md":
            continue
        section = split_sections(path.read_text(encoding="utf-8").splitlines()).get("Tests", [])
        for number, line in section:
            if LATER_LAYER in line:
                continue
            for test_id in TEST_ID.findall(line):
                kind, word = test_id.split("_")[:2]
                if kind in ("u", "z") and word not in MODULE_OF and word not in HARNESS_WORDS:
                    problems.append(f"{path.name}:{number}: {test_id} names no module; add its word to MODULE_OF")
                checked = kind == "m" or (kind in ("u", "z") and MODULE_OF.get(word) in modules)
                if checked and test_id not in defined:
                    problems.append(f"{path.name}:{number}: {test_id} is listed but no test defines it")
    return problems


def check(architecture_dir):
    """Return one message per problem; an empty list means the registry is accepted."""
    lines = (architecture_dir / "registry.md").read_text(encoding="utf-8").splitlines()
    sections = split_sections(lines)
    if "Requirements" not in sections or "Tests" not in sections:
        return ["registry.md: the Requirements or the Tests section is missing"]
    owners = owners_by_test(sections["Tests"])
    problems = requirement_problems(sections["Requirements"])
    problems += owner_problems(owners, architecture_dir)
    problems += named_problems(architecture_dir, owners)
    tests_dir = architecture_dir.parent.parent / "tests"
    src_dir = architecture_dir.parent.parent / "src"
    if tests_dir.is_dir():
        problems += code_problems(tests_dir, owners)
        if src_dir.is_dir():
            problems += undefined_problems(architecture_dir, tests_dir, src_dir)
    return problems


def main(argv):
    architecture_dir = Path(argv[1]) if len(argv) > 1 else ARCHITECTURE_DIR
    problems = check(architecture_dir)
    for problem in problems:
        print(problem)
    if problems:
        print(f"trace: {len(problems)} problem(s)")
        return 1
    print("trace: registry.md accepted")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
