# Constellation architecture overview

## Goals

- An embedded graph database engine in C23: a library linked into the host process, a CLI, and bindings for Java and Python. No server, no UI.
- A hard RAM limit and a fixed thread count, both set by the host. Every statement, load, index build, algorithm, transaction, checkpoint and recovery finishes inside the limit by using disk.
- Labelled property graphs and RDF in a single storage engine, with full openCypher and with GQL, Gremlin, GraphQL and SPARQL, all over one shared plan.
- ACID, with snapshot isolation by default and serializable on demand; many concurrent writers in one process; every commit synced.
- 64-bit everywhere a count can exceed 2^32. Designed for 10 billion entities, and tested at the same data-to-RAM ratio and with counters started close to their limits, without a full 10-billion run (D-NOFULLRUN).
- Reads first: lookups, traversals, aggregations, algorithms and bulk loads are optimized ahead of small writes, which remain safe and fast.
- The smallest code that achieves all of the above: one delta tree, flat row batches, one external sorter, greedy planning, and one paged implementation per algorithm. A faster operator is added beside a simple one, which stays as its correctness oracle.

## Non-goals

- Client-server operation, replication, clustering, or network access of any kind.
- More than one process on a database that is open for writing.
- Encryption at rest, authentication and access control.
- Loading native extensions. MSVC and GCC builds.
- eBPF and WebAssembly extensions, or untrusted user code of any kind.
- Calling language models. The engine has no model client and no API key. An MCP server would be a separate program that uses only the public C API.
- Memory-mapped database files.
- Approximate results under exact names.

## Files

| File | Subsystem | Source modules |
|---|---|---|
| conventions.md | C subset, rules, commits | all |
| registry.md | The one list of requirement, model, experiment and test ids, with the inputs of experiments and the benchmark data | — |
| 01-memory.md | Budget, arena, grants, admission | `mem` |
| 02-os.md | OS layer, I/O, durability, locking, simulated OS | `os`, `os_sim` |
| 03-buffer.md | Frames, page table, replacement, copy-on-write rule | `buf` |
| 04-format.md | Every byte on disk, key and value encodings, keyspace and sequence registries | `fmt`, `base` |
| 05-tree.md | Space map, B+ tree, large values, delta, drain, trim, purge | `sm`, `bt`, part of `store` |
| 06-model.md | LPG and RDF model, catalog, dictionaries, values, index contract | `val`, `store` |
| 07-mvcc.md | Snapshots, visibility, conflicts, statements, serializable | `txn` |
| 08-log-recovery.md | Commit, log, checkpoint, recovery | `log`, `ckpt` |
| 09-scheduler.md | Workers, tasks, lock ranks | `sch` |
| 10-operators.md | Batches, stages, temp streams, sorter, paged containers, operators | `tmp`, `sort`, `pc`, `exec` |
| 11-values-api.md | Values across C, Arrow, Java, Python | `api`, bindings |
| 12-plan.md | Logical algebra, flags, effects, EXPLAIN | `plan` |
| 13-parser-binder.md | Scanner, parsers, binder, compile arena, regular expressions | `lang` |
| 14-optimizer.md | Statistics, cost, rewrites, ordering | `opt` |
| 15-opencypher.md | Conformance definition and test plan | `lang/opencypher` |
| 16-languages.md | GQL, Gremlin, GraphQL, SPARQL | `lang/*` |
| 17-algorithms.md | Roster, jobs | `alg` |
| 18-search.md | Full-text and vector | `fts`, `vec` |
| 19-import-export.md | Formats, codecs, bulk loader | `io`, `ld` |
| 20-c-api.md | Public C interface | `api` |
| 21-bindings.md | Java, Python | `bindings/` |
| 22-cli.md | Command-line program | `cli` |
| 23-security.md | Threat model, file-access boundary | cross-cutting |
| 24-testing.md | Harness, models, gates | `tests/` |
| 25-benchmarks.md | Comparison rules, release criteria, capacity sheet | `tests/bench/` |
| 26-reuse.md | Outside code and licenses | `src/third_party/` |
| decisions.md | Decisions, alternatives and reasons | — |

