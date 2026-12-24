# Testing

## Responsibilities

- One harness, one set of data generators, one result checker, and one set of tools for RAM limits, spilling, I/O faults, crashes and schedules. The tests of every subsystem use them.
- State checkers for the rules that span crashes or threads.
- Gates: what must pass before a platform is called supported, before a claim is made and before a release.

Every requirement, model, experiment and test id is listed once in registry.md.

## Layout

| Part | Location | Language | Notes |
|---|---|---|---|
| Unit and fault tests | `tests/unit/<module>/`, one executable per module | C | Link the module plus `os_sim`; registered with `CN_TEST(id)`; run by `ctest` |
| Models | `tests/models/<name>.c`, one per protocol, sharing `state_search.h` | C | Self-contained breadth-first state checkers; print a shortest failing trace |
| Scenario runner | `tests/harness/run.py` | Python 3.11 standard library only | Drives the C API through `ctypes` in a child process per case, or the CLI for whole-process memory checks |
| Adapters | `tests/harness/adapters/` | Python | `tck` (the Gherkin files of the openCypher TCK), `gql_tck` (openGQL), `gremlin` (TinkerPop), `w3c` (the W3C manifests, with its own reader) |
| Generators | `tests/harness/gen/` | C library `tgen` | Graphs (uniform, power-law, chains, cliques, hubs, parallel relationships, self-loops), values of every type with boundary cases, RDF datasets, text corpora, vectors; all seeded |
| Result checker | `tests/harness/check.py` | Python | One result model: status, columns, ordered or bag rows, typed values, identities, paths, RDF terms, response trees, net effects, counters. Streams sorted results, so it handles large differential runs |
| Fuzzers | `tests/unit/fmt/fuzz/`, `tests/unit/api_engine/fuzz/` | C | libFuzzer targets and their seeds |
| Benchmarks | `tests/bench/` | C and Python | 25-benchmarks.md; never run with other suites |

A scenario is written once and run under a matrix chosen by its tags: `N` ∈ {1, 2, 3, 4, 16}, limit ∈ {minimum, minimum + 1 slab, 64 MiB, 4 GiB}, rewrites on and off.

A test never depends on how busy the machine is: a ctest `TIMEOUT` is a hang net, never a performance check, and an elapsed-time bound is checked only in the `b_` entries that `-DCN_BENCH=ON` registers, where `cn_test_timed()` is true.

A C test reaches the OS through the portable helpers of `tests/unit/cn_test.h` (threads, events, child processes, files, directories, a directory that refuses writes) and waits for an event without a limit. What only one OS has stays under `#ifdef` beside the case it serves.

`.github/workflows/ci.yml` runs the suite in release on Windows x64 and Linux x64 and under ASan and UBSan on Windows, and `macos.yml` in release on macOS ARM64 and x64. `build/inputs.py` fetches the published test suites it reads.

## Shared tools

| Tool | What it does |
|---|---|
| `os_sim` | 02-os.md: simulated files with written, OS and durable images, durable and non-durable names; crash with any allowed subset of unsynced sectors; error, short-I/O, late-completion and lying-sync injection; a path replaced between probe and open; fork; controlled thread schedules; fake clock and entropy; one seed replays a run. Threads interleave only at OS calls, latch enter and leave and clock reads, so it does not test weak memory ordering |
| Crash explorer | Records a trace of every write, sync and acknowledgement of a workload; for each prefix and each allowed durable subset (all subsets for small cases, seeded samples with reported coverage otherwise) reopens, runs recovery, compares with the reference; then crashes again inside recovery |
| Allocation failer | Counts `mem_` and `os_mem_` calls in a run, then reruns once per call with that call failing, and once per call with all later calls failing; checks result, handle counts, temp files, accounts |
| Disk-full driver | Fails growth after every 4 KiB step of a run |
| Memory checks | Engine bound: the engine's own peak counter against `L`, in every suite on every target. Process claim: the CLI under its own cap equal to `L` exactly (Job Object; `RLIMIT_DATA`), failing on any out-of-memory event and on a non-zero `commit_failures`. No allowance is added to `L` in any test |
| Schedule explorer | For 2 and 3 tasks, every interleaving of marked steps with 0, 1 and 2 forced switches; at `N = 1`, every position of every I/O completion relative to the task's steps |
| History checker (`tests/unit/api_oracle/history.c`) | Append-only list values, dependency graph, forbidden cycles per isolation level |
| Child process for adapters | Before loading the library the child calls `SetErrorMode(SEM_FAILCRITICALERRORS \| SEM_NOGPFAULTERRORBOX \| SEM_NOOPENFILEERRORBOX)` and `os.add_dll_directory` for the sanitizer runtime directory that ctest passes in `CN_SANITIZER_DLL_DIR`; a missing DLL is a harness error that stops the run and a trap is a failed case, never a dialog. `cn_add_test(name [TIMEOUT s] …)`; each suite is one ctest per feature file or manifest at one matrix cell, its timeout the file's case count × 10 s |
| Broken-rule builds | Each rule of "Rules and the tests that catch their breach" is broken by hand in a scratch copy when its test is written or changed; the named test must fail there and pass without the change |

