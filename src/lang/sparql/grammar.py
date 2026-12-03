"""Writes grammar.c and grammar.h of the SPARQL front end from grammar.ebnf: token kinds, the keyword and punctuation
tables, the LL(1) parse tables and the production table c_sparql_grammar_cov runs. Fails on any LL(1) conflict. With
--check it writes nothing and fails when a checked-in file differs from what it would write.
"""

import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
SOURCE = HERE / "grammar.ebnf"

# Scanner tokens: the shared lang kinds, then the SPARQL term kinds from LANG_TOK_PUNCT (32).
SHARED = {
    "END": "LANG_TOK_END",
    "VAR": "LANG_TOK_VARIABLE",
    "IRIREF": "LANG_TOK_IRI",
    "STRING": "LANG_TOK_STRING",
    "INTEGER": "LANG_TOK_INTEGER",
}
TERMS = [
    "PNAME_NS",
    "PNAME_LN",
    "BLANK_NODE_LABEL",
    "LANGTAG",
    "NIL",
    "ANON",
    "DECIMAL",
    "DOUBLE",
    "INTEGER_POSITIVE",
    "DECIMAL_POSITIVE",
    "DOUBLE_POSITIVE",
    "INTEGER_NEGATIVE",
    "DECIMAL_NEGATIVE",
    "DOUBLE_NEGATIVE",
]
PUNCT_BASE = 48
KEYWORD_BASE = 256
NT_BASE = 1024
TOKEN = re.compile(r"\s*(?:('(?:[^']+)')|([A-Za-z_][A-Za-z0-9_]*)|(::=)|([()|?*+]))")


def fail(message):
    sys.exit(f"grammar.py: {message}")


