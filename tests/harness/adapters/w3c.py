"""W3C rdf-tests adapter: reads the test manifests with its own small Turtle reader (never the engine's) and lists the
cases reachable from the top-level manifests. `python w3c.py syntax ROOT OUT` writes the SPARQL syntax cases as
tab-separated lines (kind, file, name), kind being query+, query-, update+ or update-, for c_sparql_w3c_syntax.
`python w3c.py evaluation ROOT OUT` writes the evaluation cases' query and update files the same way, kind query or
update, for c_sparql_w3c_lower. `python w3c.py rdf MANIFEST OUT` lists the cases of one RDF syntax manifest, for
u_io_ttl_w3c.
"""

import re
import sys
from pathlib import Path

MF = "http://www.w3.org/2001/sw/DataAccess/tests/test-manifest#"
RDF = "http://www.w3.org/1999/02/22-rdf-syntax-ns#"
DAWGT = "http://www.w3.org/2001/sw/DataAccess/tests/test-dawg#"
QT = "http://www.w3.org/2001/sw/DataAccess/tests/test-query#"
UT = "http://www.w3.org/2009/sparql/tests/test-update#"
EVALUATION_KINDS = {
    MF + "QueryEvaluationTest": "query",
    MF + "UpdateEvaluationTest": "update",
}
SYNTAX_KINDS = {
    MF + "PositiveSyntaxTest": "query+",
    MF + "NegativeSyntaxTest": "query-",
    MF + "PositiveSyntaxTest11": "query+",
    MF + "NegativeSyntaxTest11": "query-",
    MF + "PositiveUpdateSyntaxTest11": "update+",
    MF + "NegativeUpdateSyntaxTest11": "update-",
}
TOP_MANIFESTS = (
    "sparql/sparql10/manifest-syntax.ttl",
    "sparql/sparql10/manifest-evaluation.ttl",
    "sparql/sparql11/manifest-all.ttl",
)
TOKEN = re.compile(
    r"""\s*(?:
    (?P<comment>\#[^\n]*)
  | (?P<iri><[^>]*>)
  | (?P<string>\"\"\"(?:[^"\\]|\\.|"(?!""))*\"\"\"|'''(?:[^'\\]|\\.|'(?!''))*'''
               |"(?:[^"\\\n]|\\.)*"|'(?:[^'\\\n]|\\.)*')
  | (?P<directive>@prefix|@base|PREFIX\b|BASE\b)
  | (?P<lang>@[A-Za-z]+(?:-[A-Za-z0-9]+)*)
  | (?P<punct>\^\^|[.;,()\[\]])
  | (?P<number>[+-]?(?:\d+\.?\d*(?:[eE][+-]?\d+)?|\.\d+(?:[eE][+-]?\d+)?))
  | (?P<bnode>_:[A-Za-z0-9_.-]*[A-Za-z0-9_-])
  | (?P<pname>(?:[A-Za-z][A-Za-z0-9_.-]*)?:(?:[A-Za-z0-9_:%-]|\\.)*(?:[A-Za-z0-9_:.%-]|\\.)*)
  | (?P<word>[A-Za-z]+)
    )""",
    re.VERBOSE,
)
ESCAPES = {"t": "\t", "b": "\b", "n": "\n", "r": "\r", "f": "\f", '"': '"', "'": "'", "\\": "\\"}


class TurtleError(Exception):
    """A manifest the reader cannot read: the run stops before any case."""


def resolve(base, ref):
    """RFC 3986 reference resolution, enough for manifest references (relative paths, fragments, absolute IRIs)."""
    if re.match(r"^[A-Za-z][A-Za-z0-9+.-]*:", ref):
        return ref
    if ref.startswith("#") or ref == "":
        return base.split("#")[0] + ref
    directory = base.split("#")[0].rsplit("/", 1)[0]
    parts = []
    for part in (directory + "/" + ref).split("/"):
        if part == "..":
            parts.pop()
        elif part != ".":
            parts.append(part)
    return "/".join(parts)


