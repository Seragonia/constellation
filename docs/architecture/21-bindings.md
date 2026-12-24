# Bindings

## Responsibilities

- Expose the C API to Java and Python with the idioms of the host language and no extra engine semantics.
- Keep the engine's memory rules visible: what the limit covers, what the host holds.
- Never let host code run on an engine thread, and never let an engine wait hold a host lock.

Value mapping and large-value streaming are covered in 11-values-api.md.

## Java

- Mechanism: JNI. There is one C file, `bindings/java/cn_jni.c`, which contains only argument conversion, calls into `constellation.h` and error translation. The Foreign Function and Memory API is not used, because it is a preview in Java 19.
- The minimum is Java 11 bytecode, built with `--release 11` (D-JAVAMIN). Tested versions include 11, 17 and 19. `Cleaner` (Java 9+) is only used as a safety net for leaks.
- Classes: `Database`, `Connection`, `Statement`, `Result`, `Batch`, `Lob`, `ValueReader`, `ValueWriter`, `CommitToken`, `CnDuration`, `CnVector`, `Node`, `Relationship`, `RdfTerm`, `ValueTooLargeException`, and `ConstellationException` (with code, detail, phase, position, retryable, and language code), all `AutoCloseable` where they own a handle. They are ordinary classes: records, sealed types and other features newer than the minimum version are not used.
- Every native method first checks for a pending exception. For the duration of the call it holds a `reachabilityFence` on its owner and a native reference on the handle, so a cleaner cannot close a handle in use. It never runs inside a JNI critical region, and it returns errors as exceptions created after the native call returns.
- Engine workers are never attached to the JVM. Class and method ids are cached at `JNI_OnLoad` and released at `JNI_OnUnload`. The binding's own exception class is held by a weak global reference: a strong one would keep its class loader, and so the library, loaded forever.
- Blocking calls (`execute`, `next`, `commit`) park in the engine with no Java monitor held. `Statement.cancel()` maps to `cn_cancel`. The binding sets `cn_conn_set_interrupt` with a 100 ms period and a poll that reads `Thread.isInterrupted()` through JNI, so `Thread.interrupt()` cancels a parked call, which throws `ConstellationException` with `CN_ERR_CANCELLED` and an `InterruptedException` as its cause, with the interrupt flag left set; no method declares the checked `InterruptedException`; a commit already in the queue is not interrupted: the binding returns its real outcome as if no interrupt came (the `csn` on success, `ConstellationException` with the `CommitToken` on `CN_COMMIT_UNKNOWN`) and leaves the thread's interrupt flag set for the caller's next blocking call. An interrupt never replaces a commit's outcome.
- Results: one batch at a time. Column getters copy into Java primitives, arrays or strings. No direct buffer that outlives its batch is exposed.
- Parameters: a collection or an array of supported values binds as a list, including inside another list or map. A `byte[]` binds as bytes. Use `CnVector` for a vector.
- Packaging: one jar with a native library per supported OS and architecture. Loading order: `constellation.library.path` if set; else extract the matching library to one directory per library version and checksum under the user's private cache (owner-only permissions), reused across class loaders and processes (a process that finds the file already loaded by another keeps that copy), verify its SHA-256 against the value compiled into the jar, load that exact file. A second class loader that loads another file gets the engine's refusal of a second copy at its first open (`CN_ERR_RUNTIME_MISMATCH`, 01-memory.md), never a second limit. The ABI version is checked after loading.
- Memory statement in the documentation: the limit covers the engine's arena, stacks and image and the batches Java has not closed; it does not cover the JVM heap, direct memory, or Java copies of values. The binding always opens with `CN_LIMIT_ENGINE`.

## Python