## Module map and layers

A module may include only the public headers of modules in lower layers. Modules of the same layer do not include each other unless the "Depends on" column names it. The include lint enforces this, and `tools/trace.py` checks the table against the headers. There are no cycles.

| Layer | Module | Depends on | Owns |
|---:|---|---|---|
| 0 | `base` | — | Fixed-width helpers, checked arithmetic, byte cursors, CRC32C, SipHash, LEB128, status codes, `cn_error` filling, `struct base_src` (the borrowed byte source of conventions.md) with `base_src_slice`, and `struct run_ctx`: opaque pointers to a memory account, a temp space, a buffer pool, a cancel flag and an error object |
| 1 | `os` (real) / `os_sim` (tests) | `base` | Files, directories, async I/O, sync, locks, threads, park, time, entropy, memory commit, process cap |
| 1 | `fmt` | `base` | All on-disk codecs, key and value encodings, log record and root record wire types, `fmt_pref` (pure) |
| 2 | `mem` | `base`, `os` | Arena, slabs, accounts, grants, admission, pools, chunks |
| 3 | `sch` | 0–2 | Workers, tasks, stride scheduling, requests, handoff slots, latches, freeze gate, rank checker |
| 4 | `buf` | 0–3 | Frames, page table, CLOCK, cleaning, epochs, copy-on-write rule |
| 5 | `tmp` | 0–4 | Temp file extents, streams, temp pages |
| 6 | `sm` | 0–5 | Space-map bits, pending frees, allocation claims, reserves; no tree edits |
| 6 | `bt` | 0–5, `sm` | B+ tree, cursors, group walks, bulk build, large values, and the meta-tree rows of the space map (`KS_FREED`, `KS_STAGED`, `KS_OWNER`) |
| 6 | `sort` | 0–5 | External sorter over byte keys; long keys are kept whole in its key stream |
| 6 | `pc` | 0–5 | Paged containers |
| 7 | `log` | 0–5 | Log run, batches, scan |
| 7 | `txn` | 0–6, `log` | Ids, tables, views, visibility, statement atomicity, redo list, key guards, serializable ranges, final validation, publication |
| 7 | `ckpt` | 0–6, `log`, `txn` | Commit leader and durable commit on both paths (`ckpt_commit`: log path P1–P7 and checkpoint path), checkpoint, recovery, creation, clean close, durable pins |
| 8 | `val` | 0–6 | Value decode, compare, keys per mode, builders, readers, decimal, temporal, zones |
| 9 | `store` | 0–8 | Keyspaces, catalog, dictionaries, graph and quad operations, merged stream, drain, trim, purge, exact counts (`KS_STATDELTA`), constraints, the index-maintenance table |
| 10 | `plan` | 0–6, `val` | Algebra, flags, effect types, Eager placement, the paged compile arena, EXPLAIN |
| 11 | `exec` | 0–10 | Batches, operator contract, stage driver, operators, expressions, function registry, regular expressions, the operator registration table |
| 12 | `opt` | 0–11 | Rewrites, cost, ordering, physical plan, the `Analyze` operator and the `KS_HIST` layout |
| 13 | `lang` and `lang/<name>` | `plan`, `opt`, `val`, `exec` (function registry), `store` (dictionary and catalog reads), `txn` (snapshot catalog version), `bt` (temp large values) | Scanner, expression and pattern parsers, binder, per-language front ends |
| 14 | `alg`, `fts`, `vec`, `io`, `ld` | 0–13 as needed; `ld` also uses `io`; `vec` uses `fts`, `fts` does not use `vec`; otherwise independent of each other | Algorithms and jobs; search; formats and codecs; bulk loader |
| 15 | `api` | 0–13; the registration function of each layer 14 module, called in `src/api/api_engine.c` | `constellation.h`, handle table, `constellation_arrow.h` |
| 16 | `cli` | `api`; from `os`, only `os_std_*`, `os_term_raw`, `os_term_columns`, `os_cli_init`, `os_state_dir`, `os_process_cap_set`, `os_process_cap_get`, `os_process_memory`, `os_file_open`, `os_file_read_at`, `os_file_write_at`, `os_file_size`, `os_file_sync`, `os_file_close` for `-f`, `.read` and history, `os_file_under` for `--no-file-access`, `os_path_sep` for `--output`, `os_machine` for the default `--memory`, `os_now_monotonic_ns` for `.timer`, and the `os_dir_*` calls for history and `--output` | |
| 16 | `bindings/java`, `bindings/python` | `api` only | |

