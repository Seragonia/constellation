"""Generate gremlin_grammar.h and gremlin_grammar.c from TinkerPop's Gremlin.g4: the keyword table, the enum
tokens, the method signatures and the production table that c_gremlin_grammar_cov runs.

Usage: python gen_grammar.py <Gremlin.g4> <output directory>
"""

import re
import sys
from pathlib import Path

FAMILIES = {
    "traversalSourceSelfMethod_": "GREMLIN_FAMILY_SOURCE",
    "traversalSourceSpawnMethod_": "GREMLIN_FAMILY_SPAWN",
    "traversalMethod_": "GREMLIN_FAMILY_STEP",
    "traversalPredicate_": "GREMLIN_FAMILY_PREDICATE",
    "traversalTerminalMethod_": "GREMLIN_FAMILY_TERMINAL",
}

# Enum groups: the rule whose spellings form each group.
ENUM_GROUPS = {
    "GREMLIN_ENUM_T": "traversalT",
    "GREMLIN_ENUM_SCOPE": "traversalScope",
    "GREMLIN_ENUM_BARRIER": "traversalBarrier",
    "GREMLIN_ENUM_MERGE": "traversalMerge",
    "GREMLIN_ENUM_ORDER": "traversalOrder",
    "GREMLIN_ENUM_DIRECTION": "traversalDirection",
    "GREMLIN_ENUM_CARDINALITY": "traversalCardinality",
    "GREMLIN_ENUM_COLUMN": "traversalColumn",
    "GREMLIN_ENUM_POP": "traversalPop",
    "GREMLIN_ENUM_OPERATOR": "traversalOperator",
    "GREMLIN_ENUM_PICK": "traversalPick",
    "GREMLIN_ENUM_DT": "traversalDT",
    "GREMLIN_ENUM_GTYPE": "traversalGType",
    "GREMLIN_ENUM_WITH_KEY": "withOptionKeys",
    "GREMLIN_ENUM_WITH_VALUE": "withOptionsValues",
    "GREMLIN_ENUM_IO_VALUE": "ioOptionsValues",
}

# One accepted argument per slot kind, used to build the accepted input of each production.
SAMPLES = {
    "booleanLiteral": "true",
    "classType": "ReadOnlyStrategy",
    "classTypeList": "SubgraphStrategy",
    "dateLiteral": "datetime('2023-08-01T00:00:00Z')",
    "genericArgument": "1",
    "genericArgumentVarargs": "1",
    "genericLiteral": "1",
    "genericLiteralVarargs": "1",
    "genericMapArgument": "[a:1]",
    "genericMapNullableArgument": "[a:1]",
    "integerArgument": "2",
    "integerLiteral": "2",
    "nestedTraversal": "__.out()",
    "nestedTraversalList": "__.out()",
    "numericLiteral": "0.5",
    "stringArgument": "'a'",
    "stringLiteral": "'a'",
    "stringNullableArgument": "'a'",
    "stringNullableArgumentVarargs": "'a'",
    "stringNullableLiteral": "'a'",
    "stringNullableLiteralVarargs": "'b'",
    "traversalBiFunction": "Operator.sum",
    "traversalCardinality": "Cardinality.list",
    "traversalColumn": "Column.keys",
    "traversalComparator": "Order.desc",
    "traversalDT": "DT.day",
    "traversalDirection": "Direction.OUT",
    "traversalFunction": "T.id",
    "traversalGType": "GType.INT",
    "traversalMerge": "Merge.onCreate",
    "traversalOrder": "Order.asc",
    "traversalPop": "Pop.first",
    "traversalPredicate": "P.gt(1)",
    "traversalSackMethod": "Barrier.normSack",
    "traversalScope": "Scope.local",
    "traversalStrategy": "ReadOnlyStrategy",
    "traversalStrategyVarargs": "PartitionStrategy(partitionKey: 'p')",
    "traversalT": "T.label",
    "withOptionKeys|stringLiteral": "'a'",
    "withOptionsValues|ioOptionsValues|genericLiteral": "1",
}

# Inputs every alternative shares around its call, per family: (prefix, suffix).
CONTEXT = {
    "GREMLIN_FAMILY_SOURCE": ("g.", ".V()"),
    "GREMLIN_FAMILY_SPAWN": ("g.", ""),
    "GREMLIN_FAMILY_STEP": ("g.V().", ""),
    "GREMLIN_FAMILY_PREDICATE": ("g.V().has('a', ", ")"),
    "GREMLIN_FAMILY_TERMINAL": ("g.V().", ""),
}


def parser_rules(text):
    """Map each parser rule name to its alternatives, labels and comments removed."""
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL)
    text = re.sub(r"//[^\n]*", "", text)
    rules = {}
    for match in re.finditer(r"^\s*([a-z]\w*)\s*:(.*?);", text, flags=re.MULTILINE | re.DOTALL):
        body = re.sub(r"#\s*\w+", "", match.group(2))
        alternatives = []
        depth, start = 0, 0
        for i, ch in enumerate(body):
            depth += ch == "("
            depth -= ch == ")"
            if ch == "|" and depth == 0:
                alternatives.append(body[start:i])
                start = i + 1
        alternatives.append(body[start:])
        rules[match.group(1)] = [" ".join(a.split()) for a in alternatives]
    return rules


