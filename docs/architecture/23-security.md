# Security and threat model

## Responsibilities

- State who is trusted, what is untrusted, and which properties hold against which attacker.
- Define the file-access boundary the host controls.
- List the controls each subsystem must implement and the tests that hold them in place.

## Trust

| Party | Trust |
|---|---|
| The host application's native code, including code passed to `cn_register_function` and callers of `constellation_arrow.h` | Trusted: it shares the address space |
| The local user running the CLI | Trusted for their own files |
| Statement text in any language, and parameter values | Untrusted |
| Database files, including ones made by other builds or by an attacker | Untrusted |
| Import files and streams, and everything named inside them (URLs, entity references, contexts) | Untrusted |
| Temp files | Trusted only for integrity within one run: the directory is private and files carry checksums. A local attacker with the same user id is out of scope |
| Other processes of other users | Kept out by file permissions and the database lock |
| Network | Not used at all |

## Properties

1. Memory safety: no input (statement, parameter, database file, import) causes an out-of-bounds read or write, a use after free, an uninitialized read, a stack overflow or an unchecked integer overflow. Malformed input gives an error.
2. Resource bounds: no input makes the engine exceed its memory limit, its temp limit or its file size limit. CPU and time are bounded only by cancellation and the host's timeouts, since a statement can legitimately run for a long time.
3. Confinement: a statement cannot read or write any file other than the database and the engine's own temp files unless the host granted that path. It cannot open a network connection, load code, start a process, read environment variables, or learn the content of memory it was not given.
4. Integrity: checksums and structural checks detect a corrupt or hostile database file. Where a check cannot catch a consistent forgery, the result is only wrong query results, never memory unsafety. Checksums are not authentication: an attacker who can write the file can change its content.
5. No ambient authority in the CLI output: data cannot inject terminal control sequences (22-cli.md).
6. No model calls: the library contains no language-model client, no provider endpoint and no API key setting (`u_sec_imports`). A host gives a client it does not trust a restricted connection (`CN_CONN_READ_ONLY` or `CN_CONN_TEMPLATES_ONLY`, 20-c-api.md), and no statement can lift the restriction. The statements such a connection prepares cannot open files: a path given to `LOAD CSV`, `COPY` or a SPARQL `LOAD`, or a JSON-LD context, fails at bind time with `CN_ERR_NOT_ALLOWED`, whatever the database's `file_access`.

Not provided: encryption at rest, authentication, access control inside a database, protection against a hostile host process, side-channel resistance, and protection against denial of service by expensive statements beyond the resource limits.

## File-access boundary

`cn_open_options.file_access`:

| Value | Statements may |
|---|---|
| `CN_FS_NONE` (library default) | Touch no file. `LOAD CSV`, `COPY … FROM/TO`, SPARQL `LOAD`, Gremlin `io()`, import and export functions with a path: all fail with `CN_ERR_FILE_ACCESS_DENIED` at bind time, before any row is read |
| `CN_FS_GRANTED_ONLY` | Read under directories granted with `CN_FS_READ`, write under directories granted with `CN_FS_WRITE` (`cn_fs_grant`) |
| `CN_FS_ALL` (CLI default) | Any path the process can access |

