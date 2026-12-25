# Vector search

## Store vectors

A vector is a property. `vector(list, 'f32')` stores 32-bit numbers. Embeddings from a model usually come as 32-bit floats.

```cypher
CREATE (:Item {name: 'cat',   embedding: vector([0.9, 0.1, 0.0], 'f32')}),
       (:Item {name: 'tiger', embedding: vector([0.8, 0.3, 0.1], 'f32')}),
       (:Item {name: 'car',   embedding: vector([0.1, 0.9, 0.2], 'f32')}),
       (:Item {name: 'truck', embedding: vector([0.0, 0.8, 0.4], 'f32')})
```

## Exact search

`vector.search_exact(label, property, query, k, metric)` compares the query with every vector. It needs no index.

```cypher
CALL vector.search_exact('Item', 'embedding', [1.0, 0.2, 0.0], 2, 'cosine') YIELD node, distance
RETURN node.name AS name, round(distance, 3) AS distance
```

```text
name  | distance
cat   | 0.004
tiger | 0.02
```

The metrics are `'l2'`, `'cosine'`, `'ip'` (inner product) and `'l1'`. A smaller distance is closer.

## Approximate search

For many vectors, an index reads only a part of them.

```cypher
CREATE VECTOR INDEX items FOR (i:Item) ON i.embedding
OPTIONS {indexConfig: {`vector.dimensions`: 3, `vector.similarity_function`: 'l2', `vector.approximate`: true}}
```

```cypher
CALL vector.search_approx('items', [1.0, 0.2, 0.0], 2, {nprobe: 32}) YIELD node, distance
RETURN node.name AS name, round(distance, 3) AS distance
```

```text
name  | distance
cat   | 0.02
tiger | 0.06
```

`nprobe` is the number of lists of the index to read, 32 by default. More lists find more of the true neighbours and take longer.

| Setting | Values | Default |
|---|---|---|
| `vector.dimensions` | The length of the vectors | Required |
| `vector.similarity_function` | `cosine`, `l2` (or `euclidean`), `ip` | `cosine` |
| `vector.approximate` | `true`, `false` | `false` |

`l2` and `euclidean` are the same function, which `db.indexes()` shows as `l2`. An approximate index takes `l2` or `ip`. For cosine distance, scale your vectors to length 1 and use `l2`: the order is the same.

## Continue in the graph

```cypher
MATCH (cat:Item {name: 'cat'}), (tiger:Item {name: 'tiger'})
CREATE (cat)-[:SAME_FAMILY]->(tiger)
```

```cypher
CALL vector.search_exact('Item', 'embedding', [1.0, 0.0, 0.0], 1, 'cosine') YIELD node
MATCH (node)-[:SAME_FAMILY]->(relative)
RETURN node.name AS found, relative.name AS relative
```

```text
found | relative
cat   | tiger
```

The [AI assistant example](examples/ai-assistant.md) combines vectors, text and relationships.