def read_rules():
    rules, rule = [], None
    for number, line in enumerate(SOURCE.read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip() or line.startswith("#"):
            continue
        if not line[0].isspace():
            name, _, body = line.partition("::=")
            rule = {"name": name.strip(), "body": body.strip(), "line": number}
            rules.append(rule)
            continue
        key, _, value = line.strip().partition(":")
        if rule is None or key not in ("accept", "reject", "source"):
            fail(f"line {number}: unexpected text")
        rule[key] = value.strip()
    for rule in rules:
        for key in ("accept", "reject", "source"):
            if key not in rule:
                fail(f"{rule['name']}: no {key}")
    return rules


def tokenize(body):
    out, pos = [], 0
    while pos < len(body):
        match = TOKEN.match(body, pos)
        if not match:
            if body[pos:].strip():
                fail(f"cannot read: {body[pos:]}")
            break
        out.append(match.group(match.lastindex))
        pos = match.end()
    return out


class Grammar:
    def __init__(self, rules):
        self.named = [r["name"] for r in rules]
        self.productions = []  # (lhs, [symbols])
        self.nonterminals = list(self.named)
        self.terminals = set()
        for rule in rules:
            self.parse_body(rule["name"], tokenize(rule["body"]))

    def fresh(self, base):
        name = f"{base}#{len(self.nonterminals)}"
        self.nonterminals.append(name)
        return name

    def parse_body(self, lhs, tokens):
        pos = [0]

        def alternatives():
            alts = [sequence()]
            while pos[0] < len(tokens) and tokens[pos[0]] == "|":
                pos[0] += 1
                alts.append(sequence())
            return alts

        def sequence():
            seq = []
            while pos[0] < len(tokens) and tokens[pos[0]] not in ("|", ")"):
                item = primary()
                while pos[0] < len(tokens) and tokens[pos[0]] in ("?", "*", "+"):
                    item = self.repeat(lhs, item, tokens[pos[0]])
                    pos[0] += 1
                seq.append(item)
            return seq

        def primary():
            token = tokens[pos[0]]
            pos[0] += 1
            if token == "(":  # noqa: S105 - a grammar token, not a secret
                alts = alternatives()
                if pos[0] >= len(tokens) or tokens[pos[0]] != ")":
                    fail(f"{lhs}: missing )")
                pos[0] += 1
                group = self.fresh(lhs)
                for alt in alts:
                    self.productions.append((group, alt))
                return group
            if token.startswith("'"):
                self.terminals.add(token)
                return token
            if token.isupper():
                if token not in SHARED and token not in TERMS:
                    fail(f"{lhs}: unknown token {token}")
                self.terminals.add(token)
                return token
            if token not in self.named:
                fail(f"{lhs}: unknown production {token}")
            return token

        for alt in alternatives():
            self.productions.append((lhs, alt))
        if pos[0] != len(tokens):
            fail(f"{lhs}: unexpected {tokens[pos[0]]}")

    def repeat(self, lhs, item, op):
        name = self.fresh(lhs)
        if op == "?":
            self.productions += [(name, [item]), (name, [])]
        elif op == "*":
            self.productions += [(name, [item, name]), (name, [])]
        else:
            rest = self.repeat(lhs, item, "*")
            self.productions.append((name, [item, rest]))
        return name

    def is_terminal(self, symbol):
        return symbol in self.terminals or symbol == "END"

    def analyse(self):  # noqa: PLR0912, PLR0915 - the LL(1) FIRST, FOLLOW and table passes in order
        first = {n: set() for n in self.nonterminals}
        nullable = set()
        changed = True
        while changed:
            changed = False
            for lhs, rhs in self.productions:
                before = (len(first[lhs]), lhs in nullable)
                all_null = True
                for symbol in rhs:
                    if self.is_terminal(symbol):
                        first[lhs].add(symbol)
                        all_null = False
                        break
                    first[lhs] |= first[symbol]
                    if symbol not in nullable:
                        all_null = False
                        break
                if all_null:
                    nullable.add(lhs)
                changed |= before != (len(first[lhs]), lhs in nullable)
        follow = {n: set() for n in self.nonterminals}
        follow[self.named[0]].add("END")
        changed = True
        while changed:
            changed = False
            for lhs, rhs in self.productions:
                for i, symbol in enumerate(rhs):
                    if self.is_terminal(symbol):
                        continue
                    before = len(follow[symbol])
                    rest_null = True
                    for later in rhs[i + 1 :]:
                        if self.is_terminal(later):
                            follow[symbol].add(later)
                            rest_null = False
                            break
                        follow[symbol] |= first[later]
                        if later not in nullable:
                            rest_null = False
                            break
                    if rest_null:
                        follow[symbol] |= follow[lhs]
                    changed |= before != len(follow[symbol])
        table = {n: {} for n in self.nonterminals}
        conflicts = []
        for index, (lhs, rhs) in enumerate(self.productions):
            predict, all_null = set(), True
            for symbol in rhs:
                if self.is_terminal(symbol):
                    predict.add(symbol)
                    all_null = False
                    break
                predict |= first[symbol]
                if symbol not in nullable:
                    all_null = False
                    break
            if all_null:
                predict |= follow[lhs]
            for terminal in predict:
                if terminal in table[lhs] and table[lhs][terminal] != index:
                    conflicts.append(f"{lhs} on {terminal}: {self.productions[table[lhs][terminal]][1]} / {rhs}")
                table[lhs][terminal] = index
        if conflicts:
            fail("LL(1) conflicts:\n  " + "\n  ".join(sorted(set(conflicts))))
        return table


def c_string(text):
    return '"' + text.replace("\\", "\\\\").replace('"', '\\"') + '"'


def main():  # noqa: PLR0915 - writes the generated files in order
    rules = read_rules()
    grammar = Grammar(rules)
    table = grammar.analyse()
    literals = sorted(t[1:-1] for t in grammar.terminals if t.startswith("'"))
    keywords = sorted({w.upper() for w in literals if w[0].isalpha()} - {"A"})
    puncts = sorted((p for p in literals if not p[0].isalpha()), key=lambda p: (-len(p), p))
    kind = {f"'{p}'": PUNCT_BASE + i for i, p in enumerate(sorted(puncts))}
    kind.update({f"'{w}'": KEYWORD_BASE + keywords.index(w.upper()) for w in literals if w[0].isalpha() and w != "a"})
    kind["'a'"] = KEYWORD_BASE + len(keywords)
    for i, term in enumerate(TERMS):
        kind[term] = 32 + i
    shared_values = {"END": 1, "INTEGER": 4, "STRING": 6, "VAR": 8, "IRIREF": 9}
    kind.update(shared_values)
    terminal_count = KEYWORD_BASE + len(keywords) + 1
    if PUNCT_BASE + len(puncts) > KEYWORD_BASE or 32 + len(TERMS) > PUNCT_BASE:
        fail("token kind ranges overlap")

    def ident(text):
        return re.sub(r"[^A-Za-z0-9]+", "_", text).strip("_").upper()

    punct_names = {
        "{": "LBRACE",
        "}": "RBRACE",
        "(": "LPAREN",
        ")": "RPAREN",
        "[": "LBRACKET",
        "]": "RBRACKET",
        ".": "DOT",
        ";": "SEMICOLON",
        ",": "COMMA",
        "*": "STAR",
        "/": "SLASH",
        "|": "PIPE",
        "^": "HAT",
        "^^": "HAT_HAT",
        "?": "QUESTION",
        "+": "PLUS",
        "-": "DASH",
        "!": "BANG",
        "=": "EQ",
        "!=": "NE",
        "<": "LT",
        ">": "GT",
        "<=": "LE",
        ">=": "GE",
        "&&": "AND",
        "||": "OR",
    }
    for p in puncts:
        if p not in punct_names:
            fail(f"no name for punctuation {p}")

    nts = grammar.nonterminals
    nt_index = {n: i for i, n in enumerate(nts)}

    def symbol(s):
        return NT_BASE + nt_index[s] if s in nt_index else kind[s]

    h = [
        "/* Generated by grammar.py from grammar.ebnf; do not edit. */",
        "#ifndef CN_SPARQL_GRAMMAR_H",
        "#define CN_SPARQL_GRAMMAR_H",
        "",
        '#include "lang.h"',
        "",
        "/* SPARQL token kinds beyond the shared ones. */",
        "enum : uint16_t {",
    ]
    h += [f"    SPARQL_T_{t} = {32 + i}," for i, t in enumerate(TERMS)]
    h += [f"    SPARQL_T_{punct_names[p]} = {kind[repr_(p)]}," for p in sorted(puncts)]
    h += [f"    SPARQL_T_{ident(w)} = {KEYWORD_BASE + i}," for i, w in enumerate(keywords)]
    h += [
        f"    SPARQL_T_A = {kind[repr_('a')]},",
        f"    SPARQL_TERMINAL_COUNT = {terminal_count},",
        f"    SPARQL_NT_BASE = {NT_BASE},",
        f"    SPARQL_PUNCT_COUNT = {len(puncts)},",
        f"    SPARQL_KEYWORD_COUNT = {len(keywords)},",
        "};",
        "",
        "/* Syntax node kinds of the named productions, from LANG_AST_FRONTEND. */",
        "enum : uint16_t {",
    ]
    h += [f"    SPARQL_P_{ident(n)} = LANG_AST_FRONTEND + {i}," for i, n in enumerate(grammar.named)]
    h += [
        f"    SPARQL_PRODUCTION_COUNT = {len(grammar.named)},",
        "};",
        "",
        "/* A nonterminal: its entries (terminal, production) sorted by terminal, and its syntax node kind or 0. */",
        "struct sparql_nt {",
        "    uint16_t first_entry;",
        "    uint16_t entry_count;",
        "    uint16_t node_kind;",
        "};",
        "struct sparql_entry {",
        "    uint16_t terminal;",
        "    uint16_t production;",
        "};",
        "/* A production: its right-hand side in sparql_rhs, terminals below SPARQL_NT_BASE. */",
        "struct sparql_rule {",
        "    uint16_t rhs_start;",
        "    uint16_t rhs_len;",
        "};",
        "",
        "extern const struct sparql_nt sparql_nts[];",
        "extern const struct sparql_entry sparql_entries[];",
        "extern const struct sparql_rule sparql_rules[];",
        "extern const uint16_t sparql_rhs[];",
        "extern const struct lang_keyword sparql_keywords[];",
        "extern const uint32_t sparql_keyword_count;",
        "extern const struct lang_punct sparql_puncts[];",
        "extern const uint32_t sparql_punct_count;",
        "extern const struct lang_production sparql_grammar[];",
        "/* The text of a terminal for messages: its spelling, or the scanner token's name. */",
        "const char *sparql_terminal_name(uint16_t kind);",
        "",
        "#endif",
        "",
    ]

    c = ["/* Generated by grammar.py from grammar.ebnf; do not edit. */", '#include "grammar.h"', ""]
    entries, nt_rows = [], []
    for n in nts:
        row = sorted((symbol(t), p) for t, p in table[n].items())
        node = f"SPARQL_P_{ident(n)}" if n in grammar.named else "0"
        nt_rows.append(f"    {{{len(entries)}, {len(row)}, {node}}},")
        entries += row
    rhs, rule_rows = [], []
    for _, right in grammar.productions:
        rule_rows.append(f"    {{{len(rhs)}, {len(right)}}},")
        rhs += [symbol(s) for s in right]
    c += [
        "const struct sparql_nt sparql_nts[] = {",
        *nt_rows,
        "};",
        "",
        "const struct sparql_entry sparql_entries[] = {",
    ]
    c += [f"    {{{t}, {p}}}," for t, p in entries]
    c += [
        "};",
        "",
        "const struct sparql_rule sparql_rules[] = {",
        *rule_rows,
        "};",
        "",
        "const uint16_t sparql_rhs[] = {",
    ]
    c += ["   " + "".join(f" {v}," for v in rhs[i : i + 16]) for i in range(0, len(rhs), 16)]
    c += ["};", "", "const struct lang_keyword sparql_keywords[] = {"]
    c += [f"    {{{c_string(w)}, SPARQL_T_{ident(w)}, 1, 0}}," for w in keywords]
    c += [
        "};",
        f"const uint32_t sparql_keyword_count = {len(keywords)};",
        "",
        "const struct lang_punct sparql_puncts[] = {",
    ]
    c += [f"    {{{c_string(p)}, SPARQL_T_{punct_names[p]}}}," for p in puncts]
    c += [
        "};",
        f"const uint32_t sparql_punct_count = {len(puncts)};",
        "",
        "const struct lang_production sparql_grammar[] = {",
    ]
    for r in rules:
        c.append(f"    {{{c_string(r['name'])}, {c_string(r['body'])},")
        c.append(f"     {c_string(r['accept'])},")
        c.append(f"     {c_string(r['reject'])}, {c_string('SPARQL 1.1 ' + r['source'])}}},")
    c += ["};", "", "const char *sparql_terminal_name(uint16_t kind)", "{", "    switch (kind) {"]
    names = {kind[t]: (t[1:-1] if t.startswith("'") else t) for t in kind}
    names[kind["'a'"]] = "a"
    for k in sorted(names):
        c.append(f"    case {k}: return {c_string(names[k])};")
    c += ['    default: return "?";', "    }", "}", ""]
    write("grammar.h", "\n".join(h))
    write("grammar.c", "\n".join(c))


def repr_(literal):
    return f"'{literal}'"


CHECK = "--check" in sys.argv
DIFFERS = []


def write(name, text):
    path = HERE / name
    old = path.read_text(encoding="utf-8") if path.exists() else None
    if old == text:
        return
    if CHECK:
        DIFFERS.append(name)
    else:
        path.write_text(text, encoding="utf-8", newline="\n")


if __name__ == "__main__":
    main()
    if DIFFERS:
        sys.exit(f"grammar.py: out of date: {', '.join(DIFFERS)}")
