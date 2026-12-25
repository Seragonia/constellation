# Data model

## Property graph

- A **node** has any number of labels, such as `Person`, and properties, such as `name`.
- A **relationship** goes from one node to another. It has one type, such as `KNOWS`, and properties.
- A **property** is a name and a value. The same property can hold values of different types on different nodes.

There is no schema to declare. Labels, types and properties exist once data uses them. [Constraints](indexes.md) add rules where you want them.

## Example graph

The examples of this documentation use this graph.

```cypher
CREATE (ada:Person {id: 1, name: 'Ada', age: 36}),
       (alan:Person {id: 2, name: 'Alan', age: 41}),
       (grace:Person {id: 3, name: 'Grace', age: 45}),
       (linus:Person {id: 4, name: 'Linus', age: 30}),
       (margaret:Person {id: 5, name: 'Margaret', age: 38}),
       (acme:Company {id: 1, name: 'Acme', city: 'London'}),
       (globex:Company {id: 2, name: 'Globex', city: 'Paris'}),
       (ada)-[:KNOWS {since: 2015}]->(alan),
       (ada)-[:KNOWS {since: 2019}]->(grace),
       (alan)-[:KNOWS {since: 2012}]->(grace),
       (grace)-[:KNOWS {since: 2020}]->(linus),
       (linus)-[:KNOWS {since: 2021}]->(margaret),
       (ada)-[:WORKS_AT {role: 'Engineer'}]->(acme),
       (alan)-[:WORKS_AT {role: 'Engineer'}]->(acme),
       (grace)-[:WORKS_AT {role: 'Director'}]->(globex),
       (linus)-[:WORKS_AT {role: 'Engineer'}]->(globex)
```

## Value types

| Type | Example in openCypher | Can be a property |
|---|---|---|
| Boolean | `true` | Yes |
| Integer, 64-bit | `42` | Yes |
| Float, 64-bit | `1.5` | Yes |
| Decimal, any precision | Bound as a parameter or imported | Yes |
| String, UTF-8 | `'Ada'` | Yes |
| Bytes | Bound as a parameter or imported | Yes |
| Date | `date('2026-01-31')` | Yes |
| Local time, time with offset | `localtime('12:00')`, `time('12:00+01:00')` | Yes |
| Local datetime, zoned datetime | `localdatetime('2026-01-31T12:00')`, `datetime('2026-01-31T12:00[Europe/Paris]')` | Yes |
| Duration | `duration('P1M')` | Yes |
| UUID | Bound as a parameter or imported | Yes |
| Vector | `vector([0.1, 0.2], 'f32')` | Yes |
| List | `[1, 2, 3]` | Yes, when its items have one simple type |
| Map | `{city: 'Paris'}` | No |
| Node, relationship, path | From a pattern | No |

`valueType` names the type of a value.

```cypher
RETURN valueType(1.5) AS f, valueType([1, 2]) AS l, valueType(date('2026-01-31')) AS d
```

```text
f              | l                               | d
FLOAT NOT NULL | LIST<INTEGER NOT NULL> NOT NULL | DATE NOT NULL
```

A property that is missing reads as `null`. Setting a property to `null` removes it.

## Identifiers

`id(n)` and `elementId(n)` identify a node or a relationship inside one database. The id of a deleted node is never used again. For identifiers of your own, use a property with a [uniqueness constraint](indexes.md), as `id` is in the example graph.

## Several graphs

A database starts with one property graph and one RDF dataset, both named `default`. openCypher, GQL, Gremlin and GraphQL read the property graph, SPARQL reads the RDF dataset. GQL can [create more graphs](query/gql.md#graphs). The two models do not see each other's data.
