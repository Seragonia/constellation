# Limits

## Not available

- Binaries, a PyPI package and a Maven package. [Build from source](installation.md).
- A server, a network protocol, or drivers of other databases.
- Several processes writing to one file.
- User accounts, access control inside a database, encryption of the file.
- Savepoints and nested transactions.
- Network drives, and disks with sectors larger than 4 KB.
- Functions written in Python or Java. The C API can [register functions](guides/c.md#main-functions).

## Query languages

- [GQL](query/gql.md#not-supported), [Gremlin](query/gremlin.md#not-supported), [SPARQL](query/sparql.md#not-supported) and [GraphQL](query/graphql.md#limits) list what they refuse.
- openCypher has no `CALL { … } IN TRANSACTIONS` and no `SHOW INDEXES`. Use `COPY` with `batch_rows`, and `CALL db.indexes()`.
- openCypher cannot create a second property graph. GQL can.
- A property cannot hold a map, or a list with items of different types.

## Known slow cases

| Case | What to do |
|---|---|
| `MERGE` or `MATCH` on a property without an index | Create an [index or a constraint](indexes.md) |
| A condition on the length of a path, such as `length(p) > 3` | Put the bound in the pattern: `[:KNOWS*4..]` |
| `EXISTS { }` nested several times | Write one pattern, or use `WITH` between steps |
| Grouping by a whole node and its properties | Group by the node, then read the properties |
| One statement per row in a program | Send many rows as a list and `UNWIND` it, or use `COPY` |
| Long chains of `choose()` in Gremlin | Use openCypher's `CASE` |

## Sizes

| Item | Limit |
|---|---|
| Memory limit | 32 MiB at least |
| Worker threads | 64 |
| Background algorithm jobs at a time | 4 |
| Nodes, relationships, file size | The disk |

A load and queries over 100 million nodes and 900 million relationships ran with a memory limit of 100 MiB. The [benchmarks](bench/comparison.md) have the details.
