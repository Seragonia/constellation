"""Writes src/base/ucd_table.h, the code point tables base compiles in, from the Unicode Character Database files in
downloads/ucd-17.0.0: XID_Start, XID_Continue, Alphabetic, Lowercase and Uppercase (DerivedCoreProperties.txt),
White_Space (PropList.txt), the
simple case folding (statuses C and S of CaseFolding.txt), the full upper and lower case mappings (UnicodeData.txt
simple mappings, replaced by the unconditional SpecialCasing.txt ones), the general category (UnicodeData.txt), the
script (Scripts.txt, with the names of PropertyValueAliases.txt) and the block (Blocks.txt). With --check it writes
nothing and fails when the checked-in file differs from what it would write.
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
UCD_DIR = ROOT / "downloads" / "ucd-17.0.0"
OUTPUT = ROOT / "src" / "base" / "ucd_table.h"
VERSION = "17.0.0"
PROPERTY_LINE = re.compile(r"^([0-9A-F]{4,6})(?:\.\.([0-9A-F]{4,6}))?\s*;\s*(\w+)")
FOLD_LINE = re.compile(r"^([0-9A-F]{4,6});\s*([CS]);\s*([0-9A-F]{4,6});")
BLOCK_LINE = re.compile(r"^([0-9A-F]{4,6})\.\.([0-9A-F]{4,6});\s*(.+?)\s*$")
PER_LINE = 6
CASE_SEQUENCE = 3
CATEGORY_ORDER = (
    "Lu", "Ll", "Lt", "Lm", "Lo", "Mn", "Mc", "Me", "Nd", "Nl", "No", "Pc", "Pd", "Ps", "Pe", "Pi", "Pf", "Po",
    "Sm", "Sc", "Sk", "So", "Zs", "Zl", "Zp", "Cc", "Cf", "Cs", "Co", "Cn",
)


def ranges_of(path, wanted):
    """The merged, sorted (first, last) ranges of the code points the file gives property wanted."""
    points = set()
    for line in path.read_text(encoding="utf-8").splitlines():
        match = PROPERTY_LINE.match(line)
        if match and match.group(3) == wanted:
            first = int(match.group(1), 16)
            last = int(match.group(2) or match.group(1), 16)
            points.update(range(first, last + 1))
    ranges = []
    for point in sorted(points):
        if ranges and ranges[-1][1] + 1 == point:
            ranges[-1][1] = point
        else:
            ranges.append([point, point])
    return ranges


def folds_of(path):
    """Runs (first, count, stride, delta): the count code points first, first + stride, ... fold to point + delta."""
    pairs = []
    for line in path.read_text(encoding="utf-8").splitlines():
        match = FOLD_LINE.match(line)
        if match:
            pairs.append((int(match.group(1), 16), int(match.group(3), 16)))
    pairs.sort()
    runs = []
    for point, folded in pairs:
        delta = folded - point
        if runs:
            first, count, stride, run_delta = runs[-1]
            gap = point - (first + (count - 1) * stride)
            if run_delta == delta and gap in (1, 2) and (count == 1 or gap == stride):
                runs[-1] = [first, count + 1, gap, delta]
                continue
        runs.append([point, 1, 1, delta])
    return runs


def case_maps(unicode_data, special_casing):
    """Code point -> (upper, lower), each a tuple of 1 to 3 code points: the simple mappings of UnicodeData.txt, replaced
    by the unconditional full mappings of SpecialCasing.txt (the lines with a condition field are skipped)."""
    maps = {}
    for line in unicode_data.read_text(encoding="utf-8").splitlines():
        fields = line.split(";")
        point = int(fields[0], 16)
        upper = int(fields[12], 16) if fields[12] else point
        lower = int(fields[13], 16) if fields[13] else point
        maps[point] = ((upper,), (lower,))
    for line in special_casing.read_text(encoding="utf-8").splitlines():
        body = line.split("#")[0].strip().rstrip(";")
        fields = [field.strip() for field in body.split(";")] if body else []
        if len(fields) != 4:
            continue
        lower = tuple(int(part, 16) for part in fields[1].split())
        upper = tuple(int(part, 16) for part in fields[3].split())
        maps[int(fields[0], 16)] = (upper, lower)
    return maps


def case_rows(maps, index):
    """Rows (code point, then its mapped code points padded with 0 to CASE_SEQUENCE) of the code points that the
    mapping at index (0 upper, 1 lower) changes, sorted by code point."""
    rows = []
    for point in sorted(maps):
        mapped = maps[point][index]
        if mapped == (point,):
            continue
        cells = [f"0x{code_point:06X}" for code_point in mapped]
        rows.append((f"0x{point:06X}",) + tuple(cells + ["0"] * (CASE_SEQUENCE - len(cells))))
    return rows


def categories_of(path):
    """(first, last, category name) of the listed code points of UnicodeData.txt; a First and a Last line are one range."""
    entries = []
    first = 0
    for line in path.read_text(encoding="utf-8").splitlines():
        fields = line.split(";")
        point = int(fields[0], 16)
        if fields[1].endswith(", First>"):
            first = point
        elif fields[1].endswith(", Last>"):
            entries.append((first, point, fields[2]))
        else:
            entries.append((point, point, fields[2]))
    return entries


def scripts_of(path):
    """(first, last, script long name) of the lines of Scripts.txt."""
    entries = []
    for line in path.read_text(encoding="utf-8").splitlines():
        match = PROPERTY_LINE.match(line)
        if match:
            first = int(match.group(1), 16)
            last = int(match.group(2) or match.group(1), 16)
            entries.append((first, last, match.group(3)))
    return entries


def blocks_of(path):
    """(first, last, block index) of the lines of Blocks.txt, and the block names in file order."""
    entries = []
    names = []
    for line in path.read_text(encoding="utf-8").splitlines():
        match = BLOCK_LINE.match(line)
        if match:
            entries.append((int(match.group(1), 16), int(match.group(2), 16), len(names)))
            names.append(match.group(3))
    return entries, names


def property_values(path, prefix):
    """(short, long) names of the PropertyValueAliases.txt lines that start with prefix, in file order."""
    values = []
    for line in path.read_text(encoding="utf-8").splitlines():
        fields = [field.strip() for field in line.split("#")[0].split(";")]
        if fields[0] == prefix:
            values.append((fields[1], fields[2]))
    return values


def runs_of(entries):
    """Sorted (first, last, value) runs of entries that do not overlap; runs that are adjacent and share a value merge."""
    runs = []
    for first, last, value in sorted(entries):
        if runs and first <= runs[-1][1]:
            raise SystemExit(f"overlapping ranges at U+{first:04X}")
        if runs and runs[-1][1] + 1 == first and runs[-1][2] == value:
            runs[-1][1] = last
        else:
            runs.append([first, last, value])
    return runs


def array(name, kind, rows):
    lines = [f"static const {kind} {name}[][{len(rows[0])}] = {{"]
    cells = ["{" + ", ".join(cell for cell in row) + "}," for row in rows]
    for start in range(0, len(cells), PER_LINE):
        lines.append("    " + " ".join(cells[start : start + PER_LINE]))
    lines.append("};")
    return lines


def strings(name, items):
    width = max(len(item) for item in items) + 1
    lines = [f"static const char {name}[][{width}] = {{"]
    cells = [f'"{item}",' for item in items]
    for start in range(0, len(cells), PER_LINE):
        lines.append("    " + " ".join(cells[start : start + PER_LINE]))
    lines.append("};")
    return lines


def render():
    derived = UCD_DIR / "DerivedCoreProperties.txt"
    ranges = {
        "ucd_xid_start": ranges_of(derived, "XID_Start"),
        "ucd_xid_continue": ranges_of(derived, "XID_Continue"),
        "ucd_alphabetic": ranges_of(derived, "Alphabetic"),
        "ucd_lowercase": ranges_of(derived, "Lowercase"),
        "ucd_uppercase": ranges_of(derived, "Uppercase"),
        "ucd_cased": ranges_of(derived, "Cased"),
        "ucd_case_ignorable": ranges_of(derived, "Case_Ignorable"),
        "ucd_white_space": ranges_of(UCD_DIR / "PropList.txt", "White_Space"),
    }
    lines = [f"/* Generated by tools/ucd_gen.py from the Unicode Character Database {VERSION}; do not edit. */"]
    lines.append("// clang-format off")
    for name, table in ranges.items():
        lines += array(name, "uint32_t", [(f"0x{a:06X}", f"0x{b:06X}") for a, b in table])
    folds = folds_of(UCD_DIR / "CaseFolding.txt")
    lines += array("ucd_fold", "int32_t", [(f"0x{a:06X}", str(n), str(s), str(d)) for a, n, s, d in folds])
    cases = case_maps(UCD_DIR / "UnicodeData.txt", UCD_DIR / "SpecialCasing.txt")
    lines += array("ucd_upper", "int32_t", case_rows(cases, 0))
    lines += array("ucd_lower", "int32_t", case_rows(cases, 1))

    aliases = UCD_DIR / "PropertyValueAliases.txt"
    listed = {short for short, _ in property_values(aliases, "gc")}
    if len(CATEGORY_ORDER) != 30 or not listed.issuperset(CATEGORY_ORDER):
        raise SystemExit("CATEGORY_ORDER is not the 30 general categories of PropertyValueAliases.txt")
    categories = runs_of(
        [(first, last, CATEGORY_ORDER.index(name)) for first, last, name in categories_of(UCD_DIR / "UnicodeData.txt")]
    )
    lines += array("ucd_category_runs", "uint32_t", [(f"0x{a:06X}", f"0x{b:06X}", str(v)) for a, b, v in categories])
    lines += strings("ucd_category_names", CATEGORY_ORDER)
    lines.append(f"#define UCD_CATEGORY_CN {CATEGORY_ORDER.index('Cn')}")

    scripts = property_values(aliases, "sc")
    script_index = {long: index for index, (_, long) in enumerate(scripts)}
    script_runs = runs_of(
        [(first, last, script_index[name]) for first, last, name in scripts_of(UCD_DIR / "Scripts.txt")]
    )
    lines += array("ucd_script_runs", "uint32_t", [(f"0x{a:06X}", f"0x{b:06X}", str(v)) for a, b, v in script_runs])
    lines += strings("ucd_script_long", [long for _, long in scripts])
    lines += strings("ucd_script_short", [short for short, _ in scripts])
    lines.append(f"#define UCD_SCRIPT_UNKNOWN {script_index['Unknown']}")

    block_entries, block_names = blocks_of(UCD_DIR / "Blocks.txt")
    block_runs = runs_of(block_entries)
    lines += array("ucd_block_runs", "uint32_t", [(f"0x{a:06X}", f"0x{b:06X}", str(v)) for a, b, v in block_runs])
    lines += strings("ucd_block_names", block_names)
    lines.append("// clang-format on")
    return "\n".join(lines) + "\n"


def main(argv):
    text = render()
    if argv[1:] == ["--check"]:
        if OUTPUT.read_bytes() != text.encode("utf-8"):
            print(f"{OUTPUT} differs from what tools/ucd_gen.py writes")
            return 1
        return 0
    OUTPUT.write_bytes(text.encode("utf-8"))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