- Every path below, and the database and temp paths, are resolved by the local walk of 02-os.md: a mount, junction, link or reparse point that leads to a remote or unverifiable volume fails with `CN_ERR_NOT_LOCAL` before the remote side is opened. Locality is part of the open, never a check after it.
- Reading a file named by a statement takes three steps. (1) Open it for reading only, with no create and no truncate, and on POSIX with `O_NONBLOCK | O_NOCTTY`. The open itself then changes nothing, and a FIFO without a writer or a terminal never blocks it or becomes the controlling terminal. `O_NONBLOCK` is cleared only after step 2 accepts the object (02-os.md). (2) Refuse if the opened object's file identity (`os_file_identity`) equals that of any database open in this process, whatever name led to it, or if the opened object is not a regular file (`S_ISREG` on POSIX, and no reparse tag and `FILE_TYPE_DISK` on Windows). The error is `CN_ERR_FILE_ACCESS_DENIED` with detail `CN_DETAIL_NOT_REGULAR`, under every setting (FIFOs, sockets, devices and alternate data streams; UNC and network paths never reach step 2). A database open for writing, in this process or another, already refuses the open of step 1 with `CN_ERR_LOCKED`: by its share mode on Windows, and on POSIX because the open takes a shared `flock` until the file is closed (02-os.md). A database that another process has open read-only is not recognized, on any OS: a statement may read it like any other file its setting allows, and cannot change it. (3) Under `CN_FS_GRANTED_ONLY`, require the opened object's canonical path to lie, component-wise, under a directory granted for reading. The check reads only the first `g + 1` bytes of that path, where `g` is the length of the granted path, so a canonical path of any length is compared without a buffer larger than a grant. The checks are on the opened object, so a link or a `..` cannot escape and nothing changes between check and use. Only then is the first byte read.
- Writing a file named by a statement: (1) split the path into directory and final name; a final name with a separator, `.` or `..` is refused; (2) open the directory itself (`os_dir_open`), which pins the directory object; (3) under `CN_FS_GRANTED_ONLY`, require the opened directory's canonical path to lie under a directory granted for writing; denial happens here, before anything is created; (4) refuse if the final name already exists in that directory; (5) create the staging file relative to the directory handle, exclusively and without following links (`os_dir_create_file`); (6) write and sync, keeping the staging handle open; (7) publish through the same directory handle and the still-open staging handle (`os_dir_publish`). The publication never replaces anything, on every OS, so a file or database that appeared at the final name after step 4 makes it fail and stays intact. There is no overwrite option: a check and a replacement cannot be one operation on every OS, so the caller deletes the old file or writes to a new name. Staging and publication are bound to the directory object that was checked in step 3: renaming or replacing the directory's path in between does not move the output elsewhere. On failure the staging file is removed through the same handle.
- A statement can never open the engine's temp files: on Windows they are opened without sharing, and on POSIX they are unlinked, so no path leads to them; `/proc` and `/dev/fd` are not local file systems, which the path walk refuses.
- Data the host opens needs no path at all: a host source or sink bound as a `COPY` parameter (`cn_bind_source`, `cn_bind_sink`, `cn_bind_arrow_source`) works under `CN_FS_NONE`.
- URLs are never fetched. A URL in a statement or a file is an error (`SERVICE`, remote JSON-LD contexts, XML external entities, `LOAD <http…>`).
- Temp files are in a private directory with owner-only access and have a random 128-bit name component. They are unlinked or delete-on-close, and cleaned at open by exact database id and owner lock (02-os.md). A statement cannot name them.
- Native extension loading does not exist. `cn_register_function` takes a function pointer from trusted host code.
- Arrow pointers are accepted only through `constellation_arrow.h`, which statements cannot reach. Bindings expose it to host code only.

## Controls by subsystem

| Area | Control | Where |
|---|---|---|
| All decoders | Bounds-checked cursors, checked arithmetic, no struct casts from bytes, lengths validated against remaining bytes and against the budget before any reservation | conventions.md, 04-format.md |
| Depth | Explicit stacks in charged, spillable memory; the few recursive functions have a fixed depth limit (`tools/stackcheck.py`) | conventions.md, 13-parser-binder.md |
| Database file | Per-page checksum, identity, generation and type checks; structural checks in every decoder (sorted keys, offsets inside the page, child ranges consistent with separators); version and feature refusal without writing; a full check (`cn_check`) | 03-buffer.md, 04-format.md, 05-tree.md |
| Hostile but checksum-valid pages | Decoders treat page content as untrusted even after the checksum passes: every offset, count and width is checked again. A B+ tree walk checks that each child's first key is within its parent's bounds, and stops after `height` levels, so a cycle of page references cannot loop | 05-tree.md |
| Log | Epoch, chain, per-transaction checksum, bounded record lengths, two-pass replay | 08-log-recovery.md |
| Hash tables on untrusted keys | SipHash-1-3 with a per-open random key; the truncated-key hash uses a per-database key | conventions.md, 04-format.md |
| Regular expressions | Automaton simulation in linear time for regular patterns; a backtracking matcher with a paged stack and cancellation for the rest; no fixed caps | 13-parser-binder.md |
| Decompression | Ratio is unbounded by design but output goes to temp under the temp limit; history through `io_hist` at a fixed memory cost | 19-import-export.md |
| XML | No external entities; internal entity expansion limits | 19-import-export.md |
| Numbers and text | Own parsers with exact rules; no locale; no `printf` with data-derived formats | 06-model.md, conventions.md |
| Error messages and logs | Escaped, bounded samples; never parameter values but the refused names of 20-c-api.md; no secrets | 20-c-api.md |
| Randomness | OS entropy only; open fails without it | 02-os.md |
| Process | No network symbols linked; no `dlopen`, `system`, `exec`; import lint per object file | conventions.md |
| Build | Hardening flags; trap-mode UBSan in decoders in release builds | conventions.md |
| Supply chain | Every reused file listed with version, license and local changes; no binary dependencies; no download at build time | 26-reuse.md |

## Verification

