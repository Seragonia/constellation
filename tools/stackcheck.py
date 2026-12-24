"""Bound the stack use of the engine: the frames along its heaviest path of direct calls must fit the stack limit."""

import json
import re
import shlex
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import NamedTuple

ROOT = Path(__file__).resolve().parents[1]
STACK_LIMIT_BYTES = 196_608
JOBS = 4
FRAME_KINDS = frozenset({"static", "bounded", "dynamic"})
IR_NAME = r'("[^"]*"|[-A-Za-z$._][-A-Za-z0-9$._]*)'
DEFINE_RE = re.compile(rf"^define\b(.*?)@{IR_NAME}\(")
CALL_RE = re.compile(rf"\b(?:call|invoke)\b[^@\n]*?@{IR_NAME}\(")
OBJECT_RE = re.compile(r" -o (\S*?CMakeFiles[\\/](\S+?)\.dir\S+)\.(?:obj|o)(?= )")


class Frame(NamedTuple):
    size: int
    dynamic: bool


class Unit(NamedTuple):
    """One compiled source file: its path below src, its .su text and its .ll text."""

    source: str
    su_text: str
    ir_text: str


class Bounded(NamedTuple):
    """A function that is on the stack at most `times` times, because of the source text `check` in `file`."""

    function: str
    times: int
    file: str
    check: str


class Result(NamedTuple):
    total: int
    path: list
    problems: list


ARROW = "src/api/api_arrow.c"
ARROW_IN = "src/api/api_arrow_in.c"
# A list or map is a union, a list and an entries struct at most, and a path at the end four more.
ARROW_FIELDS = 3 * 256 + 4

# The functions that call themselves, by their names in the Windows release build. Without them no cycle may be left.
BOUNDED = (
    Bounded("api/api_arrow.c:observe", 256, "src/api/api_stmt.h", "API_ARROW_DEPTH = 256,"),
    Bounded("api/api_arrow.c:slot_field", 256, ARROW, "if (depth == API_ARROW_DEPTH) return fail("),
    Bounded("api/api_arrow.c:put_items", 256, ARROW, "if (depth == API_ARROW_DEPTH) return fail("),
    Bounded("api/api_arrow.c:fields_index", ARROW_FIELDS, ARROW, "if (depth == API_ARROW_DEPTH) return fail("),
    Bounded("api/api_arrow.c:schema_tree", ARROW_FIELDS, ARROW, "if (depth == API_ARROW_DEPTH) return fail("),
    Bounded("api/api_arrow.c:array_tree", ARROW_FIELDS, ARROW, "if (depth == API_ARROW_DEPTH) return fail("),
    Bounded("api/api_arrow_in.c:node_build", 256, ARROW_IN, "if (depth == API_ARROW_DEPTH)\n"),
    Bounded("api/api_arrow_in.c:content", 256, ARROW_IN, "if (depth == API_ARROW_DEPTH)\n"),
    # The null of a union or of a struct, whose members are scalars and lists.
    Bounded("api/api_arrow.c:put_null", 2, ARROW, "return put_null(state, kid);"),
    # A merge sort: each call halves the list.
    Bounded("api/api_json.c:sort_members", 64, "src/api/api_json.c", "fast = fast->next->next;"),
    # A database closes its children, and none of them is a database.
    Bounded("api_handle_close", 2, "src/api/api_handle.c", "if (kind == CN_KIND_DB) close_children("),
    # Only the read of a batch waits for memory; a result that the wait destroys reads none.
    Bounded("api_result_destroy", 1, "src/api/api_stmt.c", "if (op == API_OP_NEXT) {"),
    Bounded("api_texts_alloc", 2, "src/api/api_value_text.c", "if (size > MEM_CHUNK_ALLOC_MAX) {"),
    Bounded("bt/bt_build.c:cell_push", 16, "src/bt/bt_build.c", "LEVELS_MAX = MEM_SLAB_BYTES / PS,"),
    Bounded("bt/bt_build.c:walk_level", 16, "src/bt/bt_build.c", "tree->ref.height > LEVELS_MAX) return"),
    # Its values are no overflow bodies.
    Bounded("exec_ov_body_drop", 1, "src/exec/exec_lobs.c", "if (entry.flags & LOB_BODY) exec_ov_body_drop("),
    # An element's id and a property's value hold no element and no property.
    Bounded(
        "exec/exec_fn_gremlin.c:as_text_into", 2, "src/exec/exec_fn_gremlin.c", "CN_TRY(as_text_into(ctx, out, &item));"
    ),
    # The labels and properties of an element hold no element.
    Bounded("cli/cli_main.c:put_json_scalar", 2, "src/cli/cli_main.c", "return put_json_element(out, batch, value);"),
    Bounded("exec/exec_fn_sparql.c:rounding", 2, "src/exec/exec_fn_sparql.c", "return rounding(ctx, &integer_value,"),
    # The containers inside it go on its own stack.
    Bounded("exec/exec_tree.c:put_container", 1, "src/exec/exec_tree.c", "status = json_push(&levels, &item, out);"),
    Bounded("io/io_conv_jsonld.c:expand_item", 2, "src/io/io_conv_jsonld.c", "inner.flags &= (uint8_t)~E_GWRAP;"),
    # The value of a variable holds no variable, and nested_expr walks nested lists itself.
    Bounded("lang/graphql/lower.c:variable_expr", 1, "src/lang/graphql/parse.c", "if (top->is_const || "),
    Bounded("lang/graphql/lower.c:nested_expr", 2, "src/lang/graphql/lower.c", "node.kind == GQL_LIST || node.kind =="),
    # A repeat() inside a repeat() body ends the search.
    Bounded("lang/gremlin/lower_step.c:bulk_body", 1, "src/lang/gremlin/lower_step.c", "if (body) return CN_OK;"),
    # The filters of an EXISTS that wait for the outer row hold no EXISTS.
    Bounded("sparql_place", 2, "src/lang/sparql/expr.c", "if (nested) CN_TRY(sparql_finish_group("),
    Bounded("lang/sparql/pattern.c:path_search", 2, "src/lang/sparql/pattern.c", "if (var_subject && ends[1].kind != "),
    Bounded("sm/sm.c:search_page", 4, "src/fmt/fmt.h", "FMT_SM_HEIGHT_MAX = 4,"),
)


