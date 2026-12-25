---
graph: true
---

# GQL

The GQL front end follows the public openGQL grammar and is checked against the openGQL TCK. No conformance to ISO/IEC 39075 is claimed. Patterns, expressions and [functions](functions.md) work as in [openCypher](opencypher.md). The examples use the [example graph](../data-model.md#example-graph) and run with `-l gql`.

## Match

```gql
MATCH (p:Person)-[w:WORKS_AT]->(c:Company)
WHERE c.city = 'London'
RETURN p.name AS name, w.role AS role
ORDER BY name
```

```text
name | role
Ada  | Engineer
Alan | Engineer
```

## Filter and compute

`FILTER` is a `WHERE` of its own, and `LET` adds a column. `GROUP BY` names the grouping keys.

```gql
MATCH (p:Person)
LET decade = p.age / 10 * 10
FILTER decade > 30
RETURN decade, count(*) AS people
GROUP BY decade
ORDER BY decade
```

```text
decade | people
40     | 2
```

`NEXT` feeds the rows of one query to another.

```gql
MATCH (p:Person)-[:KNOWS]->(f)
RETURN p, count(*) AS friends GROUP BY p
NEXT
FILTER friends > 1
RETURN p.name AS name, friends
```

```text
name | friends
Ada  | 2
```

## Paths

```gql
MATCH p = ANY SHORTEST (a:Person WHERE a.name = 'Ada')-[:KNOWS]->+(b:Person WHERE b.name = 'Margaret')
RETURN path_length(p) AS hops
```

```text
hops
3
```

## Combine results

`UNION`, `EXCEPT` and `INTERSECT` take `ALL` or `DISTINCT`.

```gql
MATCH (p:Person) RETURN p.name AS name
EXCEPT
MATCH (p:Person)-[:KNOWS]->() RETURN p.name AS name
```

```text
name
Margaret
```

## Write

`INSERT` creates, `SET`, `REMOVE` and `DETACH DELETE` change and delete.

```gql
INSERT (:Person {id: 6, name: 'Barbara', age: 28})
```

## Transactions

```gql title="move.gql"
START TRANSACTION;
MATCH (p:Person WHERE p.name = 'Barbara') SET p.age = 29;
MATCH (p:Person WHERE p.name = 'Barbara') RETURN p.age AS inside;
ROLLBACK;
MATCH (p:Person WHERE p.name = 'Barbara') RETURN p.age AS after;
```

```sh
constellation -l gql -f move.gql people.db
```

```text
inside
29
after
28
```

`START TRANSACTION READ ONLY` refuses writes.

## Graphs

GQL can create graphs beside `default` and query one of them.

```gql title="graphs.gql"
CREATE GRAPH cities ANY;
SESSION SET GRAPH cities;
INSERT (:City {name: 'Rome'});
SESSION RESET;
USE cities MATCH (c:City) RETURN c.name AS name;
DROP GRAPH cities;
```

```sh
constellation -l gql -f graphs.gql people.db
```

```text
name
Rome
```

`SESSION SET GRAPH` lasts for the connection. The other languages always use `default`.

## Differences from openCypher

| openCypher | GQL |
|---|---|
| `CREATE` | `INSERT` |
| `UNWIND list AS x` | `FOR x IN list` |
| `WITH … WHERE` | `LET`, `FILTER`, `NEXT` |
| Grouping by the items beside an aggregate | `GROUP BY` |
| `+` joins strings | `||` joins strings |
| `//` comments | `//` and `--` comments |

## Not supported

`OTHERWISE`, `FOR … WITH ORDINALITY`, `FOR … WITH OFFSET`, undirected `~` edges, schemas other than `/`, graph types, `AS COPY OF`, session parameters and `SESSION SET TIME ZONE` are refused with an error that names them.
