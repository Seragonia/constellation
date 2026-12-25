# Memory, temp files and threads

## Memory limit

The limit is set when the database opens and does not change. The default is a quarter of the RAM.

=== "Shell"

    ```console
    constellation --memory 512m people.db
    ```

=== "Python"

    ```python title="limit.py"
    db = cn.open("people.db", memory_limit=512 << 20)
    ```

=== "Java"

    ```java title="limit.java"
    Database db = Database.open("people.db", new Database.Options().memoryLimit(512L << 20));
    ```

=== "C"

    ```c title="limit.c"
    cn_open_options options = {.struct_size = sizeof options, .memory_limit = 512u << 20};
    ```

The smallest supported limit is 32 MiB with one thread. When the limit is too low for the number of threads, the open fails with error 115 and prints the minimum.

## What the limit covers

| Program | Covered |
|---|---|
| The shell on Windows and Linux | The whole process. The operating system enforces it |
| The shell on macOS | The engine. Pass `--memory-scope engine`, because macOS cannot cap a process |
| Your program, through C, Python or Java | The engine: its cache, queries, stacks and results. The memory of your own code is not counted |

The limit is for the process, not for each database. All databases open in one process share it, and must be opened with the same limit and number of threads. Otherwise the open fails with error 103.

## When a query needs more

Sorts, joins, aggregates, loads and algorithms move data to temp files when their share of the memory is full. The query gets slower and still finishes.

A query fails with error 201 when a single step cannot fit, 202 when the temp files reach their limit, and 204 when the disk is full.

`--profile` shows the bytes that went through temp files, per operator. `.memory` in the shell and `memory_stats()` in Python show the state of the whole engine.

## Temp files

They are in the directory of the database, or in the temp directory of the system for a database in memory. `--temp-dir` or `temp_dir` chooses another place. A fast local disk helps large queries.

`--temp-limit` or `temp_max_bytes` caps their size. Without it, the free disk space is the cap.

## Threads

The default is one worker thread per physical core. `--threads` or `threads` takes 1 to 64. Fewer threads leave the machine free for other work, and lower the memory that is needed.

## Database in memory

`:memory:` keeps the data for as long as the database is open. The same limit applies: data that does not fit goes to temp files.
