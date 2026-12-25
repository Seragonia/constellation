---
graph: true
---

# Restricting access

Use these settings when the statements come from someone you do not trust, such as a user of your application or a language model.

## Pass values as parameters

A bound value is never parsed as part of the query. See [Parameters](query/index.md#parameters).

## Read-only statements

```sh
constellation --read-only-statements people.db "CREATE (:Person)"
```

```text
statement: error 507: this connection runs read-only statements only
```

In a program, restrict one connection. The restriction cannot be lifted.

```python
import constellation as cn

with cn.open("people.db", memory_limit=256 << 20) as db, db.connect() as conn:
    conn.restrict(cn.CONN_READ_ONLY)
    print(conn.execute("MATCH (p:Person) RETURN count(*)").fetchone())
    try:
        conn.execute("MATCH (n) DETACH DELETE n")
    except cn.Error as error:
        print(error)
```

```text
(5,)
CN_ERR_NOT_ALLOWED: this connection runs read-only statements only
```

A restricted connection reads and writes no files, whatever the settings of the database.

## Templates

A template is a read-only statement stored in the database under a name. A connection restricted to templates can run nothing else.

```python
import constellation as cn

with cn.open("people.db", memory_limit=256 << 20) as db, db.connect() as conn:
    db.add_template("friends", "MATCH (:Person {name: $name})-[:KNOWS]->(f) RETURN f.name ORDER BY f.name")
    conn.restrict(cn.CONN_TEMPLATES_ONLY)
    with conn.template("friends") as stmt, stmt.execute({"name": "Ada"}) as result:
        print(result.fetchall())
```

```text
[('Alan',), ('Grace',)]
```

## Files

`COPY` and `LOAD CSV` name files. What they may touch is set when the database opens.

| Shell | Python, Java, C | Statements may use |
|---|---|---|
| Default | `FS_ALL` | Any file the process can use |
| `--allow-read DIR`, `--allow-write DIR` | `FS_GRANTED_ONLY`, then `grant` | The directories you name |
| `--no-file-access` | `FS_NONE`, the default | No file |

```sh
constellation --no-file-access people.db "LOAD CSV FROM 'secrets.csv' AS row RETURN row"
```

```text
statement: error 412: this database was opened without file access
```

The engine never opens a network connection. A URL in a statement is an error.

## Limit the cost

- The memory limit and the temp limit hold for every statement.
- Set `OPT_TIMEOUT_MS` on a statement to stop it after a time: `stmt.set_option(cn.OPT_TIMEOUT_MS, 5000)`.
- `conn.cancel()` stops the running statement from another thread.

## What is not provided

There are no user accounts, no access control inside a database and no encryption of the file. Protect the file with the permissions of the operating system.
