---
graph: true
---

# Export

A statement never replaces a file: the target must not exist.

## Export the result of a query

```sh
constellation people.db "COPY (MATCH (p:Person) RETURN p.id AS id, p.name AS name ORDER BY id) TO 'people.csv'"
cat people.csv
```

```text
rows_written
5
"id","name"
1,"Ada"
2,"Alan"
3,"Grace"
4,"Linus"
5,"Margaret"
```

`format` picks another format.

```cypher
COPY (MATCH (p:Person) RETURN p.id AS id, p.name AS name) TO 'people.parquet' {format: 'parquet', outer_codec: 'snappy'}
```

```text
rows_written
5
```

| Format | `outer_codec` |
|---|---|
| `csv` (default), `tsv`, `jsonl`, `json` | `gzip` |
| `parquet` | `gzip`, `snappy` |

## Export the whole graph

CSV writes two files, one for nodes and one for relationships, with the headers of Neo4j's import tool.

```sh
constellation people.db "COPY GRAPH TO 'nodes.csv' {relationships: 'relationships.csv'}"
head -n 3 nodes.csv relationships.csv
```

```text
rows_written
16
==> nodes.csv <==
":ID",":LABEL","age","city","id","name"
1,"Person",36,,1,"Ada"
2,"Person",41,,2,"Alan"

==> relationships.csv <==
":START_ID",":END_ID",":TYPE","role","since"
1,2,"KNOWS",,2015
1,3,"KNOWS",,2019
```

`COPY GRAPH TO 'graph.graphml' {format: 'graphml'}` writes one GraphML file.

These formats have no lists: a graph with a list as a property is refused with error 603. Export it with queries to `jsonl` or `json`.

## Load the CSV pair again

```sh
constellation copy.db "
COPY Node FROM 'nodes.csv' {header: true, key: ':ID', label_column: ':LABEL'},
     _ FROM 'relationships.csv' {header: true, from: ':START_ID', from_label: 'Node', to: ':END_ID', to_label: 'Node', type_column: ':TYPE'}"
constellation copy.db "MATCH (n:Node) REMOVE n:Node, n.\`:ID\`"
constellation copy.db "MATCH (p:Person)-[k:KNOWS]->(f) RETURN p.name AS name, k.since AS since, f.name AS friend ORDER BY since LIMIT 2"
```

```text
rows_read | nodes_loaded | rels_loaded | quads_loaded | rows_rejected | duplicates_dropped | nodes_created
16        | 7            | 9           | 0            | 0             | 0                  | 0
name | since | friend
Alan | 2012  | Grace
Ada  | 2015  | Alan
```

The label `Node` and the property `:ID` only serve the load. The second statement removes them.

## Export from a program

A result is also an Arrow stream in [Python](guides/python.md#pandas-and-arrow), which needs no file.

RDF data has [formats of its own](rdf.md#export).
