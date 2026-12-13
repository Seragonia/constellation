"""Writes the GraphML files the GraphML reader test reads, with networkx, and the rows each one must read to.

Run from the repository root: py -3.13 -I tests/unit/io/gen_graphml.py

Each graph is written to tests/unit/io/data/graphml_nx_<name>.graphml with two expected files beside it:
<name>.nodes.rows (the rows the reader gives with graphml_edges false) and <name>.edges.rows (with graphml_edges true).
The rows take their values from the graph, not from the file. A row is its cells joined by commas: the id, source or
target as text, an int as decimal, a float as %.17g, a boolean as t or f, a string as itself, an absent value as -.
The columns are the keys declared for the object's kind, in declaration order. A node row starts with its id; an edge row
starts with its id, source, target, directed, sourceport and targetport, the last four absent for networkx output.
"""

import os
import random
import xml.etree.ElementTree as ET

import networkx as nx

GML = "{http://graphml.graphdrawing.org/xmlns}"
HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
NODES = 200
EDGES = 500
LABELS = ["alpha", "beta \"quoted\"", "café", "a&b", "x<y", "plain"]


def node_attrs(rng, i):
    attrs = {
        "weight": rng.randint(-(10**9), 10**9),
        "score": rng.uniform(-1000.0, 1000.0),
        "flag": rng.random() < 0.5,
        "label": LABELS[i % len(LABELS)],
    }
    if i % 9 == 0:
        attrs["score"] = 1e-05 * (i + 1)
    if i % 11 == 0:
        attrs.pop("label")
    if i % 7 == 0:
        attrs.pop("flag")
    return attrs


def edge_attrs(rng, i):
    return {
        "cost": rng.uniform(0.0, 1.0) * 10 ** rng.randint(-3, 16),
        "hops": rng.randint(0, 50),
        "kind": ["road", "rail", "sea"][i % 3],
        "ok": rng.random() < 0.3,
    }


def build(directed, title, seed):
    rng = random.Random(seed)
    graph = nx.DiGraph() if directed else nx.Graph()
    graph.graph["title"] = title
    for i in range(NODES):
        graph.add_node("n%d" % i, **node_attrs(rng, i))
    count = 0
    while count < EDGES:
        u = rng.randrange(NODES)
        v = rng.randrange(NODES)
        if u == v or graph.has_edge("n%d" % u, "n%d" % v):
            continue
        graph.add_edge("n%d" % u, "n%d" % v, **edge_attrs(rng, count))
        count += 1
    return graph


def key_names(root, scope):
    """Key id to (attr.name, attr.type) for the keys of a scope, graph-wide keys included."""
    names = {}
    for key in root.findall(GML + "key"):
        if key.get("for") in (scope, "all"):
            names[key.get("id")] = (key.get("attr.name"), key.get("attr.type"))
    return names


def cell(value, attr_type):
    if value is None:
        return "-"
    if attr_type == "boolean":
        return "t" if value else "f"
    if attr_type == "int":
        return str(value)
    if attr_type == "double":
        return "%.17g" % value
    return str(value)


def rows(path, graph, scope):
    root = ET.parse(path).getroot()
    columns = list(key_names(root, scope).values())
    if scope == "node":
        objects = [(n.get("id"), n) for n in root.iter(GML + "node")]
    else:
        objects = [(e, e) for e in root.iter(GML + "edge")]
    out = []
    for oid, element in objects:
        if scope == "node":
            attrs = graph.nodes[oid]
            cells = [oid]
        else:
            source, target = element.get("source"), element.get("target")
            attrs = graph.edges[source, target]
            cells = ["-", source, target, "-", "-", "-"]
        for attr_name, attr_type in columns:
            cells.append(cell(attrs.get(attr_name), attr_type))
        out.append(",".join(cells))
    return out


def write(graph, name):
    path = os.path.join(DATA, "graphml_nx_%s.graphml" % name)
    nx.write_graphml(graph, path)
    nodes = rows(path, graph, "node")
    edges = rows(path, graph, "edge")
    with open(os.path.join(DATA, "graphml_nx_%s.nodes.rows" % name), "w", encoding="utf-8", newline="\n") as f:
        f.write("".join(line + "\n" for line in nodes))
    with open(os.path.join(DATA, "graphml_nx_%s.edges.rows" % name), "w", encoding="utf-8", newline="\n") as f:
        f.write("".join(line + "\n" for line in edges))
    print(path, len(nodes), "node rows", len(edges), "edge rows")


def main():
    os.makedirs(DATA, exist_ok=True)
    write(build(True, "directed graph", 20261207), "directed")
    write(build(False, "undirected graph", 20261208), "undirected")


if __name__ == "__main__":
    main()
