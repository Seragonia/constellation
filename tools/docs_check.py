"""Runs the examples of the user documentation: python tools/docs_check.py BUILD_DIR [--write] [PAGE.md ...]

Each page runs top to bottom in an empty directory with one database, people.db. A page with `graph: true` in its front
matter starts with the graph of docs/data-model.md. By the language of a fenced block:

  cypher, gql, gremlin, sparql, graphql   a statement, run by the shell
  sh                                      a script, with the shell as `constellation`
  python, java                            a program with its imports, over the bindings of the build
  any of these or another, with title=    a file of that name, written and not run
  text                                    after a block that ran: what it prints, compared, or filled in with --write

Other blocks (console, bat, c, none) are not run.
"""

import argparse
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
LANGUAGES = {"cypher": "opencypher", "gql": "gql", "gremlin": "gremlin", "sparql": "sparql", "graphql": "graphql"}
FENCE = re.compile(r'^( *)```(\w+)(?: title="([^"]+)")?\n(.*?)^\1```$', re.M | re.S)
PRINTS = re.compile(r"\n+ *```text\n(.*?)^ *```$", re.M | re.S)


def command(language, body, build, work):
    shell = [str(build / "src/cli/constellation"), "--memory-scope", "engine", "--memory", "128m", "--format", "table"]
    if language in LANGUAGES:
        return [*shell, "-l", LANGUAGES[language], "people.db", body]
    if language == "sh":
        words = " ".join(f"'{word}'" for word in shell).replace("\\", "/")
        return [shutil.which("bash"), "-c", f'constellation() {{ {words} "$@"; }}\n{body}']
    if language == "python":
        return [sys.executable, "-c", body]
    if language == "java":
        (work / "Example.java").write_text(body, encoding="utf-8")
        return ["java", "-cp", str(build / "bindings/java/constellation.jar"), "Example.java"]
    return None


def check(page, build, write):
    text = page.read_text(encoding="utf-8")
    env = os.environ | {"PYTHONPATH": str(build / "bindings/python"), "PYTHONIOENCODING": "utf-8"}
    ran, failed, out, at = 0, 0, [], 0
    with tempfile.TemporaryDirectory() as directory:
        work = pathlib.Path(directory)

        def run(language, body):
            args = command(language, body, build, work)
            done = subprocess.run(args, cwd=work, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            lines = done.stdout.decode("utf-8").splitlines()
            return done.returncode, "".join(line.rstrip() + "\n" for line in lines)

        if re.match(r"---\n(?:.*\n)*?graph: true\n", text):
            model = (ROOT / "docs/data-model.md").read_text(encoding="utf-8")
            run("cypher", next(m[4] for m in FENCE.finditer(model) if m[2] == "cypher"))
        for block in FENCE.finditer(text):
            indent, language, title, body = block.groups()
            body = re.sub(f"^{indent}", "", body, flags=re.M)
            if title:
                (work / title).write_text(body, encoding="utf-8", newline="\n")
                continue
            if language not in LANGUAGES and language not in ("sh", "python", "java"):
                continue
            if language in ("python", "java") and "import " not in body:
                continue
            prints = PRINTS.match(text, block.end())
            expected = re.sub(f"^{indent}", "", prints[1], flags=re.M) if prints else ""
            code, printed = run(language, body)
            ran += 1
            if write and prints:
                out += [text[at : prints.start(1)], re.sub("^(?=.)", indent, printed, flags=re.M)]
                at = prints.end(1)
                expected = printed
            if printed != expected or (code != 0 and "error" not in expected):
                failed += 1
                line = text.count("\n", 0, block.start()) + 1
                print(f"{page.name}:{line}: exit {code}\n{printed}--- expected\n{expected}")
    if write:
        page.write_text("".join(out) + text[at:], encoding="utf-8", newline="\n")
    return ran, failed


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("build", type=pathlib.Path)
    parser.add_argument("--write", action="store_true")
    parser.add_argument("pages", nargs="*", type=pathlib.Path)
    args = parser.parse_intermixed_args()
    pages = args.pages or sorted(p for p in (ROOT / "docs").rglob("*.md") if "architecture" not in p.parts)
    counts = [check(page.resolve(), args.build.resolve(), args.write) for page in pages]
    ran, failed = (sum(column) for column in zip(*counts, strict=True))
    print(f"{ran} examples, {failed} failed")
    return failed != 0


if __name__ == "__main__":
    sys.exit(main())
