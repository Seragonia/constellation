"""Check that every requirement in the architecture registry names an executable test, that every id a subsystem file
names is defined by a test, and that every defined id is listed."""

import functools
import re
import sys
from pathlib import Path

ARCHITECTURE_DIR = Path(__file__).resolve().parent.parent / "docs" / "architecture"
CN_TEST = re.compile(r"CN_TEST\(([a-z0-9_]+)\)")
# Where a line's ids start: Java, Python and CMake tests carry theirs in comments.
MARKED_FROM = {
    ".c": re.compile(r"^"),
    ".java": re.compile(r"//|/\*|^\s*\*"),
    ".py": re.compile(r"^\s*#"),
    ".cmake": re.compile(r"^\s*#"),
    ".txt": re.compile(r"^\s*#"),
}
RECORD_ONLY = frozenset({"R8", "R45", "R47"})
REQUIREMENT_ID = re.compile(r"R\d+")
TEST_ID = re.compile(r"`([ufzsxbcm]_[a-z0-9_]+)`")
# A conformance suite registers one entry per case file, its id followed by a variable.
CMAKE_TEST = re.compile(
    r"^\s*cn_(?:add|timed)_test\(([ufzsxbcm]_[a-z0-9_]+(?=[\s)])|c_[a-z0-9_]+(?=_\$))", re.MULTILINE
)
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


def named_problems(architecture_dir, owners):
    problems = []
    for path in sorted([*architecture_dir.glob("[0-9]*.md"), *architecture_dir.glob("conventions.md")]):
        lines = path.read_text(encoding="utf-8").splitlines()
        for number, line in enumerate(lines, start=1):
            for test_id in TEST_ID.findall(line):
                if test_id not in owners:
                    problems.append(
                        f"{path.name}:{number}: {test_id} is not listed in the Tests section of registry.md"
                    )
    return problems


def marked_ids(path, text):
    """Return (path, line, id) for each CN_TEST name of a source."""
    found = []
    for number, line in enumerate(text.splitlines(), start=1):
        start = MARKED_FROM[path.suffix].search(line)
        if start:
            found += [(path, number, test_id) for test_id in CN_TEST.findall(line, start.start())]
    return found


def definitions(root):
    """Return (path, line, id) for each id defined: CN_TEST names, the tests CMake registers, the fuzz targets (z_) and
    the model files (m_)."""
    found = []
    for path in sorted((root / "tests").rglob("*")):
        if path.suffix not in MARKED_FROM or path.suffix == ".txt":
            continue
        found += marked_ids(path, path.read_text(encoding="utf-8"))
        if path.suffix == ".c" and path.stem.startswith("z_"):
            found.append((path, 1, path.stem))
        if path.suffix == ".c" and path.parent.name == "models":
            found.append((path, 1, f"m_{path.stem}"))
    for folder in ("src", "tests", "bindings"):
        for path in sorted((root / folder).rglob("CMakeLists.txt")):
            text = path.read_text(encoding="utf-8")
            found += marked_ids(path, text)
            for match in CMAKE_TEST.finditer(text):
                found.append((path, text.count("\n", 0, match.start(1)) + 1, match.group(1)))
    return found


def definition_problems(found, owners):
    """Report the defined ids the registry does not list, and the listed ids nothing defines."""
    problems = [
        f"{path.as_posix()}:{number}: {test_id} is not listed in the Tests section of registry.md"
        for path, number, test_id in found
        if test_id not in owners
    ]
    defined = {test_id for _, _, test_id in found}
    for test_id, entries in sorted(owners.items()):
        if test_id not in defined:
            problems.append(f"registry.md:{entries[0][1]}: {test_id} is listed but no test defines it")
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
    root = architecture_dir.parent.parent
    if (root / "tests").is_dir():
        problems += definition_problems(definitions(root), owners)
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
