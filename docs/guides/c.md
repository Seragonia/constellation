# C

The C API is one header, [`constellation.h`](https://github.com/Seragonia/constellation/blob/main/include/constellation.h). The build makes static libraries to link into your program.

## Open and query

```c title="hello.c"
#include <constellation.h>
#include <stdio.h>
#include <string.h>

static cn_error err;

static int run(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    if (cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &err) != CN_OK ||
        cn_execute(stmt, &result, &err) != CN_OK)
        return fprintf(stderr, "%s\n", cn_error_message(&err)), 1;
    cn_status status;
    while ((status = cn_result_next(result, &batch, &err)) == CN_OK) {
        uint32_t rows;
        cn_batch_rows(batch, &rows);
        for (uint32_t row = 0; row < rows; row++) {
            cn_value v;
            cn_batch_value(batch, 0, row, &v);
            if (v.type == CN_TYPE_STRING)
                printf("%.*s\n", (int)v.u.bytes.len, (const char *)v.u.bytes.ptr);
        }
        cn_batch_release(batch);
    }
    cn_result_close(result);
    cn_stmt_close(stmt);
    return status == CN_EOF ? 0 : (fprintf(stderr, "%s\n", cn_error_message(&err)), 1);
}

int main(void)
{
    cn_open_options options = {.struct_size = sizeof options, .memory_limit = 64u << 20};
    cn_db db;
    cn_conn conn;
    if (cn_open(":memory:", 8, &options, &db, &err) != CN_OK || cn_connect(db, &conn, &err) != CN_OK)
        return fprintf(stderr, "%s\n", cn_error_message(&err)), 1;
    int failed = run(conn, "CREATE (:Person {name: 'Ada'})-[:KNOWS]->(:Person {name: 'Alan'})") ||
                 run(conn, "MATCH (a:Person)-[:KNOWS]->(b:Person) RETURN b.name");
    cn_disconnect(conn);
    cn_close(db);
    return failed;
}
```

The program prints `Alan`.

## Compile and link

=== "Windows"

    In a Visual Studio x64 developer prompt, from the root of the repository:

    ```powershell
    $libs = Get-ChildItem out\release\src -Recurse -Filter *.lib | Where-Object Name -notin os_sim.lib, cli.lib
    clang hello.c -Iinclude -fuse-ld=lld -o hello.exe $libs.FullName -lntdll -lbcrypt -lsynchronization -ladvapi32
    ```

=== "Linux"

    From the root of the repository:

    ```bash
    libs=$(find out/release/src -name 'lib*.a' ! -name libos_sim.a ! -name libcli.a)
    clang hello.c -Iinclude -o hello -Wl,--start-group $libs -Wl,--end-group -lm -lpthread
    ```

There is no install step and no shared library.

## Rules of the API

- A function returns `CN_OK` or an [error code](../errors.md). `cn_result_next` returns `CN_EOF` after the last batch.
- `cn_error` belongs to the caller. `cn_error_message` gives its text.
- Set `struct_size` in every structure you pass. A zero in the other fields means the default.
- Text is UTF-8 with a length. It does not need a final zero.
- Values read from a batch are valid until `cn_batch_release`.
- A connection runs one call at a time. `cn_cancel` may come from any thread.

## Main functions

| Function | Use |
|---|---|
| `cn_open`, `cn_close` | Open and close a database |
| `cn_connect`, `cn_disconnect` | Connections |
| `cn_prepare`, `cn_execute`, `cn_stmt_close` | Statements |
| `cn_bind_value`, `cn_bind_text`, `cn_bind_value_begin` | Parameters |
| `cn_result_next`, `cn_batch_rows`, `cn_batch_value` | Results |
| `cn_batch_column_int64`, `cn_batch_column_double` | A whole column as an array |
| `cn_lob_open`, `cn_lob_read` | Large values, in pieces |
| `cn_begin`, `cn_commit`, `cn_rollback` | [Transactions](../transactions.md) |
| `cn_bind_source`, `cn_bind_sink` | Import from and export to your own callbacks |
| `cn_memory_stats`, `cn_progress` | What the engine is doing |
| `cn_register_function`, `cn_register_aggregate`, `cn_register_table_function` | Your own functions |

The [C API page](../architecture/20-c-api.md) of the internals describes every function.

## Options of cn_open

| Field | Default | Effect |
|---|---|---|
| `flags` | 0 | `CN_OPEN_READ_ONLY`, `CN_OPEN_CREATE`, `CN_OPEN_MUST_EXIST`, `CN_OPEN_REQUIRE_SERIALIZABLE` and others |
| `memory_limit` | A quarter of the RAM | Bytes the engine may use |
| `threads` | Physical cores | Worker threads, 1 to 64 |
| `temp_dir`, `temp_max_bytes` | The directory of the database, the free disk space | Temp files |
| `file_access` | `CN_FS_NONE` | The [files statements may use](../access.md#files) |
| `busy_timeout_ms` | 30000 | How long a statement waits for another transaction |
| `max_file_bytes` | No limit | The largest size of the database file |
| `log_bytes` | 8 MiB | The size of the log, for a new file |
