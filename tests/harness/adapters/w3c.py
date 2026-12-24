"""W3C rdf-tests adapter: reads the test manifests with its own small Turtle reader (never the engine's) and lists the
cases reachable from the top-level manifests. `python w3c.py syntax ROOT OUT` writes the SPARQL syntax cases as
tab-separated lines (kind, file, name), kind being query+, query-, update+ or update-, for c_sparql_w3c_syntax.
`python w3c.py evaluation ROOT OUT` writes the evaluation cases' query and update files the same way, kind query or
update, for c_sparql_w3c_lower. `python w3c.py rdf MANIFEST OUT` lists the cases of one RDF syntax manifest, for
u_io_ttl_w3c. `python w3c.py run ROOT LIBRARY` runs every query evaluation case through the C API, each in a child
process over a fresh in-memory database, and compares its result with the expected one, for c_sparql_w3c_eval.
"""

import ctypes
import json
import os
import queue
import re
import struct
import subprocess
import sys
import tempfile
import threading
import xml.etree.ElementTree as ET
from collections import Counter
from decimal import Decimal, InvalidOperation
from pathlib import Path

MF = "http://www.w3.org/2001/sw/DataAccess/tests/test-manifest#"
RDF = "http://www.w3.org/1999/02/22-rdf-syntax-ns#"
DAWGT = "http://www.w3.org/2001/sw/DataAccess/tests/test-dawg#"
QT = "http://www.w3.org/2001/sw/DataAccess/tests/test-query#"
UT = "http://www.w3.org/2009/sparql/tests/test-update#"
XSD = "http://www.w3.org/2001/XMLSchema#"
RS = "http://www.w3.org/2001/sw/DataAccess/tests/result-set#"
RDFS_LABEL = "http://www.w3.org/2000/01/rdf-schema#label"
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
  | (?P<pname>(?:[^\W\d_][\w.-]*)?:(?:[\w:%-]|\\.)*(?:[\w:.%-]|\\.)*)
  | (?P<word>[A-Za-z]+)
    )""",
    re.VERBOSE,
)
ESCAPES = {"t": "\t", "b": "\b", "n": "\n", "r": "\r", "f": "\f", '"': '"', "'": "'", "\\": "\\"}


# What Path.as_uri puts before a path: "file:///C:/x" on Windows, "file:///x" for the absolute "/x" elsewhere.
FILE_PREFIX = "file:///" if os.name == "nt" else "file://"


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


def read_turtle(path, base, text=None):
    """The triples of a Turtle file, or of text, as (subject, predicate, object); IRIs as strings, blank nodes as
    '_:n', literals as ('literal', text, datatype, language)."""
    if text is None:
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

    def term(token):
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
            return ("literal", value, XSD + "boolean", "")
        if kind == "number":
            form = "double" if value.lower().count("e") else "decimal" if "." in value else "integer"
            return ("literal", value, XSD + form, "")
        if kind == "string":
            quote = 3 if value[:3] in ('"""', "'''") else 1
            text = unescape(value[quote:-quote])
            if peek()[0] == "lang":
                return ("literal", text, RDF + "langString", take()[1][1:].lower())
            if peek() == ("punct", "^^"):
                take()
                return ("literal", text, term(take()), "")
            return ("literal", text, XSD + "string", "")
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


def entries(root):
    """(triples, entry) of every test reachable from the top-level manifests, in manifest order."""
    root = Path(root)
    seen = set()
    pending = [(root / top).resolve().as_uri() for top in TOP_MANIFESTS]
    while pending:
        manifest = pending.pop(0)
        if manifest in seen:
            continue
        seen.add(manifest)
        triples = read_turtle(manifest.removeprefix(FILE_PREFIX), manifest)
        for _, p, o in triples:
            if p == MF + "include":
                pending += [i for i in collection(triples, o) if i not in seen]
        for _, p, o in triples:
            if p == MF + "entries":
                for entry in collection(triples, o):
                    yield triples, entry


