"""Fails when the Java or Python binding drifts from bindings/api.toml or from include/constellation.h."""

import ast
import re
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BINDINGS = ROOT / "bindings"
JAVA = BINDINGS / "java" / "src" / "io" / "constellation"
PYTHON = BINDINGS / "python"
OBJECT_METHODS = {"equals", "hashCode", "toString"}


def java_methods(name):
    text = (JAVA / f"{name}.java").read_text(encoding="utf-8")
    found = re.findall(r"^    public (?:static )?(?:final )?[\w<>\[\], ?.]+ (\w+)\(", text, re.MULTILINE)
    return set(found) - OBJECT_METHODS


def c_tables():
    text = (PYTHON / "_constellation.c").read_text(encoding="utf-8")
    tables = re.finditer(r"static PyMethodDef (\w+)_methods\[\] = \{(.*?)\};", text, re.DOTALL)
    return {m.group(1): set(re.findall(r'M\("(\w+)"', m.group(2))) for m in tables}


def python_methods():
    """Public names of each package class: its own methods and properties plus those of its extension base."""
    bases = {"Database": "db", "Connection": "conn", "Statement": "stmt", "Result": "result", "Batch": "batch"}
    bases |= {"ValueReader": "reader", "ValueWriter": "writer", "Lob": "lob"}
    tables = c_tables()
    tree = ast.parse((PYTHON / "constellation" / "__init__.py").read_text(encoding="utf-8"))
    out = {}
    for node in tree.body:
        if isinstance(node, ast.ClassDef) and node.name in bases:
            own = {f.name for f in node.body if isinstance(f, ast.FunctionDef)}
            out[node.name] = {n for n in own | tables[bases[node.name]] if not n.startswith("_")}
    return out


def surface_problems(api):
    problems = []
    py = python_methods()
    for cls in api["class"]:
        name = cls["name"]
        for lang, actual in (("java", java_methods(name)), ("python", py.get(name, set()))):
            expected = set(cls[lang])
            for missing in sorted(expected - actual):
                problems.append(f"{lang} {name}.{missing} is in api.toml but not in the binding")
            for extra in sorted(actual - expected):
                problems.append(f"{lang} {name}.{extra} is in the binding but not in api.toml")
    return problems


def header_codes():
    text = (ROOT / "include" / "constellation.h").read_text(encoding="utf-8")
    return {
        name: int(value)
        for name, value in re.findall(r"#define CN_((?:ERR|PHASE|DIAG)_\w+|COMMIT_UNKNOWN)\s+(\d+)u?", text)
    }


def code_problems():
    codes = header_codes()
    errors = {k: v for k, v in codes.items() if k.startswith("ERR_") or k == "COMMIT_UNKNOWN"}
    java_text = (JAVA / "ConstellationException.java").read_text(encoding="utf-8")
    java = {k: int(v) for k, v in re.findall(r"public static final int (\w+) = (\d+);", java_text)}
    py_text = (PYTHON / "constellation" / "__init__.py").read_text(encoding="utf-8")
    py = {k: int(v) for k, v in re.findall(r"^((?:ERR_\w+|COMMIT_UNKNOWN)) = (\d+)$", py_text, re.MULTILINE)}
    problems = []
    for lang, actual, expected in (("java", java, codes), ("python", py, errors)):
        if actual != expected:
            diff = sorted(set(actual.items()) ^ set(expected.items()))
            problems.append(f"{lang} status codes differ from constellation.h: {diff}")
    return problems


def blocking_problems(api):
    """A blocking engine call in the extension must sit on a line inside UNLOCKED(...)."""
    calls = set(api["blocking"]["calls"])
    problems = []
    text = (PYTHON / "_constellation.c").read_text(encoding="utf-8")
    text = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group().count("\n"), text, flags=re.DOTALL)
    for number, line in enumerate(text.splitlines(), 1):
        for call in re.findall(r"\b(cn_\w+)\(", line):
            if call in calls and "UNLOCKED(" not in line:
                problems.append(f"_constellation.c:{number}: {call} runs with the GIL held")
    return problems


def native_problems():
    """Every native method Native.java declares has its JNI function, and no other exists."""
    declared = set(re.findall(r"static native \S+ (\w+)\(", (JAVA / "Native.java").read_text(encoding="utf-8")))
    defined = set(re.findall(r"^FN\(\w+, (\w+)\)", (BINDINGS / "java" / "cn_jni.c").read_text(encoding="utf-8"), re.M))
    return [f"Native.{n} has no JNI function" for n in sorted(declared - defined)] + [
        f"cn_jni.c defines {n}, which Native.java does not declare" for n in sorted(defined - declared)
    ]


def main():
    api = tomllib.loads((BINDINGS / "api.toml").read_text(encoding="utf-8"))
    problems = surface_problems(api) + code_problems() + blocking_problems(api) + native_problems()
    for problem in problems:
        print(problem)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
