---
graph: true
---

# Python

The package needs CPython 3.11 or later. [Installation](../installation.md#python-package) says how to build it.

## Open and query

```python
import constellation as cn

with cn.open("people.db", memory_limit=256 << 20) as db:
    with db.connect() as conn:
        with conn.execute("MATCH (p:Person) WHERE p.age > $age RETURN p.name AS name, p.age AS age", {"age": 40}) as result:
            print(result.columns)
            print(result.fetchall())
```

```text
['name', 'age']
[('Alan', 41), ('Grace', 45)]
```

`open` takes a path. `open()` with no path, or `":memory:"`, gives a database in memory. Every object closes at the end of its `with` block.

## Read results

| Method | Gives |
|---|---|
| `fetchone()` | One row, or `None` at the end |
| `fetchmany(size=1024)` | Up to `size` rows |
| `fetchall(max_rows=10_000)` | All rows. More than `max_rows` is an error, `None` removes the bound |
| `for batch in result` | Batches, for a result of any size |

A batch holds memory of the engine until you release it. Read it inside a `with` block.

```python
import constellation as cn

with cn.open("people.db", memory_limit=256 << 20) as db, db.connect() as conn:
    with conn.execute("MATCH (p:Person) RETURN p ORDER BY p.id LIMIT 2") as result:
        for batch in result:
            with batch:
                for (node,) in batch.fetch():
                    print(node.id, batch.labels(node), batch.properties(node))
```

```text
1 ['Person'] {'id': 1, 'name': 'Ada', 'age': 36}
2 ['Person'] {'id': 2, 'name': 'Alan', 'age': 41}
```

A node or a relationship comes back as its identity. `batch.labels` and `batch.properties` read its content.

## Pandas and Arrow

A result is an Arrow stream, so pyarrow, pandas and Polars can read it without a loop.

```python
import constellation as cn
import pyarrow as pa

with cn.open("people.db", memory_limit=256 << 20) as db, db.connect() as conn:
    with conn.execute("MATCH (p:Person) RETURN p.name AS name, p.age AS age ORDER BY age") as result:
        print(pa.table(result).to_pandas())
```

```text
       name  age
0     Linus   30
1       Ada   36
2  Margaret   38
3      Alan   41
4     Grace   45
```

`bind_arrow` sends a table the other way, into a `COPY`.

```python
import constellation as cn
import pyarrow as pa

people = pa.table({"id": [6, 7], "name": ["Barbara", "Edsger"], "age": [28, 52]})

with cn.open("people.db", memory_limit=256 << 20) as db, db.connect() as conn:
    with conn.prepare("COPY Person FROM $people {format: 'arrow_c', key: 'id'}") as stmt:
        stmt.bind_arrow("people", people)
        with stmt.execute() as result:
            print("rows read:", result.fetchone()[0])
```

```text
rows read: 2
```

## Transactions

Without `begin`, each statement commits on its own.

```python
import constellation as cn

with cn.open("people.db", memory_limit=256 << 20) as db, db.connect() as conn:
    conn.begin()
    try:
        conn.execute("MATCH (p:Person {id: 6}) SET p.age = 29").close()
        conn.execute("MATCH (p:Person {id: 7}) DETACH DELETE p").close()
        conn.commit()
    except cn.Error:
        conn.rollback()
        raise
    with conn.execute("MATCH (p:Person) WHERE p.id > 5 RETURN p.name, p.age") as result:
        print(result.fetchall())
```

```text
[('Barbara', 29)]
```

`begin(read_only=True)` refuses writes, `begin(serializable=True)` asks for serializable isolation. See [Transactions](../transactions.md).

## Other languages

```python
import constellation as cn

with cn.open("people.db", memory_limit=256 << 20) as db, db.connect() as conn:
    with conn.prepare("g.V().hasLabel('Person').count()", cn.GREMLIN) as stmt, stmt.execute() as result:
        print(result.fetchall())
```

```text
[(6,)]
```

The constants are `OPENCYPHER`, `GQL`, `GREMLIN`, `SPARQL` and `GRAPHQL`. Keep a prepared statement to run it again with other parameters: `stmt.execute({"age": 30})`.

## Errors

```python
import constellation as cn

with cn.open("people.db", memory_limit=256 << 20) as db, db.connect() as conn:
    try:
        conn.execute("MATCH (person:Person) RETURN persn.name")
    except cn.Error as error:
        print(error)
        print(error.code == cn.ERR_SEMANTIC, error.name, error.suggestions, error.position)
```

```text
CN_ERR_SEMANTIC: variable not defined
True persn ('person',) 29
```

`error.retryable` says that the same transaction may succeed when you run it again. The codes are listed in [Errors](../errors.md).

## Threads

A connection runs one call at a time. Give each thread its own connection. `conn.cancel()` from another thread, or `Ctrl+C`, stops the running call. The interpreter lock is released while the engine works.

## Options of open

| Option | Default | Effect |
|---|---|---|
| `memory_limit` | A quarter of the RAM | Bytes the engine may use. All databases open in a process share one limit |
| `threads` | Physical cores | Worker threads, 1 to 64 |
| `read_only`, `create`, `must_exist` | `False` | Open for reading, fail when the file exists, fail when it does not |
| `temp_dir` | The directory of the database | Where temp files go |
| `temp_max_bytes` | The free disk space | The most bytes of temp files |
| `file_access` | `FS_NONE` | The [files statements may use](../access.md#files): `FS_NONE`, `FS_GRANTED_ONLY` or `FS_ALL` |
| `busy_timeout_ms` | 30000 | How long a statement waits for another transaction |
| `max_file_bytes` | No limit | The largest size of the database file |
| `log_bytes` | 8 MiB | The size of the log, for a new file |
| `max_snapshot_age_ms`, `max_txn_age_ms` | Never | End a read or a transaction that stays open too long |