def cases(root):
    """(kind, file, name, approval) of every test reachable from the top-level manifests, in manifest order."""
    out = []
    for triples, entry in entries(root):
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
            path = action.removeprefix(FILE_PREFIX)
            fields = (kind, path, result.removeprefix(FILE_PREFIX), assumed + name, entry)
            lines.append("\t".join(fields) + "\n")
    Path(out_path).write_text("".join(lines), encoding="utf-8")
    print(f"{len(lines)} rdf cases")


RDF_FORMATS = ("Turtle", "Trig", "NTriples", "NQuads", "XML")


# Evaluation: the data of each case is loaded with LOAD into a fresh in-memory database, and its query runs with the
# query file as base. The result is compared with the expected one as a multiset (in order under ORDER BY). Blank nodes
# are matched by a consistent renaming, and numeric literals of one datatype by value.

NETWORK_DIRS = ("entailment", "service", "protocol", "graph-store-protocol", "http-rdf-update")
KNOWN = Path(__file__).with_name("w3c_eval_known.txt")
CASE_TIMEOUT_S = 60
NUMERIC = {XSD + t for t in ("integer", "decimal", "double", "float")}
CN_LANG_SPARQL, CN_FS_ALL, CN_OK, CN_EOF = 5, 2, 0, 1
CN_VALUE_LARGE, CN_TEXT_PLAIN = 1, 1
CN_RDF_IRI, CN_RDF_BLANK = 1, 2
NATIVE_DATATYPES = {
    2: "boolean",
    3: "integer",
    4: "double",
    5: "decimal",
    6: "string",
    8: "date",
    9: "time",
    10: "time",
    11: "dateTime",
    12: "dateTime",
    13: "duration",
}
FORM = re.compile(r"\b(SELECT|ASK|CONSTRUCT|DESCRIBE)\b", re.IGNORECASE)
DATASET = re.compile(r"\bFROM\s+(NAMED\s+)?<([^>]*)>", re.IGNORECASE)
NOISE = re.compile(r"#[^\n]*|\"(?:[^\"\\]|\\.)*\"|'(?:[^'\\]|\\.)*'|<[^>\s]*>")


def eval_cases(root):
    """The query evaluation cases outside the network ones: name, query, data, named graphs as (IRI, file) and the
    expected result file."""
    out, names = [], set()
    for triples, entry in entries(root):
        if (entry, RDF + "type", MF + "QueryEvaluationTest") not in triples or entry in names:
            continue
        names.add(entry)

        def values(subject, predicate):
            return [o for s, p, o in triples if s == subject and p == predicate]

        action = values(entry, MF + "action")[0]
        query = values(action, QT + "query")[0]
        if any(f"/{d}/" in query for d in NETWORK_DIRS) or DAWGT + "Withdrawn" in values(entry, DAWGT + "approval"):
            continue
        graphs = []
        for item in values(action, QT + "graphData"):
            if item.startswith("_:"):
                graphs.append((values(item, RDFS_LABEL)[0][1], values(item, QT + "graph")[0]))
            else:
                graphs.append((item, item))
        out.append(
            {
                "name": entry,
                "query": query,
                "data": values(action, QT + "data"),
                "graphs": graphs,
                "result": values(entry, MF + "result")[0],
            }
        )
    return out


def literal(lexical, datatype="", lang=""):
    return ("literal", lexical, RDF + "langString" if lang else datatype or XSD + "string", lang.lower())


def rdf_term(value):
    """A term of read_turtle as the runner's terms: ('iri', text), ('bnode', label) or ('literal', ...)."""
    if isinstance(value, tuple):
        return value
    return ("bnode", value[2:]) if value.startswith("_:") else ("iri", value)


def srx_term(node):
    name = node.tag.rsplit("}", 1)[-1]
    if name == "uri":
        return ("iri", node.text or "")
    if name == "bnode":
        return ("bnode", node.text or "")
    return literal(
        node.text or "", node.get("datatype", ""), node.get("{http://www.w3.org/XML/1998/namespace}lang", "")
    )