def keywords(text):
    """(token name, spelling) of every K_ token, plus the two traversal roots."""
    found = re.findall(r"^(K_\w+)\s*:\s*'([^']*)'\s*;", text, flags=re.MULTILINE)
    found += [("TRAVERSAL_ROOT", "g"), ("ANON_TRAVERSAL_ROOT", "__")]
    return sorted(found, key=lambda kw: kw[1].encode())


def slots(arguments):
    """The slot kinds of one alternative's argument list, each with whether it is optional."""
    out = []
    for part in re.finditer(r"\(COMMA (\w+)\)\?|\(([\w| ]+)\)|(\w+)", arguments):
        if part.group(1):
            out.append((part.group(1), True))
        elif part.group(2):
            out.append(("|".join(part.group(2).replace(" ", "").split("|")), False))
        elif part.group(3) != "COMMA":
            out.append((part.group(3), False))
    return out


def alternatives(rules):
    """(family, rule, keyword token, slots, text) for each method alternative, in grammar order."""
    out = []
    for rule, alts in rules.items():
        family = next((f for prefix, f in FAMILIES.items() if rule.startswith(prefix)), None)
        if family is None:
            continue
        for alt in alts:
            m = re.fullmatch(r"(?:\(K_\w+ DOT (K_\w+) \| K_\w+\)|(K_\w+)) LPAREN ?(.*?) ?RPAREN", alt)
            if m is None:
                sys.exit(f"unexpected alternative in {rule}: {alt}")
            out.append((family, rule, m.group(1) or m.group(2), slots(m.group(3)), alt))
    return out


def expand(rules, body):
    """Every token sequence a rule body spells, with rule references and (A | B) groups expanded."""
    group = re.search(r"\(([^()]*\|[^()]*)\)", body)
    if group:
        out = []
        for choice in group.group(1).split("|"):
            out += expand(rules, body[: group.start()] + choice.strip() + body[group.end() :])
        return out
    words = body.split()
    for i, word in enumerate(words):
        if word in rules and word != "genericLiteral":
            head, tail = " ".join(words[:i]), " ".join(words[i + 1 :])
            return [seq for alt in rules[word] for seq in expand(rules, f"{head} {alt} {tail}".strip())]
    return [words]


def enum_rows(rules):
    """(group, class token or None, member token, takes a value) for each enum spelling."""
    rows = []
    for group, rule in ENUM_GROUPS.items():
        for alt in rules[rule]:
            for seq in expand(rules, alt):
                call = seq[-3:] == ["LPAREN", "genericLiteral", "RPAREN"]
                words = seq[:-3] if call else seq
                if len(words) == 1:
                    rows.append((group, None, words[0], call))
                elif len(words) == len(["class", "DOT", "member"]) and words[1] == "DOT":
                    rows.append((group, words[0], words[2], call))
                else:
                    sys.exit(f"unexpected enum spelling in {rule}: {seq}")
    return rows


def enums(rows):
    lines = ["", "/* Enum spellings: class keyword (0 when written alone), member keyword, group, takes a value. */"]
    lines.append("static const struct gremlin_enum gremlin_enums[] = {")
    for group, cls, member, call in rows:
        lines.append(f"    {{{kw_enum(cls) if cls else 0}, {kw_enum(member)}, {group}, {int(call)}}},")
    lines.append("};")
    return lines


def kw_enum(token):
    return "GREMLIN_KW_" + token.removeprefix("K_")


SLOT_NAMES = {
    "withOptionKeys|stringLiteral": "WITH_KEY",
    "withOptionsValues|ioOptionsValues|genericLiteral": "WITH_VALUE",
}


def slot_enum(kind):
    name = SLOT_NAMES.get(kind) or re.sub(r"(?<=[a-z])(?=[A-Z])", "_", kind).upper()
    return "GREMLIN_SLOT_" + name


def c_string(text):
    return '"' + text.replace("\\", "\\\\").replace('"', '\\"') + '"'


def sample_call(spelling, slot_list):
    args = [SAMPLES[kind] for kind, _ in slot_list]
    return f"{spelling}({', '.join(args)})"


def enums_and_keywords(kws, kinds):
    lines = ["/* Generated by gen_grammar.py from TinkerPop 3.8.3 Gremlin.g4 (Apache-2.0); do not edit. */", ""]
    lines.append("enum gremlin_keyword : uint16_t {")
    lines += [f"    {kw_enum(name)} = LANG_TOK_KEYWORD + {i}," for i, (name, _) in enumerate(sorted(kws), start=1)]
    lines.append(f"    GREMLIN_KEYWORD_END = LANG_TOK_KEYWORD + {len(kws)}")
    lines.append("};")
    lines.append("")
    lines.append("enum gremlin_slot : uint8_t {")
    lines += [f"    {slot_enum(k)} = {i}," for i, k in enumerate(kinds, start=1)]
    lines.append("};")
    lines.append("")
    lines.append("static const struct lang_keyword gremlin_keywords[] = {")
    lines += [f"    {{{c_string(text_)}, {kw_enum(name)}, 1, 0}}," for name, text_ in kws]
    lines.append("};")
    return lines


