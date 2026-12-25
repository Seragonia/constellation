# Import

`COPY … FROM` is the fast way to load files. It takes any number of node and relationship files in one statement, and commits once.

## Load nodes and relationships

```csv title="people.csv"
id,name,age
1,Ada,36
2,Alan,41
3,Grace,45
```

```csv title="knows.csv"
src,dst,since
1,2,2015
1,3,2019
```

```cypher
COPY Person FROM 'people.csv' {header: true, key: 'id'},
     KNOWS FROM 'knows.csv' {header: true, from: 'src', from_label: 'Person', to: 'dst', to_label: 'Person'}
```

```text
rows_read | nodes_loaded | rels_loaded | quads_loaded | rows_rejected | duplicates_dropped | nodes_created
5         | 3            | 2           | 0            | 0             | 0                  | 0
```

`Person` is the label of the nodes and `KNOWS` the type of the relationships. An item with `from` and `to` loads relationships. `key` names the column that identifies a node, and the relationship file refers to it. Every column becomes a property, except the two ends of a relationship.

Without `types`, the type of a column comes from its first 1,024 rows.

## Add to an existing graph

A relationship file can point at nodes that are already stored once their label has a uniqueness constraint or a node key.

```cypher
CREATE CONSTRAINT person_id FOR (p:Person) REQUIRE p.id IS UNIQUE
```

```csv title="more.csv"
src,dst
2,3
```

```cypher
COPY KNOWS FROM 'more.csv' {header: true, from: 'src', from_label: 'Person', to: 'dst', to_label: 'Person'}
```

```text
rows_read | nodes_loaded | rels_loaded | quads_loaded | rows_rejected | duplicates_dropped | nodes_created
1         | 0            | 1           | 0            | 0             | 0                  | 0
```

## Formats

The default is CSV. For any other format, name it with `format`.

| Files | `format` |
|---|---|
| Text | `csv`, `tsv`, `edges` (two columns with a tab between them and `#` comments) |
| JSON | `jsonl` (one object per line), `json` (an array of objects) |
| Columnar | `parquet`, `arrow_file`, `arrow_stream` |
| Graph | `graphml` |
| [RDF](rdf.md) | `ntriples`, `nquads`, `turtle`, `trig`, `rdfxml`, `jsonld` |
| From a program | `arrow_c`, for a table bound with [`bind_arrow`](guides/python.md#pandas-and-arrow) |

```json title="companies.jsonl"
{"id": 1, "name": "Acme", "cities": ["London", "Leeds"]}
{"id": 2, "name": "Globex", "cities": ["Paris"]}
```

```cypher
COPY Company FROM 'companies.jsonl' {format: 'jsonl', key: 'id'}
```

```text
rows_read | nodes_loaded | rels_loaded | quads_loaded | rows_rejected | duplicates_dropped | nodes_created
2         | 2            | 0           | 0            | 0             | 0                  | 0
```

Parquet files compressed with Brotli or LZO, and encrypted ones, are refused.

## Options of a file

| Key | Effect |
|---|---|
| `key` | The column that identifies a node |
| `from`, `to` | The columns with the ends of a relationship |
| `from_label`, `to_label` | The labels of the nodes at the ends |
| `header` | `true` when the first line holds the names. Without it, columns are `column1`, `column2` and so on |
| `columns` | A list of names, for a file without a header |
| `types` | Types by column, such as `{age: 'INTEGER'}`: `BOOLEAN`, `INTEGER`, `FLOAT`, `STRING`, `DATE`, `LOCAL TIME`, `ZONED TIME`, `LOCAL DATETIME`, `ZONED DATETIME`, `DURATION` |
| `all_text` | `true` to keep every column as a string |
| `properties` | New names by column, such as `{name: 'full_name'}` |
| `skip` | A list of columns to leave out |
| `label_column`, `type_column` | A column that holds the labels, separated by `;`, or the type |
| `delimiter`, `quote`, `escape`, `comment`, `null_text` | The dialect of a CSV file |
| `encoding` | `utf8` (default), `utf-16le`, `utf-16be`, `latin1` or `windows-1252` |
| `outer_codec` | `gzip` or `zstd` for a compressed file |

One item can read several files: `COPY Person FROM ['a.csv', 'b.csv'] {…}`.

## Options of a load

They follow the files, as `OPTIONS {name: value}`.

| Option | Values | Effect |
|---|---|---|
| `duplicates` | `'error'` (default), `'first'`, `'last'` | For a key met twice: fail, keep the first, or replace it with the last |
| `missing` | `'error'` (default), `'reject'`, `'create'` | For a relationship whose node does not exist |
| `on_error` | `'stop'` (default), `'skip'` | For a row that cannot be read |
| `reject` | A path | Where refused rows go, with the reason |
| `reject_limit` | A number | The most rows it may refuse. One more fails the load |
| `batch_rows` | A number | Commit after this many rows, in place of once at the end |

```csv title="bad.csv"
id,name,age
4,Linus,30
5,Margaret,unknown
```

```sh
constellation people.db "
COPY Person FROM 'bad.csv' {header: true, key: 'id', types: {age: 'INTEGER'}}
OPTIONS {on_error: 'skip', reject: 'rejected.csv'}"
cat rejected.csv
```

```text
rows_read | nodes_loaded | rels_loaded | quads_loaded | rows_rejected | duplicates_dropped | nodes_created
2         | 1            | 0           | 0            | 1             | 0                  | 0
0,2,23,"not an integer","5,Margaret,unknown
"
```

A rejected row has the number of its file, the row, the byte offset, the reason and the text of the row.

## Load with a query

`LOAD CSV` gives each line to a query. It is slower than `COPY`, and it can compute anything.

```cypher
LOAD CSV WITH HEADERS FROM 'people.csv' AS row
MERGE (p:Person {id: toInteger(row.id)})
SET p.initial = left(row.name, 1)
RETURN count(*) AS rows
```

```text
rows
3
```

Every value of `row` is a string.

## Speed

- Load into an empty graph, with all files in one `COPY`. This path is the fastest.
- Create indexes after the load. Create the constraint first only when later loads need it.
- Give the load more memory with `--memory`. It sorts on disk when it has too little.
