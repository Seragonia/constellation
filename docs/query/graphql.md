---
graph: true
---

# GraphQL

Constellation runs GraphQL queries and mutations over the property graph. You first store a schema that says which labels and relationships the types stand for. The examples use the [example graph](../data-model.md#example-graph) and run with `-l graphql`.

## Store a schema

A document that holds only type definitions is stored as the schema of the graph.

```graphql title="schema.graphql"
type Person @node(label: "Person") {
  id: Int
  name: String
  age: Int
  knows: [Person!]! @relationship(type: "KNOWS", direction: OUT)
  worksAt: [Company!]! @relationship(type: "WORKS_AT", direction: OUT)
}

type Company @node(label: "Company") {
  name: String
  city: String
}
```

```sh
constellation -l graphql people.db "$(cat schema.graphql)"
```

| Directive | On | Meaning |
|---|---|---|
| `@node(label)` | A type | The label of its nodes |
| `@relationship(type, direction)` | A field | The relationships to follow, `OUT` or `IN` |
| `@property(name)` | A field | The property, when its name differs from the field |
| `@id` | A field | The field holds the element id |

## Query

Each type gives a list field, `person`, and a field that takes an id, `personById`.

```graphql
{
  person(where: {name: {eq: "Ada"}}) {
    name
    knows { name }
    worksAt { name city }
  }
}
```

```text
response
{"data":{"person":[{"name":"Ada","knows":[{"name":"Alan"},{"name":"Grace"}],"worksAt":[{"name":"Acme","city":"London"}]}]}}
```

The answer is one row with one column, `response`, that holds the JSON text.

```graphql
{ person(where: {age: {gte: 38}}, orderBy: {age: DESC}, first: 2) { name age } }
```

```text
response
{"data":{"person":[{"name":"Grace","age":45},{"name":"Alan","age":41}]}}
```

| Argument | Values |
|---|---|
| `where` | A filter per field, combined with `and`, `or` and `not` |
| `orderBy` | A field and `ASC` or `DESC` |
| `first` | The number of items |
| `after` | The `_cursor` of the item to continue after |

| Field type | Filters |
|---|---|
| `Int`, `Float` | `eq`, `ne`, `lt`, `lte`, `gt`, `gte`, `in`, `isNull` |
| `String` | The same, and `contains`, `startsWith`, `endsWith` |
| `Boolean`, a list of scalars | `eq`, `ne`, `isNull` |
| `ID` | `eq`, `ne`, `in`, `isNull` |
| A list of nodes | `some`, `none`, `every` |

## Change data

Each type gives `create`, `update` and `delete` mutations. They return the nodes they changed.

```graphql
mutation { createPerson(input: {id: 6, name: "Barbara", age: 28}) { name age } }
```

```text
response
{"data":{"createPerson":[{"name":"Barbara","age":28}]}}
```

```graphql
mutation { updatePerson(where: {name: {eq: "Barbara"}}, set: {age: 29}) { name age } }
```

```text
response
{"data":{"updatePerson":[{"name":"Barbara","age":29}]}}
```

```graphql
mutation { deletePerson(where: {name: {eq: "Barbara"}}) { name } }
```

```text
response
{"data":{"deletePerson":[{"name":"Barbara"}]}}
```

The mutations of one request are one transaction. `connect` and `disconnect` inside an input write relationships.

## Limits

- `Int` is 32-bit, as GraphQL defines it. Use the scalar `Long` for a 64-bit integer. It is written as a string.
- Introspection answers `__schema` and `__type`, except the field `inputFields` of a generated input type, which fails with error 901. Tools that send the full introspection query are affected.
- Subscriptions are refused.
- Full-text search, vector search and graph algorithms are not available.