def signatures(alts):
    lines = ["", "/* Slot kinds of every alternative, one after another; GREMLIN_SLOT_OPTIONAL marks (COMMA x)?. */"]
    lines.append("static const uint8_t gremlin_slots[] = {")
    starts, cursor = [], 0
    for *_, slot_list, _ in alts:
        starts.append(cursor)
        items = [slot_enum(k) + (" | GREMLIN_SLOT_OPTIONAL" if opt else "") for k, opt in slot_list]
        if items:
            lines.append("    " + ", ".join(items) + ",")
        cursor += len(slot_list)
    lines.append("};")
    lines.append("")
    lines.append("static const struct gremlin_alt gremlin_alts[] = {")
    for (family, _, token, slot_list, _), start in zip(alts, starts, strict=True):
        lines.append(f"    {{{kw_enum(token)}, {family}, {len(slot_list)}, {start}}},")
    lines.append("};")
    return lines


# Modulators that TinkerPop rejects unless a repeat() follows them.
REPEAT_MODULATORS = {"K_EMIT", "K_UNTIL", "K_TIMES"}


def productions(alts, spelling):
    lines = ["", "static const struct lang_production gremlin_grammar[] = {"]
    counts = {}
    for family, rule, token, slot_list, alt in alts:
        counts[rule] = counts.get(rule, 0) + 1
        prefix, suffix = CONTEXT[family]
        if token in REPEAT_MODULATORS:
            suffix += ".repeat(__.out())"
        call = sample_call(spelling[token], slot_list)
        accepted = prefix + call + suffix
        bad = f"{spelling[token]}({', '.join([*(SAMPLES[k] for k, _ in slot_list), 'g'])})"
        rejected = prefix + bad + suffix
        name = f"{rule}[{counts[rule]}]"
        lines.append(
            f"    {{{c_string(name)}, {c_string(rule + ' ::= ' + alt)}, {c_string(accepted)}, {c_string(rejected)},"
            ' "Gremlin.g4 3.8.3"},'
        )
    lines.append("};")
    return lines


def item_count(body):
    """Top-level items of an initializer body, strings skipped."""
    depth, count, in_string, escaped, item = 0, 0, False, False, False
    for ch in body:
        if in_string:
            in_string = not (ch == '"' and not escaped)
            escaped = ch == "\\" and not escaped
            continue
        if ch == '"':
            in_string, item = True, True
        elif ch == "{":
            depth, item = depth + 1, True
        elif ch == "}":
            depth -= 1
        elif ch == "," and depth == 0:
            count, item = count + 1, False
        elif not ch.isspace():
            item = True
    return count + (1 if item else 0)


def split_tables(lines):
    """The enums for the header, and the arrays as definitions with extern declarations and size constants."""
    head, decls, sizes, defs = [], [], [], []
    text = "\n".join(lines)
    pattern = re.compile(r"static const ([\w ]+?) (\w+)\[\] = \{(.*?)\n\};", re.S)
    pos = 0
    for match in pattern.finditer(text):
        head.append(text[pos : match.start()])
        pos = match.end()
        kind, name, body = match.groups()
        size = name.upper() + "_SIZE"
        sizes.append(f"    {size} = {item_count(body)},")
        decls.append(f"extern const {kind} {name}[{size}];")
        defs.append(f"const {kind} {name}[{size}] = {{{body}\n}};")
    head.append(text[pos:])
    return "".join(head).rstrip(), decls, sizes, defs


def main(argv):
    if len(argv) != len(["script", "grammar", "output"]):
        sys.exit(__doc__)
    text = Path(argv[1]).read_text(encoding="utf-8")
    kws = keywords(text)
    rules = parser_rules(text)
    alts = alternatives(rules)
    kinds = sorted({kind for *_, slot_list, _ in alts for kind, _ in slot_list})
    missing = [k for k in kinds if k not in SAMPLES]
    if missing:
        sys.exit(f"no sample for slot kinds: {missing}")
    lines = enums_and_keywords(kws, kinds) + enums(enum_rows(rules)) + signatures(alts) + productions(alts, dict(kws))
    head, decls, sizes, defs = split_tables(lines)
    banner = lines[0]
    header = [
        banner,
        "#ifndef CN_GREMLIN_GRAMMAR_H",
        "#define CN_GREMLIN_GRAMMAR_H",
        head.split("\n", 1)[1],
        "",
        "enum : uint32_t {",
        *sizes,
        "};",
        *decls,
        "",
        "#endif",
    ]
    out = Path(argv[2])
    (out / "gremlin_grammar.h").write_text("\n".join(header) + "\n", encoding="utf-8", newline="\n")
    source = [banner, '#include "gremlin_internal.h"', "", "\n\n".join(defs)]
    (out / "gremlin_grammar.c").write_text("\n".join(source) + "\n", encoding="utf-8", newline="\n")


if __name__ == "__main__":
    main(sys.argv)