- Mechanism: one C extension built against the limited API (`abi3`), minimum Python 3.11 (the first version whose stable ABI has the buffer protocol). File `bindings/python/_constellation.c`. No `ctypes`, no `cffi`, no `pybind11`.
- The extension needs the GIL and refuses to import when it is disabled in a free-threaded interpreter. It also refuses to import in a sub-interpreter (`PyInterpreterState_GetID` is not 0).
- Importing the module opens nothing and starts no thread.
- A name outside a statement's parameters in an execution dictionary raises `CN_ERR_ARGUMENT`. The Python exception identifies the parameter in its message and `name`.
- An array parameter exposing `__array_interface__` and `tolist()` binds as the Python value returned by `tolist()`, preserving nested dimensions.
- Objects: `Database`, `Connection`, `Statement`, `Result`, `Batch`, `Lob`, `LobFile`, `ValueReader`, `ValueWriter`, `ValueTooLargeError`, `Error` (one exception type with `code`, `detail`, `phase`, `position`, `retryable`). Context managers close. Each child holds a Python reference to its parent in addition to the native reference.
- The GIL is released around every call that can block, do I/O or run long. Before releasing it, the binding pins the Python objects backing its inputs. Inputs are immutable `str` and `bytes` objects that the call's arguments keep alive, so they are passed without a copy.
- `KeyboardInterrupt`: the binding sets `cn_conn_set_interrupt` with a 100 ms period and a poll that takes the GIL, calls `PyErr_CheckSignals` and reports a pending exception; the engine cancels the call, and the binding raises after it returns. A commit already in the queue returns its real outcome first, which the binding attaches to the raised exception.
- `__del__` and type deallocation release handles without waiting on long work (they request close and drop the reference). No static Python object has a destructor that runs after interpreter shutdown.
- Fork: a child of a process with no database open, which may have imported the package, opens its own databases, as `multiprocessing` with the fork method needs; with one open in the parent, `open` in the child raises `CN_ERR_FORKED`. `os.register_at_fork(after_in_child=…)` counts the forks, and an object made before the last one is refused with `CN_ERR_FORKED`; the engine's own pid check is the backstop, also for an Arrow stream the child drops.
- Arrow: `Result.__arrow_c_stream__`; the capsule destructor is C. `result.arrow_large_values` is `ARROW_HOST` unless set otherwise: every array is copied into host memory, so `pa.table(result)` keeps a result of any size, and values above one slab are exported whole, in buffers from the C `malloc` (`PyMem_RawMalloc` is outside the limited API), which the array's release frees; that memory is the host's, outside the engine's limit.
- Arrow import: `stmt.bind_arrow(name, data)` takes any object with `__arrow_c_stream__` (a pyarrow table, record batch reader or batch) and binds its stream with `cn_bind_arrow_source`, for `COPY … FROM $name {format: 'arrow_c', …}`. The stream is read on the calling thread inside `execute` and the result's calls, with the GIL released; a producer written in Python takes it back through pyarrow, and its exception is the COPY's `CN_ERR_IO` with its message.
- Results: `fetchone`, `fetchmany` and `fetchall` read whole batches and keep the rows past `size` for the next fetch. While such rows are left, `next_batch`, iteration and `__arrow_c_stream__` raise `Error` with `CN_ERR_MISUSE` and move nothing, since a batch cannot start inside the one those rows came from. Column names of any length are read in pieces.
- Packaging: `abi3` wheels per supported OS and architecture, bundling the engine library; the ABI version is checked at import.
- On Windows both native modules link the static C runtime: the extension imports only system DLLs, `api-ms-win-*` and `python3`, the JNI library only system DLLs and `api-ms-win-*` (`test_extension_needs_no_extra_dll`).
- Memory statement: the limit does not cover Python objects, pandas or Arrow memory once released to the consumer. The binding always opens with `CN_LIMIT_ENGINE`.

## Shared rules

