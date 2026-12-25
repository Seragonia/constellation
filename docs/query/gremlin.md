---
graph: true
---

# Gremlin

Constellation runs Gremlin traversals written as text, in the grammar of Apache TinkerPop 3.8.3. There is no Gremlin Server and no support for TinkerPop drivers. The examples use the [example graph](../data-model.md#example-graph) and run with `-l gremlin`.

## Find

```gremlin
g.V().hasLabel('Person').has('age', gt(37)).order().by('age').values('name')
```

```text
result
Margaret
Alan
Grace
```

## Follow relationships

```gremlin
g.V().has('Person', 'name', 'Ada').out('KNOWS').out('KNOWS').dedup().values('name')
```

```text
result
Grace
Linus
```

```gremlin
g.V().has('Person', 'name', 'Ada').repeat(out('KNOWS')).until(has('name', 'Linus')).path().by('name')
```

```text
result
["Ada","Grace","Linus"]
["Ada","Alan","Grace","Linus"]
```

## Group and shape

```gremlin
g.V().hasLabel('Company').project('company', 'staff').by('name').by(__.in('WORKS_AT').count())
```

```text
result
{"company":"Acme","staff":2}
{"company":"Globex","staff":2}
```

## Write

```gremlin
g.addV('Person').property('id', 6).property('name', 'Barbara')
```

```text
result
{"id":8,"labels":["Person"],"properties":{"id":6,"name":"Barbara"}}
```

```gremlin
g.V().has('name', 'Barbara').addE('KNOWS').to(__.V().has('name', 'Ada')).property('since', 2024).values('since')
```

```text
result
2024
```

```gremlin
g.V().has('name', 'Barbara').drop()
```

```text
result
```

## Run an algorithm

`call()` runs any [procedure](opencypher.md#procedures).

```gremlin
g.call('algo.has_cycle')
```

```text
result
false
```

## Differences from TinkerPop

- One row comes back per result. The column is named `result`.
- Integers of every width are 64-bit, and `float` and `double` are 64-bit floats.
- In a script, a blank line ends a traversal, not `;`.

## Not supported

Lambdas and Groovy code, bytecode, `io()` outside the [paths allowed](../access.md), and the steps `pageRank()`, `peerPressure()`, `connectedComponent()` and `shortestPath()`. Use the [algorithms](../algorithms.md) instead of the last four.
