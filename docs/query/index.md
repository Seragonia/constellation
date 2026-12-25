---
graph: true
---

# Querying

## Choose a language

| Language | Reads and writes | Use it for |
|---|---|---|
| [openCypher](opencypher.md) | Property graph | Everything. It is the default, and the only language with `COPY`, indexes and constraints |
| [GQL](gql.md) | Property graph | The ISO language close to openCypher, with several graphs and transactions in the text |
| [Gremlin](gremlin.md) | Property graph | Step-by-step traversals |
| [GraphQL](graphql.md) | Property graph | Nested JSON answers for a front end |
| [SPARQL](sparql.md) | RDF dataset | RDF data |

In the shell, `-l gql` or `.language gql` selects the language. In the [Python](../guides/python.md), [Java](../guides/java.md) and [C](../guides/c.md) interfaces, it is an argument of `prepare`.

## Parameters

Write `$name` in the statement and bind the value apart from it. A value bound this way is never parsed as query text.

```sh
constellation --param age=int:40 people.db "MATCH (p:Person) WHERE p.age > \$age RETURN p.name AS name ORDER BY name"
```

```text
name
Alan
Grace
```

A label, a relationship type or a property name in a pattern cannot be a parameter.

## See the plan

`--explain` prints the plan of a statement and does not run it. `--profile` runs the statement and prints the plan with what each operator did.

```sh
constellation --explain people.db "MATCH (a:Person)-[:KNOWS]->(b) WHERE a.age > 35 RETURN b.name"
```

```text
id | parent | operator | rows               | pages              | temp_bytes | min_slabs | eager | stage | grant_bytes | detail
0  |        | Result   | 1.1904761904761905 | 0.0                | 0.0        | 0         |       | 0     | 4194304     |
1  | 0      | Project  | 1.1904761904761905 | 0.0                | 0.0        | 0         |       | 0     |             |
2  | 1      | Expand   | 1.1904761904761905 | 1.6666666666666665 | 0.0        | 0         |       | 0     |             |
3  | 2      | Project  | 1.6666666666666665 | 0.0                | 0.0        | 0         |       | 0     |             |
4  | 3      | Filter   | 1.6666666666666665 | 0.0                | 0.0        | 0         |       | 0     |             |
5  | 4      | Scan     | 5.0                | 0.0                | 0.0        | 5         |       | 0     |             |
```

Read it from the bottom: `Scan` reads the nodes, `Filter` keeps some, `Expand` follows the relationships. `rows` and `pages` are estimates.

`--profile` adds measured columns:

| Column | Meaning |
|---|---|
| `rows_in`, `rows_out` | Rows the operator received and produced |
| `cpu_ns` | Processor time, in nanoseconds |
| `io_wait_ns` | Time spent waiting for the disk |
| `temp_written`, `temp_read` | Bytes that went through temp files |

A `Scan` with many more rows than the `Filter` above it lets through is a sign that an [index](../indexes.md) would help.

`CALL db.analyze()` refreshes the statistics that the estimates come from. Run it after a large change.