def srj_term(cell):
    if cell["type"] == "uri":
        return ("iri", cell["value"])
    if cell["type"] == "bnode":
        return ("bnode", cell["value"])
    return literal(cell["value"], cell.get("datatype", ""), cell.get("xml:lang", ""))


def tsv_term(text, base):
    if text == "":
        return None
    return rdf_term(read_turtle(base, base, f"<x:s> <x:p> {text} .")[0][2])


def result_set_triples(triples):
    """A result set written in the rs vocabulary: (variables, rows in rs:index order, boolean or None)."""
    variables = [o[1] for _, p, o in triples if p == RS + "resultVariable"]
    boolean = next((o[1] == "true" for _, p, o in triples if p == RS + "boolean"), None)
    rows = []
    for _, p, solution in triples:
        if p != RS + "solution":
            continue
        index = next((int(o[1]) for s, p2, o in triples if s == solution and p2 == RS + "index"), 0)
        row = {}
        for s, p2, binding in triples:
            if s == solution and p2 == RS + "binding":
                name = next(o[1] for s2, p3, o in triples if s2 == binding and p3 == RS + "variable")
                row[name] = rdf_term(next(o for s2, p3, o in triples if s2 == binding and p3 == RS + "value"))
        rows.append((index, row))
    rows.sort(key=lambda pair: pair[0])
    return variables, [row for _, row in rows], boolean


def rdfxml_result_set(path):
    """The rs vocabulary in RDF/XML as the sort cases write it: resources nested with rdf:parseType Resource."""
    ns_rdf = "{" + RDF + "}"
    triples, ids = [], iter(range(1 << 30))

    def properties(subject, element):
        for child in element:
            triples.append((subject, child.tag.replace("{", "").replace("}", ""), node_of(child)))
        return subject

    def node_of(element):
        if element.get(ns_rdf + "resource") is not None:
            return element.get(ns_rdf + "resource")
        if element.get(ns_rdf + "nodeID") is not None:
            return "_:" + element.get(ns_rdf + "nodeID")
        if element.get(ns_rdf + "parseType") == "Resource":
            return properties(f"_:r{next(ids)}", element)
        return literal(
            element.text or "",
            element.get(ns_rdf + "datatype", ""),
            element.get("{http://www.w3.org/XML/1998/namespace}lang", ""),
        )

    for element in ET.parse(path).getroot():
        properties(f"_:r{next(ids)}", element)
    return result_set_triples(triples)


def expected_result(path, form):
    """(variables, rows, boolean, ordered) of a SELECT or ASK result file, or (None, triples, None, False) of a
    CONSTRUCT or DESCRIBE one; rows map variable names to terms."""
    uri = path
    path = path.removeprefix(FILE_PREFIX)
    suffix = Path(path).suffix
    if form in ("CONSTRUCT", "DESCRIBE"):
        triples = [tuple(rdf_term(t) for t in triple) for triple in read_turtle(path, uri)]
        return None, triples, None, False
    if suffix == ".srx":
        root = ET.parse(path).getroot()
        ns = "{http://www.w3.org/2005/sparql-results#}"
        boolean = root.find(ns + "boolean")
        variables = [v.get("name") for v in root.iter(ns + "variable")]
        rows = [{b.get("name"): srx_term(b[0]) for b in r.iter(ns + "binding")} for r in root.iter(ns + "result")]
        return variables, rows, None if boolean is None else boolean.text.strip() == "true", True
    if suffix == ".srj":
        doc = json.loads(Path(path).read_text(encoding="utf-8"))
        if "boolean" in doc:
            return [], [], doc["boolean"], True
        rows = [{k: srj_term(v) for k, v in b.items()} for b in doc["results"]["bindings"]]
        return doc["head"].get("vars", []), rows, None, True
    if suffix == ".tsv":
        lines = Path(path).read_text(encoding="utf-8").split("\n")
        variables = [v.lstrip("?") for v in lines[0].split("\t")]
        rows = []
        for line in lines[1:]:
            if line:
                cells = [tsv_term(c, uri) for c in line.split("\t")]
                rows.append({v: c for v, c in zip(variables, cells, strict=True) if c is not None})
        return variables, rows, None, True
    if suffix == ".rdf":
        variables, rows, boolean = rdfxml_result_set(path)
        return variables, rows, boolean, True
    variables, rows, boolean = result_set_triples(read_turtle(path, uri))
    return variables, rows, boolean, True


