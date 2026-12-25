---
graph: true
---

# Transactions

## Automatic transactions

Each statement is a transaction of its own. When it returns without an error, its changes are complete and on disk. When it fails, none of them are stored.

## Explicit transactions

Group statements with `begin` and `commit` in [Python](guides/python.md#transactions), [Java](guides/java.md#transactions) or C, or with `START TRANSACTION` and `COMMIT` in [GQL](query/gql.md#transactions).

```python
import constellation as cn

with cn.open("people.db", memory_limit=256 << 20) as db, db.connect() as writer, db.connect() as reader:
    count = "MATCH (p:Person) RETURN count(*)"
    writer.begin()
    writer.execute("CREATE (:Person {id: 6, name: 'Barbara'})").close()
    print("writer sees", writer.execute(count).fetchone()[0])
    print("reader sees", reader.execute(count).fetchone()[0])
    writer.commit()
    print("after the commit", reader.execute(count).fetchone()[0])
```

```text
writer sees 6
reader sees 5
after the commit 6
```

After a failed write, the transaction can only roll back. There are no savepoints.

## Isolation

| Level | Guarantee |
|---|---|
| Snapshot (default) | A transaction reads the data as it was when it began. Readers never block writers, and writers never block readers |
| Serializable | The result is as if the transactions had run one after the other |

Ask for serializable isolation with `begin(serializable=True)`. The open flag `CN_OPEN_REQUIRE_SERIALIZABLE` makes every transaction serializable.

Under snapshot isolation, two transactions can each read what the other changes, and both commit. A rule over several nodes, such as "one doctor must stay on call", needs serializable isolation.

## Conflicts

When two open transactions change the same node, the second one fails at once with error 301. A serializable transaction can also fail at its commit, with error 302. Roll back and run the whole transaction again.

```python
import constellation as cn

def add_year(conn, name):
    while True:
        conn.begin()
        try:
            conn.execute("MATCH (p:Person {name: $name}) SET p.age = p.age + 1", {"name": name}).close()
            conn.commit()
            return
        except cn.Error as error:
            if error.code != cn.COMMIT_UNKNOWN:
                conn.rollback()
            if not error.retryable:
                raise

with cn.open("people.db", memory_limit=256 << 20) as db, db.connect() as conn:
    add_year(conn, "Ada")
    print(conn.execute("MATCH (p:Person {name: 'Ada'}) RETURN p.age").fetchone())
```

```text
(37,)
```

## Several processes

- One process can open a file for writing. Until it closes the file, no other process can open it.
- Several processes can open it at the same time when all of them use `--read-only` or `read_only=True`.
- Inside one process, open the database once and give each thread a connection.

An open waits for the busy timeout, 30 seconds by default, then fails with error 101.