## Models

Each model is a C program: a state struct, an `enabled actions` function, an `apply` function, invariants checked in every state, breadth-first search with a visited set, and a printed trace on failure. Sizes are fixed and small. The models prove the rules for the modelled sizes only, and the fault tests check the code.

| Model | States | Must always hold |
|---|---|---|
| M1 checkpoint and recovery | Two root slots at fixed places, one log run with epochs and chains, pages with generations, page allocation and the two-root release rule, log-path and checkpoint-path commits, commits held from C2 to C8, replay allocating pages free in the recovered root and a full disk at reopen (open refused, log kept, every acknowledged commit present after space is freed), sequence values logged in `0x04` records and upserted at C1 and C2 with a commit landing between them, then a crash and reopen, a crash in the middle of an index build leaving no catalog entry, its staged runs freed by a reclaim that first finds the disk full, a cleaner write of an older image completing before and after C4 visits its frame, `KS_FREED` rows appended during replay, staged runs of an unpublished bulk build and of a drain step, each owner row and its bits written in one hold, with a failure before and inside the hold, a checkpoint between allocation and splice, and another writer allocating next to the run before the reclaim, edits: a checkpoint freeze arriving between a tree write's path redirection and its `KS_FREED` insert, between a foreground large value's construction and its install, between two splices of one drain step whose second splice fails, and inside a retirement step of a published owner; freed runs on both sides of an `SM_LEAF` boundary released in steps; the first node and first relationship inserted into a newly created graph at `N = 1` with no `KS_SEQ` row; two open databases whose roots carry different epochs, the second opened while the first has dirty pages, a live writer after a crash that followed R10's first slot write, the first write after a clean reopen with an empty log, an interning system transaction after a clean reopen at `N = 1`, a fast-path load whose checkpoint commit sets the rank sequence before a clean reopen, a release of a run racing a writer that allocates the same pages and a checkpoint-path commit that publishes them, C6 succeeding and C7 failing for lack of space with R10's write failing again (repair pending), a read-only open with one damaged slot, torn, lost and reordered unsynced writes, failed syncs, damage to one slot, the catalog sequence raised past 2^32 by a test hook with a relationship type, a label and a property key above 2^32 written, checkpointed and replayed, crash at every step including each step of R10 and inside replay, an epoch that ends in the middle of the run followed by a checkpoint and a crash before C6, disk full on reopen, the log nearly full | Every acknowledged commit is present after recovery; at every image C3 captures, each allocated page is owned by exactly one durable record; an unacknowledged one is whole or absent; no page reachable from a durable root is written; no sequence value, transaction id or staging owner that a durable record carries is issued again; a log block of a durable root's epoch is never overwritten; recovery never needs more than one epoch; the log run's place never changes; a valid log is never reported as corrupt; every allocated page of a durable root has an owner; no live transaction id or page epoch meets one used by replay |
| M2 commit | Three transactions, the queue, batches, serializable validation with the watermark `V` captured before the first scan, one final validator for both commit paths, the mixed-isolation history of D-SERIAL, two transactions that read each other's keys in one batch, a catalog change (fast-path load, index publication) between a transaction's reads and its commit, a log error mid-batch, a read error in the `KS_STATUS` insert of a middle entry of a batch, an outcome inquiry between P3 and P5, snapshot creation, publication | Published commits are a prefix of `csn` order; no snapshot sees a later commit without an earlier one; a checkpoint image holds exactly the commits ≤ `ckpt_csn`; in all-serializable runs the committed history is serial in `csn` order |
| M3 status and statements | Transaction table, status entries, a redo append that fails before an install, an install that fails after its append, a transaction past `BATCH_PAYLOAD_MAX` whose redo stream is dropped, commit, a checkpoint between two statements, statement 2 overwriting statement 1's key and failing mid-write, a failed read-only statement, one statement writing one key twice and one `MERGE_SUM` key twice with a buffer miss restart on the second install, crash, replay under fresh ids, second crash during replay | A version is visible only per the visibility rules; a statement that fails after a write makes its transaction abort-only, so none of its transaction's versions is ever visible, before or after recovery; a failed read-only statement leaves its transaction usable; after replay each key has exactly the last value a committed transaction wrote; no committed id appears aborted during the move from table to status |
| M4 graph conflicts | Every row of the conflict table of 07-mvcc.md against its counterpart in both orders, with abort of either side: relationship insert against delete of either end node; property write, property add and label change against node delete; label removal against a constrained relationship insert; unique key inserts; child insert against parent delete; quad insert against `DROP`, `CLEAR` and `CREATE GRAPH`; any write against replacement of its graph instance; a key group spanning two leaves with an aborted head; a relationship insert and a delete of its end node under endpoint guards while a trim removes an earlier slot of the same leaf; an index build and writers that registered, read the catalog entry or committed before and after each of its steps; a fast-path load and a build in every order; a `KS_PMETA` add on a property against the delete of its vertex, in both commit orders; a covered property write against a label change that brings the element into coverage, in both install orders; a named-graph drop written as a `DROPPED` version; two transactions interning the same dictionary entry; checkpoint and drain in between | Invariant 5 of 07-mvcc.md in every committed state; of two conflicting transactions at most one commits; a non-conflicting writer always commits; one dictionary entry has one id; after an index build every owner has exactly its current entry |
| M5 merge | One reader on a frozen view, a read-only reader that starts at any point with `S = published_csn` while drains fold an insert, an update and a tombstone committed at 2 (a reader at `S = 1` on the mutable view cannot see such a fold: the drain's freeze makes its view frozen), one old read-write transaction, two drains with view replacements, drain steps bounded by output with `KS_DRAIN` rows and a crash between steps, a large value folded into the base and then trimmed from the delta, a writer updating the drained range during the drain, trims, a `MERGE_SUM` key with increments before and after a drain, a checkpoint and crash between drain and trim, a checkpoint between a drain step's allocation and its splice followed by a crash, a read-write scan that has decoded a base block and a delta entry when a drain splice and a trim of its range commit, resuming after the last emitted key, a read-only reader pinned at `S = 1` on graph `G` while a small replacement of `G` and another commit go through the log and a purge runs, page release with a read in flight, status removal | Each snapshot reads one correct value per key and one correct sum at every step; no version, status entry or page that a live snapshot, a durable root or an in-flight I/O needs is removed or reused |
| M6 resources | Two statements (one with a deep plan needing stage cuts, one with two nested `Apply` operators whose inner plans need the full stage grant), an idle cursor holding two result batches, a host holding a batch while its statement resumes, two host transactions, a writer at the minimum with one worker, a statement interning a new label through a system transaction at `N = 1` with every ordinary transaction slot in use, one worker with a prefetch and a cleaning batch in flight when it needs those pages, a host-stream handoff, an append-path bulk load and an index build with one worker and one background grant, an inline algorithm call whose output exceeds the temp limit, with forced stage cuts below and above it, a correlated `Apply` with one outer row whose inner algorithm output exceeds the temp limit, and two nested inline algorithm calls whose outer call has emitted a full chunk while a drain holds the one background grant, a large scalar inside a list read at a credit of one batch, a checkpoint, a drain, spilling, cancellation, every table at its limit | Some task can always advance or a clean error is returned; no reserve goes negative; no waiter holds a latch or a later resource; no worker sleeps on a condition that only an uncollected I/O completion can change |
| M7 latch | Readers, two writers, park and unpark on the latch word with the waiters and writer-waits bits; a cleaner copy, a second claimer, a write completion and a writer's change on one frame's state word | Mutual exclusion; no lost wake-up; a parked writer always has the writer-waits or exclusive bit set, so no new reader enters; a frame changed after the cleaner's copy is never clean until a later write covers the change |
| M8 jobs | A resumable job: submission as a checkpoint commit with its pin, a view replaced by a drain just before submission, state checkpoints, `STREAM` output with `(major, minor)` positions and acknowledgements, a commit between the submitter's snapshot and its submission, crash at each step including between delivery and acknowledgement, graph changes in between | A pin never names a page that is not durable; the job reads only its pinned snapshot; output positions are dense; a position is always delivered with the same row; state, counter and position change together |

## Rules and the tests that catch their breach

| Rule deliberately broken | Test that must fail |
|---|---|
| Allocate before reserving, or use the C heap | `u_sec_imports`, `f_mem_process_cap` |
| Require a block above one slab | `u_exec_batch_overflow`, `u_api_engine_wide_statement`, `u_io_codec_pieces` |
| Hand out partial grants | `s_mem_two_queries` |
| Use a reserve for ordinary work | `u_mem_reserve_db` |
| Let idle cursors keep memory | `u_api_engine_held_results_busy`, `u_api_engine_held_batch` |
| Size metadata by the database | `s_buf_metadata_by_ram` |
| Add a thread | `u_os_thread_count` |
| Hold a latch across I/O or a turn | `u_buf_clean_no_latch`, `s_buf_all_pinned`, rank checker |
| Park on an in-flight page without collecting | `s_buf_prefetch_n1` |
| Overwrite a reachable page | `f_buf_overwrite_reachable` |
| Put a page reference in the log | `f_recover_crash_in_recover` variant where replay allocates before reaching the record |
| Log a rolled-back statement's change | `m_statement_abort`, `u_txn_redo_list` |
| Write a log block during a checkpoint | `f_ckpt_no_log_write` |
| Reuse the last log block | `f_log_reuse_sector` |
| Write a batch before the previous sync | `f_log_torn_vs_corrupt` variant |
| Treat every bad block as a torn tail | `f_log_torn_vs_corrupt` |
| Retry a failed sync | `f_log_sync_fail_once` |
| Use a weaker sync call | `u_os_sync_call` |
| Free pages after one root sync | `f_ckpt_release_crash`, `u_ckpt_release_durable` |
| Release a page with I/O in flight | `u_sm_release_waits_for_io` |
| Acknowledge a checkpoint commit early | `f_ckpt_release_crash`, `u_ckpt_release_durable` |
| Make rollback allocate or do I/O; let a failed writing statement's transaction commit | `m_statement_abort`, `u_txn_cleanup_owns_installs` |
| Decide a conflict from one leaf | `u_txn_group_spans_leaves` |
| Check an end node before writing; skip a row of the conflict table | `m_write_conflicts`, `x_txn_pairs` |
| Let a load change an open transaction's reads | `u_txn_graph_instance` |
| Merge past a read-write snapshot | `u_txn_merge_horizon_writer` |
| Remove pages or status an old reader needs | `s_drain_pinned_current_view`, `s_trim_old_view` |
| Count a folded increment twice | `u_store_sum_no_double` |
| Forget a gap in a read range, or a catalog read | `x_txn_history` |
| Validate against published commits only | `m_commit_queue` |
| Publish out of order | `m_commit_queue`, `x_txn_history` |
| Reuse a transaction id | `u_seq_no_reuse` |
| Let recovery write a page a durable root reaches; issue a logged sequence value again | `f_ckpt_log_full_disk_full`, `u_recover_image_only`, `u_seq_no_reuse` |
| Prune trails or `k`-shortest searches by visited node | `u_path_modes`, `u_path_selectors` |
| Merge two prefixes at a pair under a path-level predicate, monotone or not | `u_path_selectors` |
| Freeze a checkpoint inside an edit; free a redirected page outside its edit | `u_sch_freeze_gate`, `u_ckpt_commit_during_freeze`, `m_checkpoint_recovery` |
| Delete every staging row in the publishing hold | `u_ckpt_publish_partial` |
| Coalesce a freed run across an `SM_LEAF` boundary | `u_sm_run_leaf_boundary` |
| Keep one epoch for the whole buffer pool | `u_buf_epoch_per_file` |
| Read a large value without its file slot | `u_buf_file_slots` |
| Resume a scan with a lookahead decoded before a drain splice | `u_store_iter_fold_resume`, `m_delta_merge` |
| Delete and insert per row in `UpdateQuads` | `u_op_update_quads_swap` |
| Apply an inner `Limit` or `TopK` across a whole chunk of outer rows | `u_op_apply_limit_per_parent` |
| Read a forward temp stream below its retained offset | `u_tmp_stream_modes` |
| Sort an ungrouped fixed-state aggregate | `u_op_aggregate_stream`, `u_exec_procedure_call` |
| Take a vector product residual by FMA | `u_vec_product_underflow` |
| Deliver rows before a statement's writes finish | `u_exec_early_stop_write` |
| Let writers change covered data during an index build | `u_txn_build_settle` |
| Pin a view whose pages are not durable | `u_ckpt_pin_commit`, `u_ckpt_pin_reopen_view` |
| Take locks in the wrong order | `u_sch_rank_checker`, `u_os_sim_switch_points` |
| Use uncontrolled time or randomness | `u_os_sim_determinism` |
| Open a statement path without the grant check, or publish outside the checked directory | `u_sec_fs_read_grants`, `u_sec_fs_write_grants`, `u_cli_no_file_access`, `u_os_dir_ops` |
| Accept a stale handle | `u_api_stale_handle` |
| Run a host stream callback on a worker | `u_api_provider_thread` |

## Sanitizers and static analysis

| Tool | Where | Runs on |
|---|---|---|
| ASan + UBSan | The `asan` preset on Windows, in CI; `posix-asan` for Linux and macOS | Every test, but on Windows not those of the Java and Python bindings |
| Leak check | Accounts, OS handle count and private bytes after `x_api_cycles` | Windows |
| libFuzzer | The `z_` tests of the `asan` build, with seeds in the `fuzz/` folder beside each target | Each run starts from the checked-in seeds |
| `clang-format`, `clang-tidy`, `ruff` | `build\lint.cmd`; `build.sh lint` for the POSIX part of `os` | Every change, in CI |
| `x_stackcheck` (`tools/stackcheck.py`) | Windows, release build | Every change |

A check that did not run on a target is reported as not run.

## Gates

1. A module is accepted when its tests pass under ASan and UBSan, its `s_` tests pass at the minimum limit, each named test fails once its rule is broken, and the lints are clean.
2. A platform is called supported when the full suite, the memory checks and the power-cut tests pass on a real machine of that platform (02-os.md).
3. A conformance claim needs the rules of 15-opencypher.md and 16-languages.md, with every exclusion listed.
4. The 10-billion claim needs the workloads of 25-benchmarks.md at the same data-to-RAM ratio, 32 MiB of RAM against about 1 million entities; the sparse boundary tests past 2^32 for node ids, relationship counts, page ids, file offsets, row counts, value lengths, arena references and paged-container indexes, each independently; and the tests that start a counter near its limit: id and commit-number sequences, transaction ids and statements per transaction, file offsets up to the maximum database file size, and tree heights 5 and 6. No full 10-billion run is made (D-NOFULLRUN).
5. A release needs the speed criterion of 25-benchmarks.md (D-SPEEDGATE).
6. A flaky test is a bug with the same priority as the code it covers. No test is weakened, skipped or deleted to make it pass.

`tools/trace.py` reads registry.md, the subsystem files and the tests. It fails when a requirement has no executable test id (R8, R45 and R47 name a record instead), when a test id named in a subsystem file or in conventions.md is not listed in registry.md under exactly one owner file or is missing from that file's "Tests" section, when no test defines a listed id, and when a test's id is not listed.

## Experiments

Experiments are throwaway programs kept outside the source tree. The table "Experiments" of registry.md is the only place that names an experiment's inputs; subsystem files give only the decision rule and the default. An experiment deletes its data at the end.

## Interface

```c
/* tests/unit/cn_test.h */
#define CN_TEST(id)   /* defines and registers static void id(int *failed) */
#define CN_CHECK(cond) /* prints the location and fails the test when cond is false */

/* src/os_sim/os_sim.h: one simulated machine per test process, reset by each test */
void os_sim_reset(uint64_t seed);
void os_sim_fail_nth(uint32_t call_class, uint64_t nth, enum os_sim_fault fault, cn_status status, bool and_later);
void os_sim_fail_clear(void);                           /* disarms the faults and crashes that have not fired */
void os_sim_fork_child(bool child);                     /* os_process_id answers as in a forked child, or the parent */
void os_sim_crash(uint32_t policy, uint64_t choice);   /* which unsynced sectors and names survive */
void os_sim_crash_at(uint32_t call_class, uint64_t nth, uint32_t policy, uint64_t choice);
void os_sim_schedule(const uint8_t *switch_points, uint32_t n);
void os_sim_budget(uint64_t steps, uint32_t stall_ms);
uint64_t os_sim_trace_hash(void);
uint64_t os_sim_calls(uint32_t call_class);
```

## Data structures

| Structure | Where | Size rule |
|---|---|---|
| `os_sim` sector store | Address space the test process reserves once (the test process is not under the engine's limit; the engine inside it still is, through `mem`) | 1 GiB of 512-byte sector versions: each written sector's durable version and its unsynced ones |
| Trace | Test process | 32 bytes per OS call; capped per test |
| Model state | Model process | Fixed struct per model, at most 256 bytes; visited set as a hash set of states |
| Result model | Python | Streamed; sorted runs on disk above 100,000 rows |

## Invariants

1. The expected result of a test never comes from the engine under test.
2. Each test can be reproduced from its id, matrix cell and seed.
3. Test data is generated, not stored: the repository holds generators and seeds.
4. Every id used in the architecture is in registry.md, and every id in registry.md is defined in the file it names.

## Memory and spill

A test runs at the limit of its matrix cell. The harness is outside the engine budget. Each test declares the disk it uses at its peak, at most 6 GB. A test that declares more than 1 GB runs alone. A larger input is written sparse or produced as a stream, and never stored. The C10B load, SNB SF10 and Graph500-26 are larger than this and are not run (D-NOFULLRUN).

## Failure modes

A harness error (count mismatch, missing file, adapter self-test failure, registry mismatch) fails the run before any case executes, so a broken harness cannot report passes.

## Tests

The models are the tests `m_checkpoint_recovery`, `m_commit_queue`, `m_statement_abort`, `m_write_conflicts`, `m_delta_merge`, `m_resource_waits`, `m_frame_latch` and `m_algorithm_jobs`. Each runs its checker to exhaustion and fails on any invariant violation.

The tree, tests and tools build on each target using the pinned Clang, with the conventions as errors (conventions.md).

The harness tests itself before any suite runs: `x_harness_counts` (suite file and case counts equal the pinned numbers: openCypher 220/3,897, openGQL 14/206, TinkerPop 159/2,095, and the W3C counts), `x_harness_no_popup` (a library with a missing dependency and one that traps: the child exits and no window opens), `x_harness_gremlin_values` (the Gremlin value grammar `v[…]`, `e[…]`, `d[…].x`, `p[…]`, `t[…]` and the GraphSON loader), `x_cypher_harness_selftest`, `x_checker_selftest` (bag, ordered and nested comparisons, float and temporal rules, on hand-written right and wrong results), `x_tgen_determinism` (same seed, same bytes), `x_trace_registry` (`tools/trace.py` on the tree).

- `u_tgen_degree_shape`: the count of power-law endpoints halves each time the id doubles, and uniform endpoints split evenly between the two halves.
- `u_tgen_edges_refuse_bad_nodes`: the edge generator refuses zero nodes and more than 2^53 nodes.
- `u_tgen_boundary_values`: the int64 and float64 boundary tables include the extreme, zero, denormal, infinite and NaN values.
- `u_tgen_decimal_literal_stream`: a long decimal literal has the exact byte length, and its zero run holds only zeros.
- `x_trace_selftest` (`tests/tools/test_trace.py`) the cases `tools/trace.py` accepts and refuses.
- `x_stackcheck_selftest` (`tests/tools/test_stackcheck.py`): the call graphs that `tools/stackcheck.py` accepts and refuses.
- `x_harness_w3c_gate` (`tests/harness/adapters/test_w3c_gate.py`): a W3C case that is a known failure and crashes the child fails the gate, as an unknown failure does.

## Lessons applied

19, 24, 29, 30, 36, and the failure-VFS and malloc-failure methods of SQLite.

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X1 toolchain: every C23 feature in conventions.md, atomics lock-freedom, each sanitizer and fuzzer, each hardening and link flag, per target | A feature or flag a target lacks is removed for all targets; missing tools are listed as not run | Windows x64 probes |
| X5 model sizes | Grow each model until a run takes 10 minutes; keep the largest size that finishes | Sizes in the model sources |