def unescape(body):
    out, i = [], 0
    while i < len(body):
        c = body[i]
        if c != "\\":
            out.append(c)
            i += 1
        elif body[i + 1] in "uU":
            width = 4 if body[i + 1] == "u" else 8
            out.append(chr(int(body[i + 2 : i + 2 + width], 16)))
            i += 2 + width
        else:
            out.append(ESCAPES[body[i + 1]])
            i += 2
    return "".join(out)


def read_turtle(path, base):  # noqa: PLR0915 - one reader with its token helpers as closures
    """The triples of a Turtle file as (subject, predicate, object); IRIs as strings, blank nodes as '_:n', literals
    as ('literal', text)."""
    text = Path(path).read_text(encoding="utf-8")
    tokens, pos = [], 0
    while pos < len(text):
        match = TOKEN.match(text, pos)
        if not match or match.end() == pos:
            if text[pos:].strip():
                raise TurtleError(f"{path}: cannot read at {text[pos : pos + 40]!r}")
            break
        pos = match.end()
        if match.lastgroup != "comment":
            tokens.append((match.lastgroup, match.group(match.lastgroup)))
    prefixes, triples, counter, index = {}, [], [0], [0]

    def take():
        token = tokens[index[0]]
        index[0] += 1
        return token

    def peek():
        return tokens[index[0]] if index[0] < len(tokens) else (None, None)

    def fresh():
        counter[0] += 1
        return f"_:b{counter[0]}"

    def term(token):  # noqa: PLR0911, PLR0912 - one branch per Turtle term form
        kind, value = token
        if kind == "iri":
            return resolve(base, unescape(value[1:-1]))
        if kind == "pname":
            prefix, _, local = value.partition(":")
            if prefix not in prefixes:
                raise TurtleError(f"{path}: unknown prefix {prefix}")
            return prefixes[prefix] + re.sub(r"\\(.)", r"\1", local)
        if kind == "bnode":
            return value
        if kind == "word" and value == "a":
            return RDF + "type"
        if kind == "word" and value in ("true", "false"):
            return ("literal", value)
        if kind == "number":
            return ("literal", value)
        if kind == "string":
            quote = 3 if value[:3] in ('"""', "'''") else 1
            literal = ("literal", unescape(value[quote:-quote]))
            if peek()[0] == "lang":
                take()
            elif peek() == ("punct", "^^"):
                take()
                term(take())
            return literal
        if value == "[":
            node = fresh()
            if peek() != ("punct", "]"):
                predicates(node)
            expect("]")
            return node
        if value == "(":
            head = RDF + "nil"
            items = []
            while peek() != ("punct", ")"):
                items.append(term(take()))
            take()
            for item in reversed(items):
                cell = fresh()
                triples.append((cell, RDF + "first", item))
                triples.append((cell, RDF + "rest", head))
                head = cell
            return head
        raise TurtleError(f"{path}: unexpected {value!r}")

    def expect(value):
        if take() != ("punct", value):
            raise TurtleError(f"{path}: expected {value!r}")

    def predicates(subject):
        while True:
            predicate = term(take())
            while True:
                triples.append((subject, predicate, term(take())))
                if peek() != ("punct", ","):
                    break
                take()
            if peek() != ("punct", ";"):
                return
            while peek() == ("punct", ";"):
                take()
            if peek() in (("punct", "."), ("punct", "]")):
                return

    while index[0] < len(tokens):
        kind, value = take()
        if kind == "directive":
            name = take()[1] if value.lower().endswith("prefix") else None
            iri = term(take())
            if name is not None:
                prefixes[name[:-1]] = iri
            else:
                base = iri
            if value.startswith("@"):
                expect(".")
            continue
        subject = term((kind, value))
        if peek() != ("punct", "."):
            predicates(subject)
        expect(".")
    return triples