def term_key(term):
    """What two terms must share to be equal, a blank node's label left out."""
    if term is None or term[0] == "bnode":
        return term and ("bnode",)
    if term[0] == "iri":
        return term
    _, lexical, datatype, lang = term
    if datatype in NUMERIC:
        try:
            value = (
                Decimal(lexical.strip())
                if datatype != XSD + "double" and datatype != XSD + "float"
                else float(lexical.strip().replace("INF", "inf"))
            )
            return ("number", datatype, value)
        except (InvalidOperation, ValueError):
            pass
    return term


def match(expected, actual):
    """Whether two lists of tuples of terms are equal as multisets under one renaming of blank nodes."""
    if len(expected) != len(actual):
        return False
    plain_e = Counter(tuple(map(term_key, r)) for r in expected if not any(t and t[0] == "bnode" for t in r))
    plain_a = Counter(tuple(map(term_key, r)) for r in actual if not any(t and t[0] == "bnode" for t in r))
    if plain_e != plain_a:
        return False
    rest_e = [r for r in expected if any(t and t[0] == "bnode" for t in r)]
    rest_a = [r for r in actual if any(t and t[0] == "bnode" for t in r)]
    used, budget = [False] * len(rest_a), [200000]

    def search(i, mapping, back):
        if i == len(rest_e):
            return True
        budget[0] -= 1
        if budget[0] < 0:
            return False
        for j, row in enumerate(rest_a):
            if used[j] or tuple(map(term_key, row)) != tuple(map(term_key, rest_e[i])):
                continue
            added, fits = [], True
            for e, a in zip(rest_e[i], row, strict=True):
                if e and e[0] == "bnode":
                    if mapping.get(e[1], a[1]) != a[1] or back.get(a[1], e[1]) != e[1]:
                        fits = False
                        break
                    if e[1] not in mapping:
                        mapping[e[1]], back[a[1]] = a[1], e[1]
                        added.append(e[1])
            if fits:
                used[j] = True
                if search(i + 1, mapping, back):
                    return True
                used[j] = False
            for label in added:
                del back[mapping.pop(label)]
        return False

    return search(0, {}, {})


def query_form(text):
    found = FORM.search(NOISE.sub(" ", text))
    return found.group(1).upper() if found else "SELECT"


def judge(case, outcome):
    """Problems of one case's outcome against its expected result."""
    if outcome["status"] != "ok":
        return [f"error: {outcome['message']}"]
    query = Path(case["query"].removeprefix(FILE_PREFIX)).read_text(encoding="utf-8")
    form = query_form(query)
    variables, rows, boolean, ordered = expected_result(case["result"], form)
    columns, got = outcome["columns"], outcome["rows"]
    if form == "ASK" or boolean is not None:
        value = got[0][0] if len(got) == 1 and len(got[0]) == 1 else None
        expected = literal("true" if boolean else "false", XSD + "boolean")
        return [] if value is not None and term_key(value) == term_key(expected) else [f"ASK gave {got}"]
    if variables is None:
        triples = [tuple(row[:3]) for row in got]
        return [] if match(rows, triples) else [f"graph differs: got {len(triples)} triples, expected {len(rows)}"]
    names = [c.lstrip("?$") for c in columns]
    if set(variables) != set(names):
        return [f"columns {names}, expected {variables}"]
    want = [tuple(r.get(v) for v in names) for r in rows]
    have = [tuple(row) for row in got]
    if not match(want, have):
        return [f"rows differ: got {have[:5]}{'...' if len(have) > 5 else ''}, expected {want[:5]}"]
    outer, nested = NOISE.sub(" ", query), 1
    while nested:  # a subquery's ORDER BY does not order the result
        outer, nested = re.subn(r"\{[^{}]*\}", " ", outer)
    if ordered and re.search(r"\bORDER\s+BY\b", outer, re.IGNORECASE):
        if [tuple(map(term_key, r)) for r in want] != [tuple(map(term_key, r)) for r in have]:
            return ["rows in another order"]
    return []


