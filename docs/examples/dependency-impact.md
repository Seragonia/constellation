# Dependency impact

A graph of services and libraries answers the question "what breaks if I change this?".

## Data

```csv title="components.csv"
name,team
web,front
api,core
billing,money
auth,core
db-client,core
crypto,security
```

```csv title="depends.csv"
component,on
web,api
web,auth
api,db-client
api,auth
billing,api
billing,db-client
auth,crypto
```

```cypher
COPY Component FROM 'components.csv' {header: true, key: 'name'},
     DEPENDS_ON FROM 'depends.csv' {header: true, from: 'component', from_label: 'Component', to: 'on', to_label: 'Component'}
```

```text
rows_read | nodes_loaded | rels_loaded | quads_loaded | rows_rejected | duplicates_dropped | nodes_created
13        | 6            | 7           | 0            | 0             | 0                  | 0
```

## What a change can break

Follow the dependencies backward from `crypto`. `level` is how many steps away a component is.

```cypher
MATCH (c:Component {name: 'crypto'})
CALL algo.bfs(['Component'], ['DEPENDS_ON'], [c], null, null, null, 'IN') YIELD node, level
WITH node, level WHERE level > 0
RETURN node.name AS component, node.team AS team, level
ORDER BY level, component
```

```text
component | team  | level
auth      | core  | 1
api       | core  | 2
web       | front | 2
billing   | money | 3
```

## Why a component is affected

```cypher
MATCH p = allShortestPaths((a:Component {name: 'web'})-[:DEPENDS_ON*]->(b:Component {name: 'crypto'}))
RETURN [n IN nodes(p) | n.name] AS chain
```

```text
chain
["web","auth","crypto"]
```

## The riskiest components

Count everything that depends on each component, directly or not.

```cypher
MATCH (c:Component)
OPTIONAL MATCH (user:Component)-[:DEPENDS_ON]->+(c)
RETURN c.name AS component, count(DISTINCT user) AS dependents
ORDER BY dependents DESC, component
LIMIT 3
```

```text
component | dependents
crypto    | 4
auth      | 3
db-client | 3
```

## Build order

`topological_sort` puts a component before those it points to, so the order of the build is the reverse.

```cypher
CALL algo.has_cycle(['Component'], ['DEPENDS_ON'])
```

```text
has_cycle
false
```

```cypher
CALL algo.topological_sort(['Component'], ['DEPENDS_ON']) YIELD node, position
RETURN node.name AS component
ORDER BY position DESC
```

```text
component
db-client
crypto
auth
api
web
billing
```