Two registration tables, both filled before the workers start, let the lower layers call the higher ones without including them. Through `store_index_ops_set` (06-model.md), `store` calls `fts` and `vec` maintenance. Through `exec_op_register` (operator kind → `exec_vtab`), `exec` runs the `Algorithm` operator and the import and export operators of layer 14.

## Contracts between modules

| Contract | Between | Defined in | Rules in one line |
|---|---|---|---|
| `struct run_ctx` | `tmp`, `sort`, `pc`, `val` and everything above | base (this file's module map) | Borrowed pointers, valid for the statement or task; no ownership moves |
| Redo list | `store` → `txn` → commit leader in `ckpt` | 07-mvcc.md, 08-log-recovery.md | `txn_redo_append` before each install, with no key guard and no page latch held, bytes copied; a restarted install reuses its record; a failed writing statement makes its transaction abort-only, so a committing transaction's list holds all its changes; read only by the leader |
| Key guard and group walk | `store` ↔ `txn`, `bt` | 07-mvcc.md, 05-tree.md | Guard before the gate and before page latches; several guards taken in ascending index; released before any wait; cursors reposition by key after a re-latch |
| Index maintenance | `store` → `fts`, `vec` | 06-model.md | `prepare` before the property install (may wait, restartable, interns and takes ids); `on_change` after it, same statement, no latch, never waits; callee writes only its own keyspaces; errors fail the statement |
| Operator registration | `exec` → layer 14 | 10-operators.md | One `exec_vtab` per operator kind; same contract as built-in operators |
| Host stream handoff | `sch` ↔ `api` | 09-scheduler.md | One slab per statement; provider callbacks only on the calling host thread |
| Stream ownership | `tmp`, `io`, `api` | 05-tree.md, 19-import-export.md, 20-c-api.md | A stream, large value or sink has one owner at a time; transfer is explicit and the giver keeps no reference; a host sink that gets `finish(false)` discards |
| Operator continuation | `exec` ↔ `sch` ↔ `txn` | 09-scheduler.md, 10-operators.md | A callee that finds an engine resource missing arms the task's wait descriptor and returns `CN_WAIT`; the operator keeps its position and passes it up; the stage driver ends the turn with `SCH_WAIT`; `CN_PENDING` is only output backpressure; no worker blocks inside an operator |

The file named gives the lifetimes, latch rules and failure behaviour of each contract.

## Shared helpers that must not be duplicated

| Need | The one implementation |
|---|---|
| Bounds-checked reading and writing of bytes, LEB128, checked arithmetic | `base` |
| Checksums | `base_crc32c` |
| Sorting anything larger than a batch | `sort` |
| Any state with random access larger than its grant | `pc` |
| Any byte stream to disk | `tmp_stream` |
| Any value larger than 1,000 bytes | `val_builder`, `val_reader`, `lob` |
| Passing bytes that a user, a file or the database supplies across an interface | `base_src`, `val_src_open` (conventions.md) |
| Comparing, hashing, grouping, ordering values | `val_key`, `val_equal`, `val_compare` |
| Reading base plus delta | `store_iter` |
| Deciding a write conflict | The install procedure of 07-mvcc.md |
| Name, term and set ids | `store_intern` |
| Text to number, number to text | `val` |
| UTF-8 validation, code point classes | `base` + embedded tables |
| Scanning tokens, parsing expressions, patterns | `lang` core |
| Regular expressions | The matcher of 13-parser-binder.md |
| Decompression history | `io_hist` |
| Opening or creating a file named by a statement | `io_source_open_path`, `io_sink_open_path` |
| Waiting for I/O, parking, waking | `sch` |
| Test data, result comparison, fault injection | `tgen`, `check.py`, `os_sim` |

## Observation events

An event is 64 bytes: version, kind, outcome, source (operator or subsystem id), an opaque execution id, a timestamp and five counters (`struct cn_event`, 20-c-api.md). It never holds statement text, values or file paths. The emitter fills it after leaving its critical section and stores it in the database's ring, one slab of 910 slots of 72 bytes (the event and a sequence word). The emitter takes `h` with one atomic increment, moves the slot's sequence from an even value no later than `2h` to `2h + 1` with a compare-and-swap, writes the event and stores `2h + 2`; a slot still being written, or already taken by a later event, drops the event, and the next read counts it lost. It never waits, allocates or fails. `cn_events_read` checks the sequence before and after its copy, so it never returns a torn event; one read cursor per database is advanced by compare-and-swap, so concurrent readers each get distinct events; `lost` counts the events dropped or overwritten since the previous read. The emit call lives in `base` and `run_ctx` carries the ring. Events never change execution: plans, results and timings of everything else are the same with no reader, a slow reader or a full ring. The host drains the ring with `cn_events_read`.

| Kind | Emitted by | Counters |
|---|---|---|
| `STMT_END` | 20-c-api.md, when a result reaches `CN_EOF`, fails or is closed | rows, pages read, temp bytes written, wall microseconds, peak grant bytes |
| `GRANT_WAIT` | The caller of `mem_admit` that waited (01-memory.md), when its grant is given or refused | wait microseconds, bytes asked, bytes given |
| `SPILL` | `sort` when a sorter writes its first run, and `pc` when a paged container moves from its slabs to temp pages, with the execution id of the statement whose `run_ctx` they hold; `mem` emits nothing | bytes in RAM at that point (the sorter's run area, the container's slabs), grant bytes (the sorter's own, the container's account) |
| `COMMIT` | 08-log-recovery.md, at the end of each commit (committed, conflict, failed, unknown) | log bytes, queue wait microseconds, sync microseconds |
| `CHECKPOINT` | 08-log-recovery.md, at C1 start and at the end of the checkpoint | dirty pages, pages written, microseconds |

An event's outcome is the status its operation ended with, 0 for success. A statement's `STMT_END` comes once per execution, at whichever of its end, its failure or its close comes first. `cn_events_read` with a null `n` or `lost`, or a null `out` with a nonzero `cap`, is `CN_ERR_ARGUMENT`.

`cn_memory_stats`, `cn_progress` and `PROFILE` have counters of their own.

## Constants and limits

Each limit has an error code and a test. There are no other fixed limits. Wire sizes (`BATCH_PAYLOAD_MAX`, `CELL_MAX`, cut-key lengths) are defined only in 04-format.md.

| Name | Value | When exceeded |
|---|---|---|
| Page size `PS` | 4,096 | Creation with another size fails with `CN_ERR_ARGUMENT` |
| Slab, temp extent | 65,536 bytes | — |
| Largest contiguous object | 1 slab | Design rule; larger data is chunked or paged |
| `STACK_BYTES` | 262,144 | Build fails if the call-graph bound exceeds 196,608 |
| `G_MIN`, background grant minimum | 19 slabs, 8 slabs | — |
| Operators per stage | 64 (`EXEC_STAGE_OPS_MAX`) | Design rule; the stage is cut |
| `L_MIN(N, PS)` | Formula and table in 01-memory.md (11,665,408 bytes at `N = 1`) | `CN_ERR_LIMIT_TOO_SMALL` |
| `PIN_MAX` per task | 16 frames | `CN_ASSERT` |
| `QD_MAX` | 32 | Requests wait |
| Open files and directories | No fixed count: each pool grows by 64 (02-os.md) | `CN_ERR_OS_COMMIT` when the OS has no memory for a block (`u_os_file_pool`, `u_os_dir_pool`) |
| `OS_THREADS_MAX` | 256 | `CN_ERR_ARGUMENT` (`u_os_counters`) |
| Path scratch slots | 2 | A third path walk waits |
| Log run | Fixed at creation: 262,144 bytes to 1 GiB, default 8 MiB | A checkpoint empties it; a transaction above `BATCH_PAYLOAD_MAX` takes the checkpoint path |
| Stored key | 512 bytes; longer value components are cut with a hash | Transparent |
| Inline value | 1,000 bytes, then large value | Transparent |
| Tree height | 35 levels | `CN_ERR_INTERNAL`; unreachable: 36 levels need more than 2^52 pages (05-tree.md) |
| Tuple arity | 6 | Design rule |
| Sorter run area | 65,535 slabs, so record offsets fit 32 bits; a larger grant forms more runs | Transparent |
| Sorter record | 65,536 bytes with its header; exec spills variable cells first | Design rule; `CN_ASSERT` (`u_sort_record_bounds`) |
| Sorter key prefix | 1 to 480 bytes; a long key is the prefix plus a 40-byte reference | Design rule; `CN_ASSERT` (`u_sort_record_bounds`) |
| Combining sorter payload | 4,096 bytes | Design rule; `CN_ASSERT` (`u_sort_record_bounds`) |
| Paged container element | 1 to 512 bytes | Design rule; `CN_ASSERT` (`u_pc_array_edges`) |
| `pc_array` in-grant size | 8,192 slabs and one directory slab | Transparent: pages |
| Physical columns per batch | 512; further columns in the overflow column | Transparent |
| Catalog ids (labels, types, property keys, graph instances, indexes, constraints) | 2^63, 64-bit everywhere | `CN_ERR_CATALOG_FULL` |
| Node, term, transaction, label-set and property-set ids, relationship ids (`rel_id`), Gremlin ordinals, vector cluster ids, commit numbers | 2^63 | `CN_ERR_ID_SPACE`; writes refused |
| Decimal scale | `−(2^63 − 1)` to `2^63 − 1` | `CN_ERR_ARGUMENT` |
| Database file size | 367,416,000,000 pages, 1,504,935,936,000,000 bytes at `PS = 4,096` (the space map's reach with a free hint per `SM_INDEX` entry, 04-format.md) | `CN_ERR_DISK_FULL` naming the limit |
| Compile arena object | 1 to 4,056 bytes; lists of any length are chained blocks | Design rule; `CN_ASSERT` (`u_plan_arena_bounds`) |
| Arena pages pinned per task | 8 | Design rule; `CN_ASSERT` (`u_plan_arena_bounds`) |
| Front-end state in the compile window | 4,096 bytes (`LANG_FRONTEND_STATE_MAX`); deeper state is in arena stacks | Design rule; `static_assert` per front end |
| Thrift nesting in Parquet metadata | 64 | `CN_ERR_IMPORT_CORRUPT` |
| Statements per transaction | 2^32 − 2 | `CN_ERR_TXN_ABORTED` on the next statement |
| Open databases per process | 32. Each open after the first needs `D_db(arena)` more slabs of the limit, 23 at `L_MIN` and more as the per-database caches grow with the arena (01-memory.md) | `CN_ERR_BUSY`; `CN_ERR_MEMORY_LIMIT` when `D_db` does not fit |
| Views | `txn_max + statements_max + 2` | — |
| Durable pins (resumable jobs) | 4 | `CN_ERR_BUSY` |
| Key guards | 1,024 | Installs on keys that share a guard take turns; never a conflict |
| File-access grants per database | 32 | `CN_ERR_MISUSE` |
| Path named by a statement | 32,767 bytes of UTF-8 | `CN_ERR_ARGUMENT` at bind time, from the value's length, before any byte is copied |
| `connections_max`, `statements_max`, `txn_max`, `tasks_max` | Formulas in 09-scheduler.md | Wait or `CN_ERR_BUSY` |
| XML entity expansion | 10,000 entities, depth 8, 16 MiB | `CN_ERR_IMPORT_LIMIT`, configurable |

## Requirements

The requirement table, with the sections that meet each requirement and the test ids that prove it, is in registry.md. `tools/trace.py` fails when a requirement lacks an executable test id; R8, whose proof is a benchmark, R45 and R47 name a record instead.

## Lessons

| Lesson | Rule |
|---|---|
| 1 | Reserve every byte against one budget before allocating; a resize reserves old plus new; no path is exempt |
| 2 | Never let "no temp directory" or a failed grant mean "no limit"; grants are all-or-nothing at a fixed minimum |
| 3 | Give every operator a disk path at its fixed minimum and let it finish on disk; never refuse a query because memory is full |
| 4 | Guarantee progress when one key holds most rows |
| 5 | Never write a page a durable root can reach; two root slots, each synced before the other is reused |
| 6 | A failed write or sync stops all writes; return COMMIT_UNKNOWN |
| 7 | Check, log, sync, then publish in log order; publishing cannot fail or allocate |
| 8 | Checksum every log record, bound every length, tell a torn tail from corruption |
| 9 | Ship durable commits by default |
| 10 | Treat write-through as unflushed |
| 11 | Use 64-bit ids, counts and offsets everywhere; test values past 2^32 |
| 12 | Treat every length and count in files and imports as untrusted |
| 13 | Size metadata by RAM, not by data; load it on demand |
| 14 | No RAM structure that grows with rows |
| 15 | Keep deltas per row, not per vector |
| 16 | Choose encodings only after a bit-exact check |
| 17 | Put bulk loads inside the atomic commit |
| 18 | No silent fixed limits |
| 19 | Results must not depend on RAM limit or thread count; test both |
| 20 | Never drop or retype input rows silently |
| 21 | Release stream buffers as soon as no worker needs them |
| 22 | Apply visibility and filters before the top-k cut |
| 23 | Compile every language into one typed algebra; never translate to Cypher text |
| 24 | Pin official suites; a skip is a failure |
| 25 | Run statement semantics exactly: DELETE checked at statement end, SET in row then item order, clock fixed per statement, whole statement rolls back |
| 26 | Keep deleted entities in rows: type readable, properties raise EntityNotFound |
| 27 | Use one equivalence for DISTINCT, grouping, hashing and sorting |
| 28 | Count memory in plan cost and give compilation a budget with a greedy fallback |
| 29 | Prove commit, recovery and conflict rules with small state checkers |
| 30 | Inject failures at every allocation, write and sync |
| 31 | Count temp disk exactly and stop cleanly at the disk limit |
| 32 | Hold no lock while waiting for I/O; size by bytes |
| 33 | Never let a cache or spill file be the only copy |
| 34 | Keep spill state exact and resumable |
| 35 | Version the format, every index and every tokenizer |
| 36 | Benchmark at equal limits and record all settings |
| 37 | Make bindings first-class: refcounted handles, per-call errors, use-after-close tests |
| 38 | Decoder and parser windows must fit the budget or spill |
| 39 | Group commit: batch k+1 never overwrites a sector holding an acknowledged commit |
| 40 | Do not copy CC-BY-SA docs text; do not call the product or its language "Cypher" or "openCypher" |