class Runner:
    """One database per case through the C API; values read with cn_batch_value."""

    def __init__(self, library):
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import tck

        tck.child_prepare_process(os.environ.get("CN_SANITIZER_DLL_DIR"))
        self.tck = tck
        self.driver = tck.Driver(ctypes.CDLL(library))
        lib = self.driver.lib
        lib.cn_batch_value.argtypes = (ctypes.c_uint64, ctypes.c_uint32, ctypes.c_uint32, ctypes.POINTER(tck.CnValue))
        lib.cn_lob_open.argtypes = (
            ctypes.c_uint64,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.POINTER(ctypes.c_uint64),
            ctypes.c_void_p,
        )
        lib.cn_fs_grant.argtypes = (ctypes.c_uint64, ctypes.c_char_p, ctypes.c_uint64, ctypes.c_uint32, ctypes.c_void_p)
        for name in ("cn_batch_value", "cn_lob_open", "cn_fs_grant"):
            getattr(lib, name).restype = ctypes.c_uint32

    def run(self, case):
        lib, driver = self.driver.lib, self.driver
        # cn_open_options: struct_size first, and file_access at byte 76 of its 96.
        options = (ctypes.c_uint8 * 96)()
        struct.pack_into("<I", options, 0, 96)
        struct.pack_into("<I", options, 76, CN_FS_ALL)
        error = (ctypes.c_uint64 * 99)()
        if lib.cn_open(None, 0, ctypes.cast(options, ctypes.c_void_p), ctypes.byref(driver.db), error) != CN_OK:
            return {"status": "error", "message": "cn_open failed"}
        try:
            if lib.cn_connect(driver.db, ctypes.byref(driver.conn), error) != CN_OK:
                return {"status": "error", "message": "cn_connect failed"}
            try:
                return self.query(case)
            finally:
                lib.cn_disconnect(driver.conn)
        finally:
            lib.cn_close(driver.db)

    def query(self, case):
        text = Path(case["query"].removeprefix(FILE_PREFIX)).read_text(encoding="utf-8")
        loads = [f"LOAD <{d}>" for d in case["data"]]
        named = dict(case["graphs"])
        for _, iri in DATASET.findall(NOISE.sub(lambda m: m.group(0) if m.group(0).startswith("<") else " ", text)):
            iri = resolve(case["query"], iri)
            if iri.startswith("file:///") and Path(iri.removeprefix(FILE_PREFIX)).is_file():
                named.setdefault(iri, iri)
        loads += [f"LOAD <{data}> INTO GRAPH <{name}>" for name, data in named.items()]
        for load in loads:
            outcome = self.driver.run(load, lang=CN_LANG_SPARQL)
            if outcome["status"] != "ok":
                return {"status": "error", "message": f"{load}: {outcome['error']['message']}"}
        return self.statement(f"BASE <{case['query']}>\n{text}")

    def statement(self, text):
        lib = self.driver.lib
        error = (ctypes.c_uint64 * 99)()
        stmt, result = ctypes.c_uint64(0), ctypes.c_uint64(0)
        data = text.encode("utf-8")
        status = lib.cn_prepare(self.driver.conn, CN_LANG_SPARQL, data, len(data), 0, ctypes.byref(stmt), error)
        if status == CN_OK:
            status = lib.cn_execute(stmt, ctypes.byref(result), error)
        try:
            if status != CN_OK:
                return {"status": "error", "message": self.driver._failure(error, status)["error"]["message"]}
            count, columns = ctypes.c_uint32(0), []
            lib.cn_result_column_count(result, ctypes.byref(count))
            buf, got = ctypes.create_string_buffer(256), ctypes.c_uint32(0)
            for index in range(count.value):
                lib.cn_result_column_name(result, index, 0, buf, len(buf), ctypes.byref(got))
                columns.append(buf.raw[: got.value].decode("utf-8", "replace"))
            rows = []
            while True:
                batch = ctypes.c_uint64(0)
                status = lib.cn_result_next(result, ctypes.byref(batch), error)
                if status == CN_EOF:
                    break
                if status != CN_OK:
                    return {"status": "error", "message": self.driver._failure(error, status)["error"]["message"]}
                try:
                    n = ctypes.c_uint32(0)
                    lib.cn_batch_rows(batch, ctypes.byref(n))
                    rows += [[self.cell(batch, c, r) for c in range(count.value)] for r in range(n.value)]
                finally:
                    lib.cn_batch_release(batch)
            return {"status": "ok", "columns": columns, "rows": rows}
        finally:
            if result.value:
                lib.cn_result_close(result)
            if stmt.value:
                lib.cn_stmt_close(stmt)

    def cell(self, batch, col, row):
        lib, cell = self.driver.lib, self.tck.CnValue()
        if lib.cn_batch_value(batch, col, row, ctypes.byref(cell)) != CN_OK:
            raise self.tck.CaseError(f"cn_batch_value failed at {col},{row}")
        raw = bytes(cell.raw)
        if cell.type in (1, 24):
            return None
        if cell.flags & CN_VALUE_LARGE:
            lob, size = ctypes.c_uint64(0), ctypes.c_uint64(0)
            lib.cn_lob_open(batch, col, row, ctypes.byref(lob), None)
            try:
                lib.cn_lob_size(lob, ctypes.byref(size))
                buf, got, at = ctypes.create_string_buffer(max(size.value, 1)), ctypes.c_uint32(0), 0
                while (
                    at < size.value
                    and lib.cn_lob_read(lob, at, ctypes.byref(buf, at), size.value - at, ctypes.byref(got), None)
                    == CN_OK
                    and got.value
                ):
                    at += got.value
            finally:
                lib.cn_lob_close(lob)
            return literal(buf.raw[:at].decode("utf-8", "replace"))
        if cell.type == 22:
            lexical, datatype, lang = struct.unpack_from("<QQQ", raw)
            lexical_len, datatype_len, lang_len, kind = struct.unpack_from("<IHHB", raw, 24)
            text = ctypes.string_at(lexical, lexical_len).decode("utf-8", "replace") if lexical_len else ""
            if kind == CN_RDF_IRI:
                return ("iri", text)
            if kind == CN_RDF_BLANK:
                return ("bnode", self.driver._text(cell))
            dt = ctypes.string_at(datatype, datatype_len).decode() if datatype_len else ""
            tag = ctypes.string_at(lang, lang_len).decode() if lang_len else ""
            return literal(text, dt, tag)
        if cell.type == 2:
            return literal("true" if raw[0] else "false", XSD + "boolean")
        if cell.type == 3:
            return literal(str(struct.unpack_from("<q", raw)[0]), XSD + "integer")
        if cell.type == 4:
            return literal(repr(struct.unpack_from("<d", raw)[0]), XSD + "double")
        if cell.type == 6:
            ptr, size = struct.unpack_from("<QQ", raw)
            return literal(ctypes.string_at(ptr, size).decode("utf-8", "replace") if size else "")
        if cell.type in NATIVE_DATATYPES:
            return literal(self.driver._text(cell), XSD + NATIVE_DATATYPES[cell.type])
        return ("other", str(cell.type), self.driver._text(cell))