1. A binding adds no caching of results, plans or values beyond what the C API does. Functions, aggregates and procedures written in Java or Python cannot be registered (20-c-api.md). Stream providers written in them work, because they run on the calling thread.
2. Exceptions never unwind through C frames. Every native entry returns a status, and the binding raises on its own side.
3. A binding never calls the engine while holding a lock that host code can also take. It never holds the GIL or a monitor while parked, nor around any handle release, because the release that drops the last reference closes the database on that thread (20-c-api.md).
4. Close order is free: closing a parent first, twice, or from another thread is safe (handle rules of 20-c-api.md).
5. Restriction, templates, diagnostics, grammar export and events map one to one: Java `Connection.restrict`, `Database.addTemplate`, `Connection.template`, `ConstellationException.kind()`, `.name()`, `.suggestions()`, `Connection.grammar`, `Database.readEvents`, and Python `conn.restrict`, `db.add_template`, `conn.template`, `Error.kind`, `.name`, `.suggestions`, `conn.grammar`, `db.read_events`. Element access maps to Java `Batch.labels` and `Batch.properties` and Python `batch.labels` and `batch.properties` over `cn_element_open`. Imports and exports bind host streams (`Statement.bindSource(name, InputStream)`, `stmt.bind_source(name, fileobj)`, and the sink forms). The scenario file covers them.
6. `cn_stmt_set_u64` and `cn_stmt_set_text` are one method, by the type of the value: Java `Statement.setOption(int, long)` and `setOption(int, String)`, Python `stmt.set_option(option, value)` with an `int` or a `str`. `Statement.GRAPHQL_OPERATION` and `OPT_GRAPHQL_OPERATION` name the operation of a GraphQL document to run.
7. The same scenario file drives the C, Java and Python runners (`x_api_scenarios`). A binding has extra tests only for what is specific to its language.

## Interface

One description file, `bindings/api.toml`, lists the public classes and methods of the Java and Python bindings and the engine calls that block. `bindings/check_api.py` (test `bindings_api_surface`) fails when a binding drifts from it, when the error codes of either binding drift from `constellation.h`, when the Python extension makes a blocking call with the GIL held, or when a Java native method has no JNI function.

## Data structures

Each binding object holds one 64-bit handle value, one parent reference and a closed flag. A stale Java or Python object therefore cannot reach another object's memory, because the engine rejects its handle value. JNI and extension code allocate nothing from the engine arena except through C API calls.

## Invariants

1. No engine thread ever executes Java or Python code.
2. A handle is released exactly once, whatever the order of closes, finalizers and interpreter shutdown.
3. A value read through a binding equals the value read through C.
4. A parked host thread holds no host lock.

## Memory and spill

The engine memory used on behalf of a binding is batches and Arrow arrays, under the credit rules of 11-values-api.md. Host-side copies belong to the host.

## Failure modes

| Failure | Result |
|---|---|
| Library not found or checksum mismatch | Load fails with a clear exception; nothing is executed from the unverified file |
| ABI mismatch | Load fails naming both versions |
| Use after close | Exception with `CN_ERR_HANDLE_CLOSED` |
| Interrupt during a call | Statement cancelled; Python raises `KeyboardInterrupt`; Java throws `ConstellationException` with `CN_ERR_CANCELLED` and an `InterruptedException` cause |
| Fork in Python | Handles in the child raise; the parent is unaffected |

## Tests

