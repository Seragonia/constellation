# Constellation

An embedded graph database written in C, for property graphs and RDF. It runs openCypher, GQL, Gremlin, SPARQL and GraphQL inside your process, stays under a fixed memory limit and spills to disk.

[![CI](https://github.com/Seragonia/constellation/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/Seragonia/constellation/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

## Features

- A library linked into your process, with a command-line shell. No server.
- Labelled property graphs and RDF graphs in one storage engine.
- Query languages: openCypher, GQL, Gremlin, SPARQL and GraphQL, with `EXPLAIN` and `PROFILE`.
- A memory limit and a thread count set at open. Statements, bulk loads, index builds and algorithms use temp files when the data does not fit.
- ACID transactions: snapshot isolation by default, serializable on request, every commit synced to disk.
- `COPY` in and out of CSV, TSV, JSON Lines, JSON, Parquet, Arrow, N-Triples, N-Quads, Turtle, TriG, GraphML, RDF/XML and JSON-LD, with gzip and zstd.
- Full-text search with BM25 scores, and exact and approximate vector search.
- Graph algorithms called from queries, such as `CALL algo.pagerank(...)`: BFS, shortest paths, connected components, PageRank, Louvain, Leiden, betweenness, max flow and more.
- A C API in `include/constellation.h`, and Python and Java bindings.

Windows x64 is the supported platform. The same tests run on Linux x64 and macOS (ARM64 and Intel) in CI.

## Build

On Windows: Visual Studio 2022 or later with the C++ tools, and PowerShell. The first command fetches the pinned LLVM 23.1.6, CMake 4.5.1 and Ninja 1.13.2 into `tools\` and checks their SHA-256.

```bat
powershell -File build\toolchain.ps1
build.cmd release test
```

`build.cmd` takes a preset from `CMakePresets.json`: `debug`, `asan` (AddressSanitizer and UndefinedBehaviorSanitizer) or `release`. The build goes to `out\<preset>`, and `test` runs `ctest`. The shell is `out\release\src\cli\constellation.exe`:

```bat
out\release\src\cli\constellation.exe --memory 64m :memory: "RETURN 1 + 1 AS two"
```

On Linux and macOS: CMake 3.28 or later, Ninja, and Clang 19 or later or GCC 15 or later; Apple's own Clang does not compile the engine, Homebrew's `llvm` does, or conda-forge's `clang` on an Intel Mac, where Homebrew has no ready build. `CC` names the compiler, the newest `clang-NN` on the path without it. The presets are the same, and the build goes to `out/<preset>`:

```sh
sh build.sh release test
out/release/src/cli/constellation --memory-scope engine --memory 64m :memory: "RETURN 1 + 1 AS two"
```

macOS cannot cap the memory of a process, so the shell runs there with `--memory-scope engine` only.

`python build/inputs.py` fetches the published test suites that some of the tests read. `python tools/docs_check.py out/release` runs the examples of the documentation.

The Python binding needs Python 3.11. The package is built in `out/<preset>/bindings/python`.

## C example

```c
#include <constellation.h>
#include <stdio.h>
#include <string.h>

static cn_error err;

static int run(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    if (cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &err) != CN_OK ||
        cn_execute(stmt, &result, &err) != CN_OK)
        return fprintf(stderr, "%s\n", cn_error_message(&err)), 1;
    cn_status status;
    while ((status = cn_result_next(result, &batch, &err)) == CN_OK) {
        uint32_t rows;
        cn_batch_rows(batch, &rows);
        for (uint32_t row = 0; row < rows; row++) {
            cn_value v;
            cn_batch_value(batch, 0, row, &v);
            if (v.type == CN_TYPE_STRING)
                printf("%.*s\n", (int)v.u.bytes.len, (const char *)v.u.bytes.ptr);
        }
        cn_batch_release(batch);
    }
    cn_result_close(result);
    cn_stmt_close(stmt);
    return status == CN_EOF ? 0 : (fprintf(stderr, "%s\n", cn_error_message(&err)), 1);
}

int main(void)
{
    cn_open_options options = {.struct_size = sizeof options, .memory_limit = 64u << 20};
    cn_db db;
    cn_conn conn;
    if (cn_open(":memory:", 8, &options, &db, &err) != CN_OK || cn_connect(db, &conn, &err) != CN_OK)
        return fprintf(stderr, "%s\n", cn_error_message(&err)), 1;
    int failed = run(conn, "CREATE (:Person {name: 'Ada'})-[:KNOWS]->(:Person {name: 'Alan'})") ||
                 run(conn, "MATCH (a:Person)-[:KNOWS]->(b:Person) RETURN b.name");
    cn_disconnect(conn);
    cn_close(db);
    return failed;
}
```

## Python example

```python
import constellation as cn

with cn.open(memory_limit=64 << 20) as db, db.connect() as conn:
    conn.execute("CREATE (:Person {name: 'Ada'})-[:KNOWS]->(:Person {name: 'Alan'})").close()
    with conn.execute("MATCH (a:Person)-[:KNOWS]->(b) WHERE a.name = $name RETURN b.name", {"name": "Ada"}) as result:
        print(result.fetchall())  # [('Alan',)]
```

## Documentation

- [User documentation](https://seragonia.github.io/constellation/): installation, guides, query languages and examples.
- [Architecture](docs/architecture/00-overview.md): one file per subsystem, from storage to the query languages.
- [C API](docs/architecture/20-c-api.md) and [bindings](docs/architecture/21-bindings.md).
- [Benchmarks](docs/bench/comparison.md).

## License

MIT. See [LICENSE](LICENSE).

Third-party code: [NOTICE](NOTICE) lists each component, its license and its files; the license texts are in [LICENSES](LICENSES).