- Static analysis: `clang-tidy` (bugprone, cert, clang-analyzer), symbol and import lints.
- Sanitizers: ASan and UBSan on all tests.
- Fuzzing: there is one libFuzzer target per parser, one per file-format decoder, one for recovery from arbitrary database and log bytes, and one for API call sequences. Each starts from the seeds in its `fuzz/` folder.
- A hostile-database corpus: for every page type and every field, it has files with that field mutated and the checksum recomputed. Opening and querying each file must return an error or a result, never trap.
- A finding in any of these is fixed with a regression test at the lowest level that reproduces it.

Tests lower the risk of vulnerabilities, but they cannot prove that there are none.

## Interface

```c
cn_status cn_fs_grant(cn_db, const char *dir, uint64_t len, uint32_t rights, cn_error *);
cn_status cn_fs_revoke_all(cn_db);
/* internal, the only entry for statement-initiated file access */
cn_status io_source_open_path(struct exec_ctx *, cn_slice path, struct io_source *out);   /* path ≤ 32,767 bytes (00-overview.md) */
cn_status io_sink_open_path(struct exec_ctx *, cn_slice path, struct io_sink *out);   /* never replaces a file */
```

Grants are a fixed table of 32 canonical directory paths per database (`ACC_FIXED`, 512 bytes each). `cn_fs_grant` opens the directory with `os_dir_open` and stores `os_dir_canonical`, so case, short names and links cannot make a grant miss; a canonical directory path of 512 bytes or more is `CN_ERR_ARGUMENT`, and a 33rd grant is `CN_ERR_MISUSE`. `cn_fs_revoke_all` affects opens that start after it.

## Data structures

The grant table has 32 entries of 512 bytes per database (canonical directory path, rights), charged to `ACC_FIXED`. The SipHash keys take 16 bytes per open (random) and 16 bytes per database (derived from `db_id`).

## Memory and spill

No memory of its own beyond the grant table. Every limit that protects memory or disk against hostile input is enforced by the subsystem that owns the data (01-memory.md, 10-operators.md, 19-import-export.md).

## Invariants

1. Every statement-initiated file open goes through `io_source_open_path` or `io_sink_open_path`, which implement the two protocols above. The import lint proves that no other code calls `os_file_open`, `os_dir_open` or `os_dir_create_file` with a statement-derived path.
2. Under `CN_FS_NONE`, no statement in any language causes an `os_file_open` call other than on the database and temp files.
3. There is no code path that derives a memory size, a loop bound or a file offset from untrusted bytes without checking against a trusted bound.
4. The linked binary does not import any socket, process-creation or dynamic-loading symbols.

## Failure modes

An attempted violation is an ordinary error (`CN_ERR_FILE_ACCESS_DENIED`, `CN_ERR_UNSUPPORTED`, or a corruption error). The engine does not log, count or throttle attempts.

## Tests

- `u_sec_fs_read_grants`: reads through the three settings: nothing opens under `CN_FS_NONE`; under `CN_FS_ALL` any regular file opens but not the database, by its name or through a hard link, and not a directory; under `CN_FS_GRANTED_ONLY` only a file under a directory granted for reading, with the grant given in another case, a write-only grant, a `..` path into an ungranted directory, `cn_fs_revoke_all`, a 33rd grant and rights outside read and write.
- `u_sec_fs_write_grants` tests output sinks through the grants. A write under a write grant is published by `finish(true)` and discarded by `finish(false)`. A read grant, no grant, an existing file and the database's own path each give `CN_ERR_FILE_ACCESS_DENIED`, and a refused open creates no file.
- `z_recovery`: a libFuzzer target that opens arbitrary database and log bytes (with checksums recomputed by the mutator) and runs recovery and `cn_check`. Together with the format, language, reader and API fuzzers (`z_fmt_root`, `z_fmt_page`, `z_fmt_log_block`, `z_fmt_packed_block`, `z_fmt_value`, `z_fmt_key`, `z_lang_parsers`, `z_io_reader_csv`, `z_io_reader_parquet`, `z_io_reader_nt`, `z_api_calls`), it follows the rules of Verification.
- `u_sec_regex_blowup`: patterns that take exponential time in a backtracking engine finish in linear time.
- `u_sec_error_text` (`tests/unit/api_engine/engine.c`): 11 statements that fail on a parameter, among them `LOAD CSV FROM $x`, name neither its value nor a part of it.
- `u_sec_imports` (`tests/harness/imports.cmake`): of the engine's libraries, only `os` calls the system (`base` writes the message of a trap), none calls the C library's heap, files or processes, and `os` names no network, process, loader or file-mapping call.

## Lessons applied

8 and 12 (untrusted lengths and checksums before use), 30 (failure injection), 38 (decoder windows).

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X1 hardening flags per target | A flag is kept if it builds on the target and costs less than 2% on the benchmark mix; a flag dropped on one target is recorded with the reason | The list in conventions.md |
| X1 trap-mode checks in release | Kept in decoders unless they cost more than 3% on import benchmarks | On |