def read_frames(text):
    """Parse the lines of one .su file: location, size in bytes, and frame kind separated by tabs."""
    frames = {}
    for line in text.splitlines():
        if not line.strip():
            continue
        location, size, kind = line.rsplit("\t", 2)
        _file, _line, name = location.rsplit(":", 2)
        if kind not in FRAME_KINDS:
            raise ValueError(f"unknown frame kind {kind!r} for {name}")
        frames[name] = Frame(int(size), kind == "dynamic")
    return frames


def read_calls(text):
    """Return the direct callees of each function defined in one .ll file, and which of them only this file sees."""
    calls = {}
    internal = set()
    current = None
    for line in text.splitlines():
        if current is None:
            match = DEFINE_RE.match(line)
            if match:
                current = match[2].strip('"')
                calls[current] = set()
                if {"internal", "private"} & set(match[1].split()):
                    internal.add(current)
        elif line.startswith("}"):
            current = None
        else:
            callees = (callee.strip('"') for callee in CALL_RE.findall(line))
            calls[current].update(callee for callee in callees if not callee.startswith("llvm."))
    return calls, internal


def components(graph):
    """Strongly connected components of the graph, each after every component it calls (Tarjan's algorithm)."""
    index = {}
    low = {}
    waiting = []
    found = []
    done = set()
    for root in sorted(graph):
        if root in index:
            continue
        index[root] = low[root] = len(index)
        waiting.append(root)
        walk = [(root, iter(sorted(graph[root])))]
        while walk:
            node, callees = walk[-1]
            callee = next(callees, None)
            if callee is None:
                walk.pop()
                if walk:
                    caller = walk[-1][0]
                    low[caller] = min(low[caller], low[node])
                if low[node] == index[node]:
                    start = waiting.index(node)
                    found.append(sorted(waiting[start:]))
                    done.update(waiting[start:])
                    del waiting[start:]
            elif callee not in index:
                index[callee] = low[callee] = len(index)
                waiting.append(callee)
                walk.append((callee, iter(sorted(graph[callee]))))
            elif callee not in done:
                low[node] = min(low[node], index[callee])
    return found


def recursive(graph):
    """The components that hold a cycle."""
    return [members for members in components(graph) if len(members) > 1 or members[0] in graph[members[0]]]


def weigh(members, graph, frames, times):
    """Return the most bytes a component keeps on the stack, and its members with a cycle that no bound cuts."""
    size = sum(frames[name].size for name in members if name in frames)
    if len(members) == 1 and members[0] not in graph[members[0]]:
        return size, []
    rest = {name: graph[name] & set(members) for name in members if name not in times}
    rest = {name: callees & rest.keys() for name, callees in rest.items()}
    # Between two calls of bounded functions, each of the others is on the stack once at most.
    others = sum(frames[name].size for name in rest if name in frames)
    return size * sum(times.get(name, 0) for name in members) + others, recursive(rest)