def child(library, cases_path, start):
    """Runs the cases from start, one JSON line each, until the end or a crash."""
    cases = json.loads(Path(cases_path).read_text(encoding="utf-8"))
    runner = Runner(library)
    for index in range(start, len(cases)):
        case = cases[index]
        broken = False
        try:
            problems = judge(case, runner.run(case))
        except (runner.tck.CaseError, ET.ParseError, TurtleError, KeyError, IndexError, StopIteration) as failure:
            problems = [f"harness: {type(failure).__name__} {failure}"]
            broken = True
        print(json.dumps({"index": index, "problems": problems, "broken": broken}), flush=True)


def run(root, library):
    """Every case, through children that restart after a crash or a timeout; see gate."""
    known = {}
    for line in KNOWN.read_text(encoding="utf-8").splitlines():
        if line and not line.startswith("#"):
            name, _, reason = line.partition("\t")
            known[name] = reason
    return gate(eval_cases(root), known, library)


def gate(cases, known, library):
    """Fails on a case outside the known failures, on a known failure that passes, and on any case that crashed, timed
    out or broke the harness: a known failure is a wrong answer, and one that turns into a crash is a new failure."""
    failures, broken = {}, set()
    with tempfile.TemporaryDirectory() as work:
        cases_path = Path(work) / "cases.json"
        cases_path.write_text(json.dumps(cases), encoding="utf-8")
        command = [sys.executable, "-I", str(Path(__file__).resolve()), "child", library, str(cases_path)]
        start = 0
        while start < len(cases):
            start = run_children(command, start, cases, failures, broken)
    unexpected = sorted(set(failures) - set(known))
    fixed = sorted(set(known) - set(failures))
    crashed = sorted(broken & set(known))
    for name in unexpected:
        print(f"FAIL {name}: {failures[name][0][:400]}")
    for name in crashed:
        print(f"CRASH {name}: {failures[name][0][:400]}")
    for name in fixed:
        print(f"PASSES, remove from {KNOWN.name}: {name}")
    print(
        f"{len(cases)} cases, {len(failures)} failing, {len(known)} known, {len(unexpected)} unexpected, "
        f"{len(broken)} crashed, {len(fixed)} fixed"
    )
    return 1 if unexpected or crashed or fixed else 0


