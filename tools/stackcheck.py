"""Sum stack frames along the longest call path of the project and fail above the stack limit."""

import re
import sys
from pathlib import Path
from typing import NamedTuple

STACK_LIMIT_BYTES = 196_608
SU_SUFFIX = ".su"
IR_SUFFIX = ".ll"
FRAME_KINDS = frozenset({"static", "bounded", "dynamic"})
IR_NAME = r'("[^"]*"|[-A-Za-z$._][-A-Za-z0-9$._]*)'
DEFINE_RE = re.compile(rf"^define\b.*?@{IR_NAME}\(")
CALL_RE = re.compile(rf"\b(?:call|invoke)\b[^@\n]*?@{IR_NAME}\(")


class Frame(NamedTuple):
    size: int
    dynamic: bool


class Result(NamedTuple):
    total: int
    path: list
    problems: list


def read_frames(text):
    """Parse the lines of one .su file: location, size in bytes, and frame kind separated by tabs."""
    frames = []
    for line in text.splitlines():
        if not line.strip():
            continue
        location, size, kind = line.rsplit("\t", 2)
        _file, _line, name = location.rsplit(":", 2)
        if kind not in FRAME_KINDS:
            raise ValueError(f"unknown frame kind {kind!r} for {name}")
        frames.append((name, Frame(int(size), kind == "dynamic")))
    return frames


def read_calls(text):
    """Return the functions defined in one .ll file and the direct calls each one makes."""
    defined = set()
    calls = {}
    current = None
    for line in text.splitlines():
        if current is None:
            match = DEFINE_RE.match(line)
            if match:
                current = match.group(1).strip('"')
                defined.add(current)
                calls.setdefault(current, set())
        elif line.startswith("}"):
            current = None
        else:
            for raw_callee in CALL_RE.findall(line):
                callee = raw_callee.strip('"')
                if not callee.startswith("llvm."):
                    calls[current].add(callee)
    return defined, calls


def merge_frame(previous, frame):
    """Keep the larger size when one name has several records, as its copies in other units may differ."""
    if previous is None:
        return frame
    return Frame(max(previous.size, frame.size), previous.dynamic or frame.dynamic)


def longest_path(graph, weights):
    """Return (total bytes, path, nodes left out by a cycle) for the heaviest path of an acyclic graph."""
    indegree = dict.fromkeys(graph, 0)
    for callees in graph.values():
        for callee in callees:
            indegree[callee] += 1
    ready = [node for node, degree in indegree.items() if degree == 0]
    order = []
    while ready:
        node = ready.pop()
        order.append(node)
        for callee in graph[node]:
            indegree[callee] -= 1
            if indegree[callee] == 0:
                ready.append(callee)
    if len(order) < len(graph):
        placed = set(order)
        return 0, [], sorted(node for node in graph if node not in placed)

    best = {}
    following = {}
    for node in reversed(order):
        callees = [callee for callee in sorted(graph[node]) if callee in best]
        next_node = max(callees, key=best.__getitem__, default=None)
        best[node] = weights[node] + (best[next_node] if next_node is not None else 0)
        following[node] = next_node
    if not best:
        return 0, [], []
    start = max(sorted(best), key=best.__getitem__)
    path = []
    node = start
    while node is not None:
        path.append(node)
        node = following[node]
    return best[start], path, []


def analyse(su_texts, ir_texts, limit=STACK_LIMIT_BYTES):
    """Bound the stack from the frame records of .su texts and the call edges of .ll texts."""
    frames = {}
    for text in su_texts:
        for name, frame in read_frames(text):
            frames[name] = merge_frame(frames.get(name), frame)

    defined = set()
    graph = {}
    for text in ir_texts:
        names, calls = read_calls(text)
        defined |= names
        for caller, callees in calls.items():
            graph.setdefault(caller, set()).update(callees)

    problems = [f"{name}: defined in the IR but has no stack record" for name in sorted(defined - frames.keys())]
    dynamic = [name for name, frame in sorted(frames.items()) if frame.dynamic]
    problems += [f"{name}: frame size is dynamic (VLA or alloca)" for name in dynamic]

    nodes = set(frames) | set(graph).union(*graph.values())
    graph = {node: graph.get(node, set()) for node in nodes}
    weights = {node: frames[node].size if node in frames else 0 for node in nodes}

    total, path, cycle_members = longest_path(graph, weights)
    if cycle_members:
        problems.append("the call graph has a cycle, or a call into one: " + ", ".join(cycle_members))
    elif total > limit:
        problems.append(f"the longest path uses {total:,} bytes, above {limit:,}: {' -> '.join(path)}")
    return Result(total, path, problems)


def collect(paths):
    """Return the .su and .ll files named directly or found under the named directories."""
    su_files = []
    ir_files = []
    for raw in paths:
        path = Path(raw)
        candidates = sorted(path.rglob("*")) if path.is_dir() else [path]
        for candidate in candidates:
            if candidate.suffix == SU_SUFFIX:
                su_files.append(candidate)
            elif candidate.suffix == IR_SUFFIX:
                ir_files.append(candidate)
    return su_files, ir_files


def main(argv):
    paths = argv[1:]
    if not paths:
        print("usage: stackcheck.py FILE_OR_DIRECTORY...")
        return 2
    su_files, ir_files = collect(paths)
    if not su_files or not ir_files:
        print(
            "stackcheck: needs .su frame records (-fstack-usage) and .ll call graphs (-S -emit-llvm); "
            f"found {len(su_files)} and {len(ir_files)}"
        )
        return 2
    try:
        su_texts = [path.read_text(encoding="utf-8") for path in su_files]
        ir_texts = [path.read_text(encoding="utf-8") for path in ir_files]
        result = analyse(su_texts, ir_texts)
    except ValueError as error:
        print(f"stackcheck: {error}")
        return 2
    for problem in result.problems:
        print(f"stackcheck: {problem}")
    if result.problems:
        return 1
    print(f"stackcheck: longest path {result.total:,} bytes of {STACK_LIMIT_BYTES:,}: {' -> '.join(result.path)}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