def heaviest_path(graph, frames, times):
    """Return (total bytes, path, cycles without a bound); a component with a cycle is one step of the path."""
    best = {}
    of = {}
    unbounded = []
    for members in components(graph):
        weight, cycles = weigh(members, graph, frames, times)
        unbounded += cycles
        callees = {of[callee] for name in members for callee in graph[name] if callee in of}
        total, path = max((best[callee] for callee in callees), default=(0, ()), key=lambda step: step[0])
        label = members[0] if len(members) == 1 else "{" + ", ".join(members) + "}"
        best[members[0]] = (total + weight, (f"{label} {weight:,}", path))
        of.update(dict.fromkeys(members, members[0]))
    total, step = max(best.values(), default=(0, ()), key=lambda best_step: best_step[0])
    path = []
    while step:
        path.append(step[0])
        step = step[1]
    return total, path, unbounded


def analyse(units, bounded=(), limit=STACK_LIMIT_BYTES):
    """Bound the stack from the frame records and the direct calls of the units."""
    frames = {}
    graph = {}
    problems = []
    for unit in units:
        calls, internal = read_calls(unit.ir_text)
        names = {name: f"{unit.source}:{name}" for name in internal}
        records = read_frames(unit.su_text)
        for caller, callees in calls.items():
            name = names.get(caller, caller)
            graph.setdefault(name, set()).update(names.get(callee, callee) for callee in callees)
            if caller not in records:
                problems.append(f"{name}: defined in the IR but has no stack record")
                continue
            # An inline function of a header has a copy in each unit, and their frames may differ.
            frame = records[caller]
            frames[name] = max(frames.get(name, frame), frame)
            if frame.dynamic:
                problems.append(f"{name}: frame size is dynamic (VLA or alloca)")
    for callee in set().union(*graph.values()) - graph.keys():
        graph[callee] = set()

    times = {entry.function: entry.times for entry in bounded}
    in_cycle = {name for members in recursive(graph) for name in members}
    problems += [f"{name}: listed as bounded but in no cycle" for name in sorted(times.keys() - in_cycle)]
    total, path, unbounded = heaviest_path(graph, frames, times)
    problems += ["recursion without a bound: " + ", ".join(members) for members in unbounded]
    if total > limit:
        problems.append(f"the heaviest path uses {total:,} bytes, above {limit:,}: {' -> '.join(path)}")
    return Result(total, path, sorted(set(problems)))


def missing_checks(bounded, root):
    """The entries whose check is no longer in the source."""
    return [
        f"{entry.function}: {entry.file} no longer holds {entry.check!r}, which bounds it to {entry.times} calls"
        for entry in bounded
        if entry.check not in (root / entry.file).read_text(encoding="utf-8")
    ]


def engine_commands(commands, root):
    """Return (source below src, .su path, command that prints the .ll) for each engine source of a compile database.

    A source that several targets compile counts once, as the engine's own target builds it. The simulated OS layer
    replaces the real one in tests only.
    """
    found = {}
    for entry in commands:
        source = Path(entry["file"])
        if source.suffix != ".c" or not source.is_relative_to(root / "src"):
            continue
        name = source.relative_to(root / "src").as_posix()
        output = OBJECT_RE.search(entry["command"])
        if name in found or name.startswith("os_sim/") or output is None:
            continue
        if output[2].startswith("unit_") or output[2].endswith("_on_sim"):
            continue
        command = entry["command"].replace(" -fstack-usage", "")
        command = command.replace(output[0], " -S -emit-llvm -Wno-unused-command-line-argument -o -")
        found[name] = (name, Path(entry["directory"], output[1] + ".su"), command)
    return list(found.values())


def compile_unit(source, su_path, command, directory):
    arguments = command if sys.platform == "win32" else shlex.split(command)
    ir_text = subprocess.run(arguments, cwd=directory, check=True, capture_output=True, encoding="utf-8").stdout
    # A file of tables alone has no frames, and the compiler writes no record for it.
    su_text = su_path.read_text(encoding="utf-8") if su_path.exists() else ""
    return Unit(source, su_text, ir_text)


def main(argv, root=ROOT, bounded=BOUNDED):
    if len(argv) != 2:
        print("usage: stackcheck.py BUILD_DIRECTORY")
        return 2
    build = Path(argv[1])
    try:
        commands = json.loads((build / "compile_commands.json").read_text(encoding="utf-8"))
        with ThreadPoolExecutor(JOBS) as pool:
            units = list(pool.map(lambda job: compile_unit(*job, build), engine_commands(commands, root)))
        if not units:
            print(f"stackcheck: {build} compiles no engine source")
            return 2
        result = analyse(units, bounded)
        problems = result.problems + missing_checks(bounded, root)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"stackcheck: {error}")
        return 2
    for problem in problems:
        print(f"stackcheck: {problem}")
    print(f"stackcheck: heaviest path {result.total:,} bytes of {STACK_LIMIT_BYTES:,}: {' -> '.join(result.path)}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