def run_children(command, start, cases, failures, broken):
    with subprocess.Popen(
        [*command, str(start)],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
        encoding="utf-8",
        errors="replace",
    ) as process:
        lines = queue.Queue()
        threading.Thread(target=lambda: [lines.put(x) for x in process.stdout] + [lines.put(None)], daemon=True).start()
        expected = start
        while True:
            try:
                line = lines.get(timeout=CASE_TIMEOUT_S)
            except queue.Empty:
                process.kill()
                failures[cases[expected]["name"]] = [f"timed out after {CASE_TIMEOUT_S} s"]
                broken.add(cases[expected]["name"])
                return expected + 1
            if line is None:
                process.wait()
                if expected < len(cases):
                    failures[cases[expected]["name"]] = [f"child ended with code {process.returncode:#x}"]
                    broken.add(cases[expected]["name"])
                    return expected + 1
                return expected
            report = json.loads(line)
            if report["problems"]:
                failures[cases[report["index"]]["name"]] = report["problems"]
            if report["broken"]:
                broken.add(cases[report["index"]]["name"])
            expected = report["index"] + 1


def main():
    mode, root, out_path = sys.argv[1:4]
    if mode == "run":
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        sys.exit(run(root, out_path))
    if mode == "child":
        child(root, out_path, int(sys.argv[4]))
        return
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
        lines.append(f"{kinds[kind]}\t{action.removeprefix(FILE_PREFIX)}\t{name}\n")
    Path(out_path).write_text("".join(lines), encoding="utf-8")
    print(f"{len(lines)} {mode} cases")


if __name__ == "__main__":
    main()
