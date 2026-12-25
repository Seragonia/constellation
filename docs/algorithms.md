---
graph: true
---

# Graph algorithms

Every algorithm is a procedure, `algo.NAME`, that returns rows. When the memory limit is too small for its state, it works through temp files.

## Run one

```cypher
CALL algo.pagerank(['Person'], ['KNOWS']) YIELD node, score
RETURN node.name AS name, round(score, 3) AS score
ORDER BY score DESC
```

```text
name     | score
Margaret | 0.311
Linus    | 0.269
Grace    | 0.219
Alan     | 0.118
Ada      | 0.083
```

## Arguments

All algorithms take the same arguments, all optional, in this order.

| Argument | Value | Default |
|---|---|---|
| `labels` | A list of node labels | All nodes |
| `types` | A list of relationship types | All relationships |
| `sources` | A list of nodes to start from | Depends on the algorithm |
| `options` | A map of the options of the algorithm | |
| `weight` | The name of a relationship property that holds a number | No weight |
| `seed` | An integer, for the algorithms with random choices | |
| `dir` | `'OUT'`, `'IN'` or `'BOTH'` | Depends on the algorithm |

Pass `null` to skip one. This finds everyone within two steps of Ada:

```cypher
MATCH (ada:Person {name: 'Ada'})
CALL algo.khop(['Person'], ['KNOWS'], [ada], {k: 2}) YIELD node, level
RETURN node.name AS name, level
ORDER BY level, name
```

```text
name  | level
Ada   | 0
Alan  | 1
Grace | 1
Linus | 2
```

And this gives the cheapest routes from Acme, with a weight:

```cypher
CREATE (a:Stop {name: 'A'})-[:ROAD {km: 4.0}]->(b:Stop {name: 'B'})-[:ROAD {km: 1.0}]->(c:Stop {name: 'C'}), (a)-[:ROAD {km: 9.0}]->(c)
```

```cypher
MATCH (a:Stop {name: 'A'})
CALL algo.sssp(['Stop'], ['ROAD'], [a], null, 'km') YIELD node, distance
RETURN node.name AS stop, distance
ORDER BY distance
```

```text
stop | distance
A    | 0.0
B    | 4.0
C    | 5.0
```

`sssp`, `apsp`, `closeness`, `harmonic`, `betweenness`, `pagerank` and `msf` use the weight, and `max_flow` and `min_cut` take it as the capacity. `louvain`, `leiden` and `random_walk` refuse one with error 404. The others give the same result with or without it.

## Paths and reachability

| Algorithm | Result | Columns | Options |
|---|---|---|---|
| `bfs` | Steps from the sources | `node`, `level` | `max_level` |
| `khop` | Nodes at most `k` steps away | `node`, `level` | `k` (1) |
| `sssp` | Shortest distance from the sources | `node`, `distance`, `predecessor` | |
| `apsp` | Shortest distance between all pairs | `source`, `target`, `distance` | |
| `random_walk` | Random walks | `walker`, `step`, `node` | `walk_length` (10), `walks_per_node` (1) |

## Importance

| Algorithm | Result | Columns | Options |
|---|---|---|---|
| `pagerank` | PageRank, personalized when sources are given | `node`, `score` | `damping` (0.85), `max_iterations` (20), `tolerance` (1e-7) |
| `betweenness` | How often a node is on shortest paths | `node`, `score` | |
| `closeness`, `harmonic` | How near a node is to the others | `node`, `score` | |

## Groups

| Algorithm | Result | Columns | Options |
|---|---|---|---|
| `wcc` | Connected components, ignoring direction | `node`, `component` | |
| `scc` | Strongly connected components | `node`, `component` | |
| `louvain`, `leiden` | Communities, on several levels | `node`, `community`, `level` | |
| `label_propagation` | Communities by majority label | `node`, `label` | `max_iterations` (10) |
| `kcore` | Coreness | `node`, `coreness` | |
| `triangle_count` | Triangles per node | `node`, `triangles` | |
| `local_clustering` | Clustering coefficient | `node`, `coefficient` | |
| `coloring` | Colors that differ between neighbors | `node`, `color` | |

## Similarity

`similarity` compares the neighbors of two nodes and returns `node1`, `node2` and `score`.

| Option | Values | Default |
|---|---|---|
| `metric` | `common_neighbours`, `jaccard`, `adamic_adar`, `resource_allocation`, `preferential_attachment` | `jaccard` |
| `k` | The most rows per node | 10 |

## Order and flow

| Algorithm | Result | Columns | Options |
|---|---|---|---|
| `topological_sort` | An order that follows the relationships | `node`, `position` | |
| `has_cycle` | Whether there is a cycle | `has_cycle` | |
| `msf` | Minimum spanning forest | `relationship`, `weight` | |
| `max_flow` | The largest flow from the one source | `value` | `target`, a list with one node id |
| `min_cut` | The relationships of a minimum cut | `relationship` | `target` |
| `matching_bipartite`, `matching_general` | A largest matching | `relationship` | |

## Run in the background

A long run can be a job. The job writes its result as a property of the nodes, or keeps it as a table.

```python
import time
import constellation as cn

with cn.open("people.db", memory_limit=256 << 20) as db, db.connect() as conn:
    submit = "CALL algo.submit('pagerank', {labels: ['Person'], types: ['KNOWS']}, {output: 'PROPERTY', property: 'rank'})"
    job = conn.execute(submit).fetchone()[0]
    state = "RUNNING"
    while state == "RUNNING":
        time.sleep(0.1)
        state = conn.execute("CALL algo.status($job)", {"job": job}).fetchone()[0]
    print(state)
    with conn.execute("MATCH (p:Person) RETURN p.name, round(p.rank, 3) ORDER BY p.rank DESC LIMIT 2") as result:
        print(result.fetchall())
```

```text
DONE
[('Margaret', 0.311), ('Linus', 0.269)]
```

| Procedure | Use |
|---|---|
| `algo.estimate(name, args)` | The memory, temp files and time a run would need |
| `algo.submit(name, args, options)` | Start a job, returns `job` |
| `algo.status(job)` | `state`, `units_done`, `rows` and other counters |
| `algo.output(job)` | The rows of a job with `output: 'TABLE'` |
| `algo.cancel(job)`, `algo.resume(job)`, `algo.drop(job)` | Stop, continue, forget |

Jobs run while the database is open, up to 4 at a time. With `resumable: true`, a job that was running when the database closed continues at the next open.
