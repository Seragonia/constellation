# Full-text search

## Create an index

```cypher
CREATE (:Article {id: 1, title: 'Graph databases', body: 'A graph database stores nodes and relationships.'}),
       (:Article {id: 2, title: 'Relational databases', body: 'Tables hold rows. A join connects two tables.'}),
       (:Article {id: 3, title: 'Shortest paths', body: 'Dijkstra finds the shortest path in a weighted graph.'})
```

```cypher
CREATE FULLTEXT INDEX articles FOR (a:Article) ON EACH [a.title, a.body]
OPTIONS {indexConfig: {`fulltext.analyzer`: 'porter'}}
```

The index follows every later change to the data.

| Setting | Values | Default |
|---|---|---|
| `fulltext.analyzer` | `unicode61` splits words, `porter` also reduces English words to their stem, `trigram` indexes every three characters | `unicode61` |
| `fulltext.remove_diacritics` | `0` keeps accents, `1` and `2` remove them. `2` covers more characters | `1` |
| `fulltext.case_sensitive` | `true`, `false`, for `trigram` only | `false` |
| `fulltext.tokenchars`, `fulltext.separators` | Characters to count as part of a word, or as a separator | |

## Search

`fts.search(index, text, k)` returns the `k` best nodes for a few words. A higher score is a better match.

```cypher
CALL fts.search('articles', 'graphs', 10) YIELD node, score
RETURN node.id AS id, node.title AS title, round(score, 2) AS score
```

```text
id | title           | score
1  | Graph databases | 1.51
3  | Shortest paths  | 0.52
```

The rows are normal rows, so the query can go on from the nodes it found. A `WHERE` after `YIELD` filters the `k` rows, so it can leave fewer.

## Search with operators

`fts.query` takes a query expression.

```cypher
CALL fts.query('articles', '"shortest path" OR tab*', 10) YIELD node
RETURN node.title AS title ORDER BY title
```

```text
title
Relational databases
Shortest paths
```

| Expression | Finds |
|---|---|
| `graph AND path` | Both words |
| `graph OR table` | One of them |
| `graph NOT path` | The first without the second |
| `"shortest path"` | The words side by side |
| `tab*` | Words that start with `tab` |
| `NEAR(graph path, 5)` | The words at most 5 words apart |

`fts.count(index, expression)` gives the number of matches as `count`.

## Ranking

The score is BM25 with `k1 = 1.2` and `b = 0.75`.
