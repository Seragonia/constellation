# Constellation

Constellation is an embedded graph database written in C. It runs inside your process, stores property graphs and RDF in one file, and answers openCypher, GQL, Gremlin, SPARQL and GraphQL. There is no server to install.

```sh
constellation people.db "CREATE (:Person {name: 'Ada'})-[:KNOWS]->(:Person {name: 'Alan'})"
constellation people.db "MATCH (a:Person)-[:KNOWS]->(b) RETURN a.name AS name, b.name AS knows"
```

```text
name | knows
Ada  | Alan
```

[Install it](installation.md), then follow the [quick start](quick-start.md).

## Features

- [Five query languages](query/index.md) over the same storage, with `EXPLAIN` and `PROFILE`.
- A [memory limit](memory.md) set when the database opens. Queries, loads and algorithms use temp files when the data does not fit.
- [ACID transactions](transactions.md): snapshot isolation by default, serializable on request. A commit returns once it is on disk.
- [Import](import.md) and [export](export.md) of CSV, JSON, Parquet, Arrow, GraphML and the RDF formats.
- [Full-text](full-text-search.md) and [vector](vector-search.md) search, callable from a graph query.
- [26 graph algorithms](algorithms.md), such as PageRank, shortest paths and community detection.
- A [shell](guides/shell.md), a [C API](guides/c.md), and [Python](guides/python.md) and [Java](guides/java.md) bindings.

## When to use it

- Your application follows relationships: friends of friends, dependencies, ownership, shared devices.
- You want the database in your process, in one file, with nothing to run beside it.
- The graph is larger than the memory you can give it.
- One query must combine graph patterns with text or vector search.
- You need RDF and SPARQL without a server.

## When to use something else

- **Several machines write to the same data.** One process at a time can write to a Constellation file. Use a database server.
- **Heavy reports over large tables, or frequent large imports.** An analytical database such as DuckDB is faster there. The [benchmarks](bench/comparison.md) show by how much.
- **You need years of production use behind the database.** Constellation is at version 0.1.1.

## License

Constellation is released under the [MIT license](https://github.com/Seragonia/constellation/blob/main/LICENSE).
