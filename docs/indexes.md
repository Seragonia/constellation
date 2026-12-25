---
graph: true
---

# Indexes and constraints

## Create an index

An index finds nodes by the value of a property without reading them all.

```cypher
CREATE INDEX person_name IF NOT EXISTS FOR (p:Person) ON (p.name)
```

```cypher
CALL db.indexes()
```

```text
name        | type  | entityType | labelsOrTypes | properties | options
person_name | RANGE | NODE       | ["Person"]    | ["name"]   | {"indexConfig":{}}
```

| Statement | Index |
|---|---|
| `CREATE INDEX name FOR (p:Person) ON (p.name)` | One property |
| `CREATE INDEX name FOR (p:Person) ON (p.name, p.age)` | Several properties together. Used when a query gives a value for each |
| `CREATE INDEX name FOR ()-[k:KNOWS]-() ON (k.since)` | A property of a relationship |
| `CREATE FULLTEXT INDEX …` | Words. See [Full-text search](full-text-search.md) |
| `CREATE VECTOR INDEX …` | Vectors. See [Vector search](vector-search.md) |

`DROP INDEX person_name IF EXISTS` removes one. Without a name, an index is called `index_Person_name`.

An index can answer `=`, `IN`, `<`, `<=`, `>`, `>=` and `STARTS WITH`, for a pattern that names the label. On a small graph the planner reads all the nodes. When an index is faster, the plan shows `Seek` in place of `Scan`:

```sh
constellation people.db "UNWIND range(1, 20000) AS i CREATE (:Part {number: i})"
constellation people.db "CREATE INDEX part_number FOR (p:Part) ON (p.number)"
constellation --explain people.db "MATCH (p:Part) WHERE p.number > 5 AND p.number < 9 RETURN p"
```

```text
id | parent | operator | rows              | pages             | temp_bytes | min_slabs | eager | stage | grant_bytes | detail
0  |        | Result   | 2222.222222222222 | 0.0               | 0.0        | 0         |       | 0     | 4194304     |
1  | 0      | Project  | 2222.222222222222 | 0.0               | 0.0        | 0         |       | 0     |             |
2  | 1      | Filter   | 2222.222222222222 | 0.0               | 0.0        | 0         |       | 0     |             |
3  | 2      | Seek     | 6666.666666666667 | 6667.666666666667 | 0.0        | 0         |       | 0     |             |
```

## Uniqueness

```cypher
CREATE CONSTRAINT person_id FOR (p:Person) REQUIRE p.id IS UNIQUE
```

```cypher
CREATE (:Person {id: 1, name: 'Impostor'})
```

```text
statement: error 405: constraint violated
  near: person_id
```

A uniqueness constraint also works as an index. Several nodes may lack the property.

## Other constraints

| Condition | Rule |
|---|---|
| `REQUIRE p.id IS UNIQUE` | No two nodes have the same value |
| `REQUIRE (p.first, p.last) IS UNIQUE` | No two nodes have the same values together |
| `REQUIRE p.name IS NOT NULL` | Every node has the property |
| `REQUIRE p.id IS NODE KEY` | Every node has the property, and no two the same |

For relationships, write `FOR ()-[k:KNOWS]-()`, and `IS RELATIONSHIP KEY` for a key.

`DROP CONSTRAINT person_id IF EXISTS` removes one. Creating a constraint fails when the data already breaks it.

## Rules

- An index or a constraint is created and dropped by a statement of its own, not inside an explicit transaction.
- `CALL db.analyze()` refreshes the statistics of the planner. Run it after a large load.
- Each index makes writes slower. Create the ones your queries use.
