# Benchmarks

## Responsibilities

- Define what "beats" means, on which workloads, against which engines, and under which equal settings.
- Define the workload weights that experiment decision rules refer to.
- Give one capacity estimate for the declared 10-billion-entity workload, computed from the encodings of 04-format.md. No full run of that workload is made (D-NOFULLRUN).

## Rules of comparison

1. Same machine, same drive, same data files, same thread count, same RAM cap enforced by the OS on the whole process, and same cold or warm state.
2. Same durability, or no comparison. A write workload is compared only between engines that sync every acknowledged commit. An engine that cannot do so is run in its safest mode, and its numbers go into a separate table headed "unmatched durability". They enter no ratio, no weighted time and no win or loss count.
3. Results must be equal before times are compared. The harness checks row sets (bags, or sequences where ordered) and, for iterative algorithms run to the same iteration count, numeric results within the stated tolerance. An unequal result is recorded as "wrong result", not as a time.
4. For each query and engine the record holds: completed or not (and why: out of memory, timeout, error, unsupported), cold and warm p50 and p99 over at least 10 runs, peak process RAM from the OS, database size on disk, temp peak, bytes read and written, CPU time, and the engine's version and settings. For Constellation it also holds system calls by kind and lock-wait time by lock rank, read from the engine's counters.
5. Cold means that the process was restarted and the OS cache dropped by the documented method of the OS, or that the machine was rebooted when no such method exists.
6. A query another engine did not finish is reported as such, not as a win by a factor.
7. The results are in docs/bench/comparison.md.

## Engines

| Engine | Version | Mode |
|---|---|---|
| Kuzu | 0.11.3 | Embedded, its buffer pool set to the cap minus its documented overhead |
| Ladybug | 0.23.1 | Same |
| Grafeo | 0.6.3 | Embedded, `memory_limit` set |
| NeuG | 0.4.0 | Embedded mode |
| DuckDB | 2.0.1 | For operations that overlap: scans, joins, aggregations, sorts, imports, exports, Parquet |
| SQLite | Commit `5af112c`, built with the project's compiler | For operations that overlap: point reads and writes by key, small transactions, durability cost |

## Workloads

| Id | Workload | Weight |
|---|---|---:|
| W1 | Point lookups by key and by id, returning 1, 5 and all properties | 15 |
| W2 | Traversals: 1-, 2-, 3-hop typed and untyped, hub expansion, shortest path, variable-length with bounds | 25 |
| W3 | Analytical queries: LDBC SNB BI queries, aggregations, filters on properties without declared indexes | 20 |
| W4 | Algorithms: the Graphalytics set (BFS, PageRank, WCC, CDLP, LCC, SSSP) | 15 |
| W5 | Bulk load: CSV and Parquet, numeric and string keys | 10 |
| W6 | Small writes: single-relationship inserts and deletes, property updates, with 1, 8 and 16 writers, every commit synced | 10 |
| W7 | Search: BM25 top-10, exact and approximate vector top-10 with filters | 5 |

"Benchmark data" in registry.md lists the data set of each workload (SNB SF1, LiveJournal, Graph500-22, datagen-7_5-fb). Each workload runs at RAM caps of 32 MiB, 1 GiB and 16 GiB, with 1 and 8 threads, cold and warm. Where another engine does not start at a cap, its smallest working cap is recorded.

The weighted workload of experiment decision rules is computed in two steps. For each workload, take the geometric mean over its queries of (candidate time / baseline time) at the 32 MiB and 1 GiB caps, with cold and warm counted equally. Then take the weighted geometric mean over workloads with the weights above. "Improves by 10%" means this number is at most 0.90. A main read's p99 "more than 5% worse" refers to any single query of W1 or W2, measured against a noise band established by 10 repetitions of the baseline.

## Release criteria

No engine beats a specialized one on its specialty, so the criteria separate what blocks a release from what is only reported (D-SPEEDGATE):

- Completion, hard gate: Constellation completes every query of every workload at every cap, including 32 MiB.
- Correctness, hard gate: every result equals the reference result.
- Speed gate: against each graph engine (Kuzu, Ladybug, Neo4j and the other graph references), every workload's weighted number must be at most 1.00 at every cap, thread count and state, or the gate fails. A single query slower than a graph engine beyond the noise band, and any loss to an engine on its own specialty (DuckDB on relational joins and aggregation, SQLite on single-row reads), is listed in the gate's output with its measured cause and does not block. Completion, correctness, the RAM limit and scale (gate 4 of 24-testing.md) stay hard gates.
- Unmatched cells: a query the other engine does not finish or does not support is excluded from the weighted number and listed. It is a Constellation win only if Constellation finished it with the reference result. A query Constellation does not finish or support fails the completion gate. A workload with an empty matched set for an engine is reported as "no comparison" for that engine, neither a win nor a loss, and the list says why.
- Footprint, reported: stripped library size, database size on disk and peak RAM, beside the times.

Binary size (D-SIZE): stripped shared library with all languages and formats on Windows x64. The target is 5 MiB.

## Capacity sheet for the declared 10-billion workload

Declared workload C10B: 1 billion nodes, 9 billion relationships, one label set per node drawn from 8, 16 relationship types, one random 64-bit integer key per node (declared unique, ids assigned in key order), one 10-byte string property per node, one integer property with a 32-bit range per relationship, random endpoints, bulk-loaded. Random endpoints are the worst case for compression. Every figure is arithmetic from the encodings of 04-format.md; none is measured. GB = 10^9 bytes. Inner pages add 1.25% (about 80 children per inner page at `PS` = 4,096) and are included.