- `x_api_scenarios`, `x_api_ownership`, `x_api_cycles`, `x_api_roundtrip` through each runner.
- `u_java_engine`, `u_py_engine`: each binding over the engine itself, skipped in the test stub's run: every bindable parameter type returned unchanged, a map's keys in any order, strings of 70,000 bytes as a cell, a list item and a map value and through a stream, nodes, relationships and a path from `MATCH`, an empty commit, a rollback, a write seen by another connection only after its commit, a reopen, a syntax error, a runtime error and an unbound parameter with their messages, each of two GraphQL operations picked by name, and `cancel` from another thread; in Python also `COPY (query) TO` a bound sink, its bytes loaded again through a bound source, and a node column refused with `CN_ERR_EXPORT_LOSSY`.
- `u_java_list_batches`: a list of 3,000 integers with nulls, decimals, strings of up to 8,700 bytes and nested lists and maps between them, and an array of 5,000 longs, come back equal and in order.
- `u_java_offset_outside_zone`: a datetime record in `Europe/Paris` with the zone's offset decodes, and with another offset, or at a local time the zone skips, it is `ERR_TYPE_UNREPRESENTABLE`.
- `u_java_value_above_array` (stub): a value of 3 GiB read with no limit is refused with `ValueTooLargeException`.
- `u_java_close_during_read`, `u_py_close_during_read`: a reader, then a database, closed by another thread while a value is read: the value comes back whole, and the next read fails with `CN_ERR_HANDLE_CLOSED`.
- `u_java_stream_rebound`, `u_py_stream_rebound`: a source bound again is no longer kept, except by an open result that runs on it.
- Java only: `u_java_exceptions`, `u_java_cleaner` (forgotten close is reclaimed, and a cleaner never closes a handle during a call), `u_java_unload` (class loader unload and reload), `u_java_min_version` (the suite on 11, 17 and 19), `u_java_other_native` (loaded beside another native library), `u_java_interrupt_commit` (`Thread.interrupt()` after the commit is queued, once with a commit that succeeds and once with an injected `CN_COMMIT_UNKNOWN`: the call returns the `csn`, or throws `ConstellationException` with the token, and `Thread.interrupted()` is then true; an interrupt during a parked `execute` throws with `CN_ERR_CANCELLED` and an `InterruptedException` cause).
- `u_py_arrow_copy`: pyarrow tables of every type in the import table of 11-values-api.md through `bind_arrow`, 50,000 rows in arrays of 777, a row error stopping or skipped, refused schemas, a stream read once, a reader that raises midway, a key the graph already holds, and a 400-digit decimal exported and read back.
- Python only: `u_py_gil` (another Python thread runs while a query runs), `u_py_spawn`, `u_py_fork` (the forked child of a parent with no database opens its own; that of a parent with one is refused its objects, drops them and an Arrow stream, and the parent goes on), `u_py_signals`, `u_py_exit` (no crash at interpreter shutdown with open handles), `u_py_capsule`, `u_py_subinterp` (import in a sub-interpreter refused by its id), `u_py_import_idle` (import starts no thread and opens no file).
- Whole-process memory reports for both: engine-owned bytes stay under the limit while the host holds batches on purpose; the host heap is reported separately and not claimed as limited.
- Native code under ASan where the runtime allows (Python on Linux; Java with `-Xcheck:jni` everywhere).
- Each Java and Python suite runs over the engine, as packaged, and again over the test stub (`tests/bindings/stub`), whose markers reach a lost commit outcome and a slow commit; the stub is linked only into the separately named test libraries `constellation_jni_stub` and `_constellation_stub`, built in `test-stub` directories that no jar or wheel takes.
- `u_py_release_engine`: the build's Python package creates a file database and writes a node; a Java program on the build's jar reads it and writes another; the CLI reads both from a third process.
- `u_py_fetch_then_batch`: `fetchmany(1)` then `next_batch`, iteration or the Arrow stream raise `CN_ERR_MISUSE`; the left rows still fetch in order, and at the batch's end the next batch starts at the next row.
- `u_py_long_column_name`: aliases of 1,024, 1,025 and 80,000 bytes, one with a two-byte character across 1,024, come back whole in `columns`, and `fetchall` gives `[(7,)]`.
- The Java and Python test ids run under the trace words `java` and `py`, found as `CN_TEST(...)` markers in `*.java` and `*.py` comments.

## Lessons applied

37 (first-class bindings: refcounted handles, per-call errors, use-after-close tests), and the import and shutdown cases of duckdb-python.

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X26 (B1) | Zero leaks, crashes and wrong owners in 100,000 cycles per runtime | — |
| X26 Python headers | Without Python 3.11 and its build headers, the Python binding is not built | Python 3.11 |
| X26 Java minimum | The lowest version that passes the suite (D-JAVAMIN) | 11 |