def collection(triples, head):
    items = []
    while head != RDF + "nil":
        items.append(next(o for s, p, o in triples if s == head and p == RDF + "first"))
        head = next(o for s, p, o in triples if s == head and p == RDF + "rest")
    return items


def cases(root):
    """(kind, file, name, approval) of every test reachable from the top-level manifests, in manifest order."""
    root = Path(root)
    seen, out = set(), []
    pending = [(root / top).resolve().as_uri() for top in TOP_MANIFESTS]
    while pending:
        manifest = pending.pop(0)
        if manifest in seen:
            continue
        seen.add(manifest)
        path = manifest.removeprefix("file:///")
        triples = read_turtle(path, manifest)
        for _, p, o in triples:
            if p == MF + "include":
                pending += [i for i in collection(triples, o) if i not in seen]
        for _, p, o in triples:
            if p != MF + "entries":
                continue
            for entry in collection(triples, o):
                props = {}
                for s2, p2, o2 in triples:
                    if s2 == entry:
                        props.setdefault(p2, o2)
                kind = props.get(RDF + "type")
                action = props.get(MF + "action")
                if isinstance(action, str) and action.startswith("_:"):
                    action = next(
                        (o2 for s2, p2, o2 in triples if s2 == action and p2 in (QT + "query", UT + "request")), action
                    )
                approval = props.get(DAWGT + "approval", "")
                out.append((kind, action, entry, approval))
    return out


RDFT = "http://www.w3.org/ns/rdftest#"
RDF_KINDS = {"PositiveSyntax": "+", "NegativeSyntax": "-", "Eval": "=", "NegativeEval": "-"}


def rdf_cases(manifest_path, out_path):
    """The cases of one RDF syntax manifest (Turtle, TriG, N-Triples, N-Quads) as lines of kind (+, - or =), the
    input file, the expected N-Triples or N-Quads file (or -), the base IRI the input is read with, and the name."""
    manifest = Path(manifest_path).resolve()
    triples = read_turtle(str(manifest), manifest.as_uri())
    assumed = next((o for _, p, o in triples if p == MF + "assumedTestBase"), manifest.parent.as_uri() + "/")
    lines = []
    for _, p, o in triples:
        if p != MF + "entries":
            continue
        for entry in collection(triples, o):
            props = {}
            for s2, p2, o2 in triples:
                if s2 == entry:
                    props.setdefault(p2, o2)
            kind = props.get(RDF + "type", "").removeprefix(RDFT + "Test")
            kind = next((v for k, v in RDF_KINDS.items() if kind.endswith(k) and kind[: -len(k)] in RDF_FORMATS), None)
            action = props.get(MF + "action")
            if kind is None or not isinstance(action, str):
                continue
            result = props.get(MF + "result", "-")
            name = action.rsplit("/", 1)[-1]
            path = action.removeprefix("file:///")
            fields = (kind, path, result.removeprefix("file:///"), assumed + name, entry)
            lines.append("\t".join(fields) + "\n")
    Path(out_path).write_text("".join(lines), encoding="utf-8")
    print(f"{len(lines)} rdf cases")


RDF_FORMATS = ("Turtle", "Trig", "NTriples", "NQuads", "XML")


def main():
    mode, root, out_path = sys.argv[1:4]
    if mode == "rdf":
        rdf_cases(root, out_path)
        return
    if mode not in ("syntax", "evaluation"):
        raise SystemExit(f"w3c.py: unknown mode {mode}")
    kinds = SYNTAX_KINDS if mode == "syntax" else EVALUATION_KINDS
    lines, names = [], set()
    for kind, action, name, approval in cases(root):
        if kind not in kinds or name in names:
            continue
        names.add(name)
        if approval == DAWGT + "Withdrawn" or not isinstance(action, str) or action.startswith("_:"):
            continue
        lines.append(f"{kinds[kind]}\t{action.removeprefix('file:///')}\t{name}\n")
    Path(out_path).write_text("".join(lines), encoding="utf-8")
    print(f"{len(lines)} {mode} cases")


if __name__ == "__main__":
    main()