| Part | Per entry, bytes | GB |
|---|---|---:|
| `KS_OUT` | 4.72: target ids `FOR` at 30 bits (3.75); source ids `DFOR` (0.25); types `FOR` at 4 bits (0.50); `rel_id`s numbered in `KS_OUT` order, so `DFOR` with a constant step, and property set constant (0); block and page overhead (0.22) | 43.0 |
| `KS_IN` | 8.97: as `KS_OUT` (4.72) plus `rel_id`s in random order, `FOR` at 34 bits (4.25) | 81.7 |
| `KS_EPROP` (one property) | 4.52: `rel_id`s `DFOR` (0.25), block and page overhead (0.22), 32-bit values with overhead (4.05) | 41.2 |
| `KS_NODE` | 0.2: label and property sets in long constant runs | 0.2 |
| `KS_LABEL` | 0.25: one label per node, node ids `DFOR` | 0.3 |
| `KS_RTYPE` | 1.59: type constant per block; sources `DFOR` at 4 bits (0.5); `rel_id`s `DFOR` at about 7 bits (0.87; median 7 and at most 9 bits per block in a simulation of these encodings on C10B, because the relationships of the other 15 types lie between two of one type in `KS_OUT` order); overhead (0.22) | 14.3 |
| `KS_NPROP`, integer key | 5.3: sorted random 64-bit values, `INT_FOR` at 41 bits per block | 5.4 |
| `KS_NPROP`, string | 14.2: `VAR` vector, 2-byte offset, 2-byte tag and length, 10 bytes | 14.4 |
| `KS_KEY` unique index (slotted) | 27.3: 13-byte number key, 8-byte node id, 6 bytes of cell and slot | 27.6 |
| Store subtotal | | 228.1 |
| Delta at twice its 1% cap | | 4.5 |
| Log (8 MiB), maintenance reserve (0.5%) | | 1.1 |
| Database file, steady state without a long reader | | 234 |
| One read-only view held across a full drain cycle | Up to the store subtotal again | 0 – 228 |

When relationships are created one by one instead of bulk-loaded, `rel_id`s follow creation order, not `KS_OUT` order. This costs about 4.25 bytes more per entry in `KS_OUT` and `KS_EPROP` (`KS_IN` pays it already), which is 77 GB more for this workload (X7c).

Bulk load of C10B from CSV on the fast path. Sorter records are normalized keys plus payload plus 4 bytes of lengths and 1 to 10 bytes of `seq` (5 bytes here: input sequences stay below 2^35). A sorter of `g` slabs counts all its workspace (10-operators.md): a run fills `(g − 2) × 65,536` bytes with records plus a 20-byte index entry per record, fan-in is `g − 2`, and the number of passes is `⌈log_(g−2)(runs)⌉`, the last one being the final merge.

| Sort | Record, bytes | GB | Runs and passes at 6 slabs | Runs and passes at 1 GiB |
|---|---:|---:|---|---|
| Node keys | 34 | 34 | 205,994 runs, 9 passes | 51 runs, 1 pass |
| Relationships by source key | 55 | 495 | 2,574,921 runs, 11 passes | 629 runs, 1 pass |
| Relationships by target key | 50 | 450 | 2,403,260 runs, 11 passes | 587 runs, 1 pass |
| Relationships in `KS_OUT` order | 45 | 405 | 2,231,598 runs, 11 passes | 545 runs, 1 pass |
| Relationships in `KS_IN` order | 41 | 369 | 2,094,269 runs, 11 passes | 512 runs, 1 pass |

- Temp written and read: each sort writes its data once per pass and reads it once per pass. With a 1 GiB sorter, 1,753 GB are written and 1,753 GB read. With 6 slabs, it is 19,215 GB each way.
- Time floor of the sorts alone, on a drive that reads 3.45 GB/s and writes 2.2 GB/s: about 22 minutes at 1 GiB, about 238 minutes at 6 slabs. Parsing, CPU and the final tree writes come on top.
- Disk over the stages: a consumed temp extent returns to the temp file's free list and is reused by the next writer, but the file itself is never truncated during the load. Its size on disk is therefore the high-water mark of the extents live at one time. The database file only grows. Run lists and extent indexes add less than 0.1 GB and are left out.

| Stage (19-import-export.md) | Live in the temp file, GB | Temp file size, GB | Database file, GB | Inputs, GB | On disk, GB |
|---|---|---:|---:|---:|---:|
| 1 Parse and stage | Node key runs 34, staged node properties 20, relationship runs by source key 495 | 549 | 0 | 305 | 854 |
| 2 Resolve node keys | Node map 34 (rewindable), properties 20, relationship runs 495 | 549 | 0 | 305 | 854 |
| 3 Resolve relationships | Node map 34, properties 20, relationships 495 falling to 450 (by target) and then 405 (`KS_OUT` order) as each merge frees its input | 549 | 0 | 305 | 854 |
| 4 Build nodes, `KS_LABEL`, `KS_OUT`, `KS_EPROP`, `KS_RTYPE` | Properties 20 falling to 0, `KS_OUT` order 405 falling to 0 while `KS_IN` order 369 is written | 549 | 152 | 305 | 1,006 |
| 5 Build `KS_IN`, publish | `KS_IN` order 369 falling to 0 | 549 | 234 | 305 | 1,088 |

- A full C10B run would need about 1,088 GB of disk at the end of stage 5. This is an estimate: the run is never made.

## Memory and spill

Not applicable to the harness. Each engine runs under the OS cap of its matrix cell, and Constellation also runs with `--memory` equal to the cap.

## Failure modes

An engine that cannot run under the cap is recorded with its smallest working cap. An engine that cannot sync every commit is recorded only in the unmatched-durability table.

## Lessons applied

36 (equal limits, all settings recorded), 19 (results independent of RAM and threads).

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X29 workload weights | An experiment is decided again only if a weight changes by more than 5 points | Weights above |
