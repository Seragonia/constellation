---
graph: true
---

# openCypher

Constellation implements openCypher 9 as tested by the openCypher TCK 2024.3, with the [extensions](#extensions) below. The examples use the [example graph](../data-model.md#example-graph).

## Match

```cypher
MATCH (p:Person)-[k:KNOWS]->(friend:Person)
WHERE k.since >= 2019
RETURN p.name AS person, friend.name AS friend, k.since AS since
ORDER BY since
```

```text
person | friend   | since
Ada    | Grace    | 2019
Grace  | Linus    | 2020
Linus  | Margaret | 2021
```

`OPTIONAL MATCH` keeps the row when nothing matches.

```cypher
MATCH (p:Person)
OPTIONAL MATCH (p)-[:WORKS_AT]->(c:Company)
RETURN p.name AS person, c.name AS company
ORDER BY person
```

```text
person   | company
Ada      | Acme
Alan     | Acme
Grace    | Globex
Linus    | Globex
Margaret |
```

## Patterns

| Pattern | Matches |
|---|---|
| `(n:Person)` | Nodes with the label |
| `(n:Person&!Company)` | Label expressions with `&`, `|` and `!` |
| `(n:Person WHERE n.age > 40)` | A condition inside the pattern |
| `(n {name: 'Ada'})` | Property values |
| `(a)-[r]->(b)`, `(a)<-[r]-(b)`, `(a)-[r]-(b)` | A direction, or either one |
| `(a)-[:KNOWS|WORKS_AT]->(b)` | One of several types |
| `(a)-[:KNOWS*1..3]->(b)` | One to three relationships |
| `(a)-[:KNOWS]->+(b)` | One or more relationships |
| `((x)-[:KNOWS]->(y)){1,3}` | A group repeated one to three times |

## Paths

`shortestPath` finds one shortest path, `allShortestPaths` all of them.

```cypher
MATCH p = shortestPath((a:Person {name: 'Ada'})-[:KNOWS*]->(b:Person {name: 'Margaret'}))
RETURN [n IN nodes(p) | n.name] AS names, length(p) AS hops
```

```text
names                              | hops
["Ada","Grace","Linus","Margaret"] | 3
```

The GQL forms work too: `ANY SHORTEST`, `ALL SHORTEST`, `SHORTEST 3` and `SHORTEST 3 GROUPS`.

```cypher
MATCH p = SHORTEST 2 (a:Person {name: 'Ada'})-[:KNOWS]->+(b:Person {name: 'Linus'})
RETURN [n IN nodes(p) | n.name] AS names
```

```text
names
["Ada","Grace","Linus"]
["Ada","Alan","Grace","Linus"]
```

## Group and sort

Items beside an aggregate are the grouping keys.

```cypher
MATCH (p:Person)-[:WORKS_AT]->(c:Company)
RETURN c.name AS company, count(*) AS people, avg(p.age) AS average_age, collect(p.name) AS names
ORDER BY company
```

```text
company | people | average_age | names
Acme    | 2      | 38.5        | ["Ada","Alan"]
Globex  | 2      | 37.5        | ["Grace","Linus"]
```

`WITH` passes rows to the next part of a query, so a `WHERE` after it can filter on an aggregate.

```cypher
MATCH (p:Person)-[:KNOWS]->(friend)
WITH p, count(friend) AS friends
WHERE friends > 1
RETURN p.name AS name, friends
```

```text
name | friends
Ada  | 2
```

`DISTINCT`, `ORDER BY … DESC`, `SKIP`, `LIMIT`, `UNION` and `UNION ALL` work as in the openCypher specification.

## Subqueries

```cypher
MATCH (p:Person)
RETURN p.name AS name,
       COUNT { (p)-[:KNOWS]->() } AS friends,
       EXISTS { (p)-[:WORKS_AT]->(:Company {city: 'Paris'}) } AS in_paris
ORDER BY name
```

```text
name     | friends | in_paris
Ada      | 2       | false
Alan     | 1       | false
Grace    | 1       | true
Linus    | 1       | true
Margaret | 0       | false
```

`CALL (p) { … }` runs a query for each row. The variables in the parentheses are visible inside.

```cypher
MATCH (c:Company)
CALL (c) {
  MATCH (p:Person)-[:WORKS_AT]->(c)
  RETURN p.name AS oldest, p.age AS age ORDER BY age DESC LIMIT 1
}
RETURN c.name AS company, oldest, age
ORDER BY company
```

```text
company | oldest | age
Acme    | Alan   | 41
Globex  | Grace  | 45
```

## Write

```cypher
CREATE (:Person {id: 6, name: 'Barbara', age: 28})
```

`MERGE` matches a pattern, or creates it when nothing matches.

```cypher
MERGE (p:Person {id: 6})
  ON CREATE SET p.created = date()
  ON MATCH SET p.age = 29
RETURN p.name AS name, p.age AS age
```

```text
name    | age
Barbara | 29
```

Two `MERGE` statements that run at the same moment can both create the node. A [uniqueness constraint](../indexes.md#uniqueness) prevents it, and makes the lookup fast.

`SET` and `REMOVE` change labels and properties.

```cypher
MATCH (p:Person {id: 6})
SET p:Pioneer, p += {name: 'Barbara L.', language: 'CLU'}
REMOVE p.age
RETURN labels(p) AS labels, properties(p) AS properties
```

```text
labels               | properties
["Person","Pioneer"] | {"id":6,"language":"CLU","name":"Barbara L."}
```

`DELETE` refuses a node that still has relationships. `DETACH DELETE` deletes them with it.

```cypher
MATCH (p:Person {name: 'Ada'}) DELETE p
```

```text
statement: error 405: a node to delete still has relationships; use DETACH DELETE
```

```cypher
MATCH (p:Person {id: 6}) DETACH DELETE p
```

## Lists and maps

```cypher
UNWIND [{name: 'Ada', langs: ['C', 'Lisp']}, {name: 'Alan', langs: ['C']}] AS row
UNWIND row.langs AS lang
RETURN lang, collect(row.name) AS people
ORDER BY lang
```

```text
lang | people
C    | ["Ada","Alan"]
Lisp | ["Ada"]
```

`UNWIND $rows AS row` over a list parameter is the way to write many rows in one statement.

## Procedures

`CALL name(…) YIELD …` runs a procedure and gives rows to the rest of the query.

| Procedures | Page |
|---|---|
| `algo.*` | [Graph algorithms](../algorithms.md) |
| `fts.search`, `fts.query`, `fts.count` | [Full-text search](../full-text-search.md) |
| `vector.search_exact`, `vector.search_approx` | [Vector search](../vector-search.md) |
| `db.indexes` | [Indexes and constraints](../indexes.md) |
| `db.analyze` | [Querying](index.md#see-the-plan) |

## Extensions

These are not part of openCypher 9: `FOREACH`, `CALL { }` subqueries, `COUNT { }`, `COLLECT { }`, `LOAD CSV`, `COPY`, index and constraint commands, `elementId()`, type predicates such as `x IS :: INTEGER`, and the search and algorithm procedures.

`CALL { … } IN TRANSACTIONS` is refused: a statement commits once, at its end. To load in batches, use [`COPY` with `batch_rows`](../import.md#options-of-a-load).
