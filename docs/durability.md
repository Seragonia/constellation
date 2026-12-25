---
graph: true
---

# Durability and backup

## What a commit guarantees

A commit returns after its log records are on disk. When the process or the machine stops, the next open replays the log: committed transactions are there, the others are not. No repair command is needed.

The guarantee needs a local disk that honors flush requests. Network drives are refused with error 104. An unknown file system is refused at creation with error 105, and `--allow-unverified-fs` accepts it at your own risk.

## Files

A database is one file. A new one takes about 10 MB, of which 8 MiB are the log. Temp files are beside it while it is open, unless you [choose another directory](memory.md#temp-files). They go away when it closes.

## Back up

Close the database, then copy the file.

```sh
cp people.db backup.db
constellation --read-only backup.db "MATCH (n) RETURN count(*) AS nodes"
```

```text
nodes
7
```

A copy made while a program has the file open for writing can be damaged. To take one without stopping the program, [export the graph](export.md#export-the-whole-graph) from it.

## Check a file

`check` in the Python, Java and C interfaces reads the whole file and returns one row per problem. No row means that the file is sound.

```python
import constellation as cn

with cn.open("people.db", memory_limit=256 << 20) as db, db.connect() as conn:
    with conn.check(cn.CHECK_FULL) as problems:
        print(problems.fetchall())
```

```text
[]
```

`CHECK_PAGES` verifies the checksum of each page. `CHECK_FULL` also verifies the graph itself.

In the shell, use `CALL algo.check(null, null, null, {level: 2})`.

## When a commit is uncertain

If the disk fails during a commit, the engine may not know whether the commit reached it. The call fails with error 305, `CN_COMMIT_UNKNOWN`, and carries a token. Reopen the database and call `commit_outcome(token)`: it says whether the transaction was committed.
