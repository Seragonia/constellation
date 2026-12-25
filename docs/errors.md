---
graph: true
---

# Errors

An error has a code, a message and, for a statement, a byte position. The shell prints them:

```sh
constellation people.db "MATCH (person:Person) RETURN persn.name"
```

```text
statement: error 402: variable not defined (at byte 29)
  near: persn
  did you mean: person
```

The C constants start with `CN_`, such as `CN_ERR_LOCKED`. The Python constants and the constants of `ConstellationException` do not have the prefix: `ERR_LOCKED`.

## Opening a database

| Code | Name | Meaning and remedy |
|---|---|---|
| 101 | `ERR_LOCKED` | Another process has the file open. Close it, or open the file read-only in both |
| 102 | `ERR_ALREADY_OPEN` | This process has the file open. Use that database, with one more connection |
| 103 | `ERR_RUNTIME_MISMATCH` | Another database of this process is open with another memory limit or number of threads. Use the same values |
| 104 | `ERR_NOT_LOCAL` | The path is on a network drive. Use a local disk |
| 105 | `ERR_FS_UNVERIFIED` | The file system is not known to keep its promises. Use another one, or accept it with `--allow-unverified-fs` |
| 106 | `ERR_SECTOR_SIZE` | The disk has sectors that are too large |
| 108, 109 | `ERR_FORMAT_VERSION`, `ERR_FORMAT_FEATURE` | A newer version wrote the file. Use that version |
| 110 to 113 | `ERR_CORRUPT_…` | The file is damaged, or is not a database. Restore a backup |
| 114 | `ERR_RECOVERY_REQUIRED` | The last writer stopped without closing. Open the file once for writing, then read-only |
| 115 | `ERR_LIMIT_TOO_SMALL` | The memory limit is too low. The message has the minimum. Use fewer threads or more memory |
| 116 | `ERR_OS_COMMIT` | The system refused the memory. Lower the limit |
| 118 | `ERR_IO` | The file does not exist, or the system refused to read or write it |
| 119 | `ERR_FILE_EXISTS` | `--create` or `create=True` was given for a file that exists |

## Resources

| Code | Name | Meaning and remedy |
|---|---|---|
| 201 | `ERR_MEMORY_LIMIT` | A step does not fit in the memory limit. Raise it |
| 202 | `ERR_TEMP_FULL` | The temp files reached their limit. Raise it |
| 204 | `ERR_DISK_FULL` | The disk is full |
| 205 | `ERR_BUSY` | A wait took longer than the busy timeout. Try again |
| 206 | `ERR_RESULT_CREDIT` | Too many batches of the result are held. Release them |

## Transactions

| Code | Name | Meaning and remedy |
|---|---|---|
| 301 | `ERR_CONFLICT` | Another transaction changed the same data. Roll back and [run the transaction again](transactions.md#conflicts) |
| 302 | `ERR_SERIALIZATION` | The transactions have no serial order. Run the transaction again |
| 303 | `ERR_TXN_ABORTED` | An earlier statement of the transaction failed. Roll back |
| 304 | `ERR_SNAPSHOT_EXPIRED` | The transaction was open longer than the age you set |
| 305 | `COMMIT_UNKNOWN` | The disk failed during a commit. [Ask for its outcome](durability.md#when-a-commit-is-uncertain) |
| 306 | `ERR_IO_HALTED` | Writes stopped after a disk failure. Reopen the database |

## Statements

| Code | Name | Meaning and remedy |
|---|---|---|
| 401 | `ERR_SYNTAX` | The text does not parse. The message has the position |
| 402 | `ERR_SEMANTIC` | An unknown variable, function, index or option. The message suggests close names |
| 403 | `ERR_TYPE` | A value has the wrong type, or cannot be stored as a property |
| 404 | `ERR_ARGUMENT` | A value is out of range: division by zero, overflow, a wrong option |
| 405 | `ERR_CONSTRAINT` | The change breaks a [constraint](indexes.md), or a deleted node still has relationships |
| 407 | `ERR_UNSUPPORTED` | The language has this feature and Constellation does not |
| 411 | `ERR_CANCELLED` | The statement was stopped, or ran past its timeout |
| 412 | `ERR_FILE_ACCESS_DENIED` | Statements may not use this file, or an output file exists. See [Files](access.md#files) |

## Programs

| Code | Name | Meaning and remedy |
|---|---|---|
| 501 | `ERR_HANDLE_CLOSED` | The object was closed |
| 502 | `ERR_MISUSE` | A call in the wrong order or with a wrong argument |
| 503 | `ERR_FORKED` | The process was forked with a database open. Open it in the child instead |
| 504 | `ERR_BUSY_CONNECTION` | Another call runs on this connection. Give each thread its own |
| 507 | `ERR_NOT_ALLOWED` | The connection is [restricted](access.md) |

## Import and export

| Code | Name | Meaning and remedy |
|---|---|---|
| 601 | `ERR_IMPORT_CORRUPT` | A row does not parse. The message has the file, the row and the reason. `on_error: 'skip'` leaves such rows out |
| 602 | `ERR_IMPORT_LIMIT` | More rows were refused than `reject_limit` allows |
| 603 | `ERR_EXPORT_LOSSY` | The format cannot hold a value exactly. Choose another format |
| 604 | `ERR_UNSUPPORTED_RDF12` | The file uses RDF 1.2 |

## Internal errors

901, `ERR_INTERNAL`, is a bug in Constellation. Please [open an issue](https://github.com/Seragonia/constellation/issues) with the statement and the message.
