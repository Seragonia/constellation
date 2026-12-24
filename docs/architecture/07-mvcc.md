# MVCC, conflicts, serializable mode and statement atomicity

## Responsibilities

- Give every transaction a snapshot and decide which versions it sees.
- Install versions into the delta, detect write conflicts at write time, and protect graph integrity with same-key conflicts and write-then-check rules.
- Make each statement atomic inside its transaction, and each transaction atomic.
- Validate serializable transactions at commit.
- Keep the transaction status table and remove what no reader can need.

The commit queue, the log and recovery are described in 08-log-recovery.md. Keyspace names are those of the registry in 04-format.md.

## Identifiers

| Name | Type | Meaning |
|---|---|---|
| `txn_id` | `u64` | Given at the first write of a transaction. Never reused for a version or status that a durable root or the log holds, also across crashes (08-log-recovery.md, Sequences) |
| `stmt_seq` | `u32` | Statement counter inside a transaction, from 1 to 2^32 − 2. Every version carries the `stmt_seq` that wrote it, so a statement sees the state as of its own start |
| `csn` | `u64` | Commit sequence number, assigned in the commit queue. `published_csn` is the newest commit visible to new snapshots |
| `S` | `u64` | A snapshot: the value of `published_csn` when the transaction (or, for autocommit, the statement) began |
| view | object | The roots of `meta`, the delta and the tree directory at one buffer epoch |

Among non-aborted versions, `txn_id` order equals install order on any one key: a transaction gets its id after its snapshot, and can install over a version only if that version committed at or before its snapshot. This is why the version suffix `(~txn_id, ~stmt_seq)` sorts versions newest first. `txn_suffix` encodes that suffix, and `txn_status_key` and `txn_status_row` encode the `KS_STATUS` key and row. The commit leader and recovery call them, so no other layer repeats either layout. Entries of aborted transactions may be anywhere in a key's group.

## Transaction kinds

- Read-only: declared at `BEGIN READ ONLY`, or an autocommit statement the binder proves free of writes. It holds one view for its whole life and never gets a `txn_id`.
- A read-write transaction holds its snapshot `S` in the snapshot table so that the merge horizon stays at or below `S`. It uses the current view and sees its own versions. A concurrent rebuild can pin its view before its first write.
- Isolation is snapshot isolation by default. `BEGIN … ISOLATION LEVEL SERIALIZABLE` (or the database option `require_serializable`) selects commit-time validation for that transaction.

## Data structures

| Table | Entry | Entries | Lock |
|---|---|---|---|
| Transaction table | At most 1,152 bytes: `txn_id`, `nonce`, `V`, `csn`, the account, the redo stream, `txn_log_bytes`, registration value `reg` (index builds), the 8 sequences it took values from last, the trees to publish, the read-range slab. `S`, `stmt_seq`, the catalog version, the state and the flags are in the snapshot-table entry. `txn_log_bytes` is compared with the database's `BATCH_PAYLOAD_MAX`, which `txn_mgr` takes at open | `txn_max = clamp(arena_bytes / 524,288, 16, 1,024)` | Snapshot-table mutex, rank 9 |
| Snapshot table | 64 bytes holding `S`, catalog version, `stmt_seq`, a pinned view if present, a transaction-table entry for read-write transactions, the id of a status lookup that missed under a guard, state and flags. Every transaction takes one | `txn_max + statements_max` | Same mutex |
| Views | 256 bytes: epoch, roots, reference count, frozen flag | `views_max = txn_max + statements_max + 2 + 4`: one per snapshot-table entry, the current view, one being published, so a publication never waits for a slot, and one per durable pin of the root (`FMT_DURABLE_PINS`), held by ckpt | Same mutex for pin and unpin; replacement under the exclusive freeze gate |
| Status cache | 32 bytes, checked by `static_assert`: `txn_id u64`, `csn u64`, sequence lock `u32`, 12 bytes pad | `clamp(arena_bytes / 262,144, 256, 65,536)`, direct-mapped | Per-entry sequence lock |
| Key guards | 4 bytes each: one latch word | 1,024, indexed by SipHash of the guard key: the logical key, except that `KS_NODE(g, v)`, `KS_LABEL(g, L, v)`, `KS_RTYPE(g, t, v, …)`, `KS_OUT(g, v, …)` and `KS_IN(g, v, …)` use the endpoint prefix `(g, v)` | Rank 1 (09-scheduler.md); several guards are taken in ascending index, a repeated index once |

All are `ACC_FIXED`. A `BEGIN` that finds the transaction table full waits, holding nothing, and returns `CN_ERR_BUSY` once `busy_timeout_ms` has passed (0 means 30,000 ms, `UINT32_MAX` means no limit; 20-c-api.md).

`BEGIN` of a read-write transaction also waits, holding nothing and cancellable, while a checkpoint is in C1 and more than `CKPT_DIRTY_MAX = 256` pages of the database are dirty (08-log-recovery.md). Read-only transactions, transactions already begun and the next transaction of a statement that commits as it goes (`TXN_CONTINUES`, below) never wait for it. This keeps the writes that commits wait for during C2 to C8 bounded, at the cost of new writers waiting while the cleaner catches up. System transactions (`txn_system_begin`) and a checkpoint-path commit that a checkpoint is serving never wait for it. The throttle is ckpt's bit of `begin_gate` (below): the checkpoint sets it when C1 starts with more than `CKPT_DIRTY_MAX` dirty pages, and clears it when C1 ends. After a halt the bit stays set with the halt's status, so every waiter and every later writer gets that status from `BEGIN`. Each change wakes every waiter. A waiter registers on the word before reading it.

Both waits of `BEGIN` read one word of the transaction manager, `begin_gate`: `store` sets its bit while the delta is above `2 × delta_cap` and a drain can shrink it, and sets the status `CN_ERR_DISK_FULL` after a failed drain step; `ckpt` sets its bit while C1 runs with more than `CKPT_DIRTY_MAX` dirty pages of this database. Each of them clears its bit when its work ends or fails, except after a halt, and wakes the waiters. `txn_begin` runs on the host thread, holding nothing, and parks on the word, rechecking the connection's cancel flag and the `busy_timeout_ms` deadline at least every millisecond. The time a bit holds the writer does not count toward `busy_timeout_ms`: each bit stays set only while the drain or the cleaner works, and both end on their own, so a writer alone on its database never gets `CN_ERR_BUSY` from them; the deadline counts only the waits for other transactions (a full table, a transaction account). A statement that commits as it goes (a load's commit points) begins its next transaction with `TXN_CONTINUES`, which no bit holds: it runs on a worker, and the drain or the cleaner it would wait for may need that worker.

A transaction is found by id through an open-addressing index of at least `2 × (txn_max + 1)` slots, a power of two, under the snapshot-table mutex; the status cache is direct-mapped and never holds active ids, since an evicted active id would read as aborted. The read ranges of a serializable transaction stay in one slab of its account and never reach a temp stream. One task at a time appends to a transaction's redo stream: `exec` runs a statement's write operators in one task.

## Views

- There is one current view object. Its roots change in place as trees change, and every tree operation reads the roots from the object under the shared freeze gate.
- A publication (checkpoint freeze or drain step) happens under the exclusive gate: the current object is marked frozen and stays as it is, and a new current object is created with the same roots and the next epoch. Pages reachable from a frozen view are never modified again.
- A read-only transaction takes a reference on the object that is current when it starts and uses that object until it ends, whether or not it gets frozen in the meantime. While the object is current, the reader sees later in-place changes, which the visibility rule hides. Once it is frozen, the reader reads immutable pages. A scan opened before the freeze does so from its next re-seek on (05-tree.md).
- A page freed in epoch `e` is released only when no referenced view has an epoch below `e` (05-tree.md). A cursor that saved a reference to a page that has since been copied re-validates it on resume and re-seeks.
- Readers of a frozen view resolve transaction status through the status cache and, on a miss, through the `meta` tree of their own view. Status entries that are later removed from the current `meta` are still in theirs.

## Visibility

A delta entry with suffix `(T, q)` is visible to reader `R` (snapshot `S`, own id `T_R`, current statement `q_R`) when:

1. `T == T_R`: `q ≤ q_R`. Clause-level visibility inside one statement is enforced by the plan's Eager barriers (10-operators.md).
2. `T ≠ T_R`: the status of `T` is `COMMITTED(csn)` with `csn ≤ S`, not `OUTCOME_ONLY`.
3. Dictionary keyspaces (`DICT` in the registry): any committed entry is visible, whatever `S` is. Their entries are never changed or deleted.
4. Otherwise not visible.

Status lookup order: transaction table (active or committing), status cache, `KS_STATUS` of the reader's view. An id found nowhere is aborted. A status read that fails returns its error, which fails the statement or the step that asked; it is never taken for "found nowhere". An `OUTCOME_ONLY` entry counts as aborted for visibility, install, group checks, drain and trim: replay wrote that transaction's changes again under a fresh id. A commit inserts its `KS_STATUS` entry before its log write and leaves the transaction table only at publication, in one critical section with the advance of `published_csn`. The status tree is never read while a page of another tree is latched: the reader copies the ids, releases the page, resolves them, and re-reads.

Base trees hold no version data. The tree directory in the reader's view selects the base for its snapshot.

## Dense writes

A property assignment or a detach whose input is one node scan or seek collects its nodes first, in any order but each once, and changes nothing until it has all of them. SET items over the current row run in item order. From 256 nodes on, the writer can replace whole trees instead of installing versions:

- An arithmetic transform of a numeric property on itself rewrites the leaves of the property's tree that hold selected nodes, and shares the other leaves when few are touched.
- Any other assignment to at least 10% of the nodes rebuilds the property's tree, and the node tree when nodes gain or lose the property.
- A detach rebuilds the node, label, key, relationship and property trees of the graph.

Rows that stay keep their large values by reference. The statement installs ordinary versions instead when a row that a transform or a detach would drop or merge with the delta holds a large value, when it selects too few nodes, when an index or a constraint of the graph does not allow the rebuild, or when it gets no workspace or no maintenance claim.

The writer claims the graph against maintenance. Each changed range merges its base with the visible delta rows, including those of earlier statements of this transaction. The transaction then reads its staged roots without the delta versions folded into them, and its later versions stay visible above those roots. Read-only transactions keep the tree directory and the delta of their view.

The writer's snapshot must cover the latest data commit, at staging and again at installation. A commit that only interns names does not count. An autocommit rebuild also requires that no other read-write transaction is open, and it holds new read-write starts from staging until publication or abandonment. A held start waits like one that finds the transaction table full, with the same cancellation and busy timeout.

A rebuild in an explicit transaction allows other explicit transactions to start and to read until they end. If one of them takes a `txn_id` before the installation, the rebuild fails with `CN_ERR_CONFLICT`. If the installation comes first, it pins the view of each of them, and their first writing statement returns `CN_ERR_CONFLICT`, so they need a new transaction. After a conflict at the commit of a rebuild, the connection's next read-write attempt installs ordinary versions (`TXN_EDIT_ONLY`).

During the installation the leader holds all new starts, advances the page epoch and freezes the current view, then trims the folded ranges and updates the tree directory. A reader that raced the freeze looks its directory row up again in its frozen view. Replaced pages go to `KS_FREED` or are retired with their generation, and shared leaves stay allocated.

The data commit takes the checkpoint path, so one durable root covers the staging owner, the tree references, the freed pages, the status and the counts. When the installation or its checkpoint fails, writes halt and every later transaction reads the view frozen before the installation, so no reader meets a part of it; the reopen decides its outcome. Writes halt the same way when a publication of new trees fails after the first of them is installed; before that one it fails alone. A rollback before the installation reclaims the staged runs by owner. After a crash before the publication, the reclaim of unpublished owners frees them.

## Installing a version

A logical key's versions can span several leaves, so one leaf latch does not protect the decision. Every install of a versioned key runs under that key's guard:

0. Append the change to the redo list (`txn_redo_append`), with no latch and no guard held. If the append fails, whatever its status, nothing was installed, the statement fails and its transaction becomes abort-only: a temp stream that failed an extent write or found the space full refuses every later call, so the commit leader could not read the list back. So no version is installed without its record. If a later step fails or conflicts, the statement fails and its transaction becomes abort-only, so the record never reaches the log.
1. Take the guard of the key's guard key exclusively (`txn_key_guard`). It is a latch: it is released before any wait for I/O or status, and the step then restarts. A restart repeats steps 1 to 4 with the record of step 0, which is never appended again. A group check keeps its position instead: after the wait it retakes the guard and resumes after the last key it checked. The caller's own entry stays installed in the meantime, so a writer that installs in the gap meets it, and a hub of any size is checked in a bounded number of passes per key.
2. Walk the key's delta entries from the newest, across leaves, one shared leaf latch at a time (`bt_group_next`). Skip entries of aborted transactions, including `OUTCOME_ONLY` ones. Stop at the first other entry `H`.
3. If `H` belongs to another transaction that is active or committing: `CN_ERR_CONFLICT`. If `H` is committed with `csn > S`: `CN_ERR_CONFLICT`. If `H` is the caller's own with the same `stmt_seq`: replace its value in place (for a `MERGE_SUM` key, add the increment). Otherwise insert a new entry with suffix `(T_R, q_R)` through `bt_put`.
4. If the key has no delta entry, there is no conflict: whatever the base holds was committed at or before every active snapshot.
5. Release the guard.

`txn` owns steps 2 to 4 (`txn_install`, under guards the caller holds, inside the caller's edit) and the group check (`txn_group_check`, a walk that resumes). `store` orders the guards, edits and redo appends. Steps 1 to 5 with the free flush are one edit (05-tree.md). When the installed value is a new large value, `bt_meta_publish` of its staging owner ends the same edit. A conflict in step 3 changes nothing and publishes nothing, and the rollback reclaims the owner.

`MERGE_SUM` keys take no guard and walk no group: the install is one `bt_put` with `BT_PUT_ADD` on the key with the suffix `(T_R, 0)`, which creates the entry at zero or adds to it. Every transaction adds its own entry, so writers of one counter never take turns, and it keeps one running entry per key, as replay writes it, so a read of the counter walks one entry per undrained transaction, never one per statement. A group check ("all versions of a key prefix", used by the rules below) walks the prefix's entries the same way under the guard of the prefix. A relationship insert `(a)-[t]->(b)` takes the endpoint guards of `a` and `b` in ascending index, installs its `KS_OUT` and `KS_IN` entries and runs its end checks while holding both; a node delete takes the endpoint guard of `v` for its tombstone and its adjacency scan. Both sides of every adjacency rule therefore hold the same guard, whatever the hash of the full keys. Inserts next to one hub take turns on its guard and never conflict with each other.

The conflict error is retryable and names the keyspace and the other transaction. The engine never retries on its own after rows were returned. A false conflict (the other writer later aborts) is allowed. Aborted entries are removed by the trim (05-tree.md), also under the guard.

Assignments of numbers to an existing numeric property of distinct nodes install in batches of up to 64 rows, in key order. The value must be a constant, a column, a property of the target, or one arithmetic operation on these, and every value passes the property check. Two ordered walks first check that the nodes and their properties are visible, seeking again at gaps in the node ids; for one arithmetic operation of the target property with a numeric constant, the values come from the property walk. The redo records of the batch are appended before its first install.

If the snapshot equals `published_csn` and no other transaction has a `txn_id`, the batch keeps new writers from registering instead of taking key guards. It checks both under the manager mutex, after taking the registration latch. Otherwise it takes the guards of all its keys, sorted, and one delta cursor checks the keys for conflicts: under those guards, a lower bound past several keys of equal width proves that they have no delta entry. An install merges into the leaf the sorted rows that fit in place. Replacements, splits and copies take the ordinary path of an edit, and after a split or a wait the batch goes on at the first key left. Returned rows keep the input order. Repeated targets, and assignments that depend on earlier writes, install one by one in statement order.

The status of the transaction hides the whole batch on rollback. The id of the last rolled-back writer is cached, so its versions are skipped without a status lookup. A writer that is alone may overwrite an inline version of that rolled-back transaction, when the logical key and the value length are the same and the new key stays in the same place of the leaf.

A detach walks the relationships of a node in key order, outgoing then incoming. The outgoing walk reads the property set with the relationship and stops a run before one that has properties. The incoming walk looks up the property set of each relationship, unless the graph has no relationship properties. When no index or key covers relationships, a run of relationships of one type without properties is deleted as a batch: one sorted batch per tree, and one change of each count. The next walk goes on after the last key of the run. A `DETACH DELETE` of one column can collect the relationships without properties of up to 32 nodes, remove duplicates in outgoing key order and sort them for each tree. When it collected all of them, and the nodes have the same label set and property set, the index entries of the nodes are deleted first, then one ordered batch of tombstones per tree and one change of each count. Each node still gets both conflict checks. Otherwise the nodes are deleted one by one.

## Conflict rules

Every element has a record key whose value carries its property set: `KS_NODE` for a node, `KS_OUT` for a relationship. Adding the first value of a property or removing its last one changes the property set and therefore writes the record key. This turns most cross-key cases into same-key conflicts.

| Operation | Writes (each an install as above) | Then checks, all versions, under the group's guard | Conflict when |
|---|---|---|---|
| Set a property value (property already in the set) | `KS_NPROP` or `KS_EPROP` key; `KS_KEY` entries of covering indexes; and the element's record key, unchanged, when the property key is named by any index, constraint, full-text or vector definition of the graph, for any label or type | — | Same-key rule only. The record key is the common owner key: a label or type change that brings the element into or out of an index's coverage writes the same key, so the two conflict whichever installs first |
| Add or remove a property, change labels | The record key with the new set, plus the property key; for a label change, the `KS_LABEL` entries of the labels added (put) and removed (tombstone) | For a label change that drops a label an endpoint rule names: `KS_OUT(v, t)` when the rule names it at the source, `KS_IN(v, t)` at the target, `t` the rule's type | A relationship there written by another active transaction or committed after `S` (conflict). At statement end, a relationship there visible to the writer while the node lacks the label is a constraint error (D-FK-END) |
| Delete node `v` | Tombstones on `KS_NODE(v)`, on every `KS_LABEL(L, v)` of its label set, on every `KS_NPROP(p, v)` of its property set, on its `KS_KEY`, `KS_USERID`, `KS_PMETA` and index entries | `KS_OUT(v, *)` and `KS_IN(v, *)` | A relationship entry by another active transaction, or committed after `S` |
| Delete a relationship | Tombstones on `KS_OUT`, `KS_IN`, every `KS_EPROP(p, rel_id)` of its property set, its `KS_KEY`, `KS_USERID` and index entries, its `KS_RTYPE(type, src, rel_id)` | — | Same-key rule only |
| Add, change or remove a Gremlin multi-property value or meta-property (`KS_PMETA`) | The `KS_PMETA` key, and the owner's record key unchanged | — | Same-key rule only. A delete of the owner tombstones the record key, so a meta-property absent from the deleter's snapshot conflicts on that key in both commit orders and never survives its owner |
| Create relationship `(a)-[t]->(b)` | `KS_OUT` and `KS_IN` entries with a fresh `rel_id` from the graph's relationship-id sequence, and `KS_RTYPE(t, a, rel_id)` | `KS_NODE(a)`, `KS_NODE(b)` | An end node not visible to the writer, or with a tombstone by an active transaction or one committed after `S`; for a type with endpoint-label rules, also a version of the end node's record by another active transaction or committed after `S` whose label set differs from the writer's view; the check compares label set ids under the guard and decodes no set, so a difference that keeps the rule conflicts too. At statement end, a relationship it created that is still visible, with end label sets that break a rule, is a constraint error (D-FK-END). A record version that changes only the property set is no conflict: it cannot break a label rule, and a label change checks the adjacency itself (row above), so the pair is caught whichever writes first |
| Insert or change a unique key | `KS_KEY` entry for the new value | The `KS_KEY` group of that value; for a cut key, every entry with the same 400 bytes and hash | Another element holds the value in a version that is active, or committed and not deleted as of now. A cut-key candidate that is active or committed after `S` conflicts on the 400 bytes and the hash alone, since its owner's property cannot be read at `S`; only candidates visible at `S` are compared with their full value |
| Set or change a user id (`@id`) | The `KS_USERID` entry `(kind, id component[, disambiguator])` whose value is the element, and a tombstone on the old one | The group of that component; for a cut key, the 400 bytes and the hash | Another element holds the id in a version that is active or committed after `S` (conflict). A holder visible to the writer, compared by its full id when the key is cut, is a constraint error |
| Insert or update a row with a foreign key | The row's `KS_FKEY` entry `(fk, referenced key components, child)`; none if a component is null | The parent's `KS_KEY` group of the referenced value | The parent key deleted by an active transaction or one committed after `S`. A parent absent for the writer is a constraint error at statement end (`NO ACTION`, D-FK-END) |
| Delete or re-key a parent row | Tombstone on its `KS_KEY` entry | The `KS_FKEY` group `(fk, old key components)` | A child entry by another active transaction or committed after `S` (conflict). A child visible to the writer at statement end without a visible parent is a constraint error (`NO ACTION`, D-FK-END) |
| Any write into LPG graph or RDF dataset `G` | The data keys | The graph's `KS_CATALOG` entry, walked with no key guard, so writers of one graph never take turns on it | A version of the entry by another active transaction or committed after `S` (the graph was dropped, cleared, bulk-loaded or re-created). A replacement that installs after the walk finds the write in the old instance and fails |
| Insert a quad into named graph `g` | The three (or four) order entries; the `KS_GRAPHS(g)` entry if `g` is not yet listed or is `DROPPED`, with generation newest + 1 as `CREATE GRAPH` writes | `KS_GRAPHS(g)` | Any version by another active transaction or committed after `S`. A drop is such a version: it writes `DROPPED` with the same generation, never a tombstone |
| `CREATE GRAPH g`, `DROP GRAPH g`, `CLEAR GRAPH g` | `KS_GRAPHS(g)`: `CREATE` writes the newest generation + 1 (a dropped entry keeps its generation, so re-create always moves on), `DROP` writes `DROPPED` with the same generation, `CLEAR` keeps it; for `DROP` and `CLEAR`, tombstones on the graph's quads | The quad range of `g` | A quad entry of `g` by another active transaction or committed after `S` |
| Drop, clear, re-create or fast-load a whole graph or dataset | The graph's `KS_CATALOG` entry, pointing to a new graph instance | After the entry is installed: the old instance's ranges of `KS_NODE`, `KS_NPROP`, `KS_OUT`, `KS_EPROP`, `KS_PMETA`, `KS_SPOG` and `KS_GRAPHS`, one of which every write leaves a version in, walked leaf by leaf under shared leaf latches and resumed after the last key checked when a read waits | Any entry by another active transaction or committed after `S` |

- Each rule writes its own key first, then reads the other side under that side's guard and leaf latches. Take two racing transactions `X` and `Y` of one row. If `X`'s check missed `Y`'s write, then `X.check < Y.write` in that key's latch order. If `Y`'s check missed `X`'s write, then `Y.check < X.write`. With each side's write before its own check, this gives `X.write < X.check < Y.write < Y.check < X.write`, which is a cycle. So at least one side sees the other. Both may see each other and both abort. Tests assert that at most one commits and that non-conflicting writers proceed.
- A plain `DELETE` of a node with visible relationships is not decided here, because openCypher requires that check at the end of the statement (see below). `DETACH DELETE` first deletes every visible relationship of the node.
- Two transactions that each add a different new property to the same node conflict on the record key. This false conflict is accepted and retryable.
- Every cross-key rule of the engine is a row of the conflict table.

## Dictionary interning

Names (labels, relationship types, property keys, label sets, property sets), RDF terms and full-text terms map to ids through dictionary keyspaces. A statement interns the entries it needs before it writes data that uses the ids:

1. Look the entry up at the latest committed state. If it is found, use its id.
2. Missing entries are written by a system transaction of their own (new ids from the sequence, both directions of the mapping), committed through the ordinary queue. `store` queues the request and returns. The statement's operator arms its wait descriptor on the ticket's word, returns `CN_WAIT` with its position kept (10-operators.md), and is woken by the acknowledgement. System transactions run one at a time as a scheduler task, in one transaction-table entry kept for them and the `ACC_RES_SYSTXN` account, so they need no free table entry and no grant even when every ordinary slot is in use. Taking an id never waits (08-log-recovery.md, Sequences). Each system transaction starts after the previous one has published, takes every entry queued at its start, looks each up again at the latest committed state and writes only the missing ones, so it never conflicts with another interning. Its task slot is kept like its table entry, so a full task table never refuses it. `txn` keeps the reserved table entry and the account (`txn_system_begin`, `txn_system_end`). `store` keeps the task slot and the request tickets, runs the interning task and commits through the commit function that `ckpt` registers at open (`txn_env.commit`).
3. The user's statement continues only after the system transaction is acknowledged. At `N = 1`, the one worker runs the system transaction's task and the commit leader while the statement is parked, because the statement waits by yielding, never inside its turn.

An id therefore enters user data only when its dictionary entry is committed, and one entry has one id. Entries interned for a statement that later rolls back stay. They are harmless, and `cn_check` reports them as unused.

## Graph instances

A graph or dataset name maps, through its versioned `KS_CATALOG` entry, to a graph instance id, the `graph` component of every data key. `DROP`, `CLEAR`, re-creation and the bulk loader's fast path give the name a new instance id in a new version of the entry. A reader resolves the name at its snapshot, so it sees either the old instance with all its data or the new one, never a mixture; this holds for read-write transactions too, because base trees are per instance. Data of an instance that no snapshot can resolve any more is purged by a background task (05-tree.md).

## Index and constraint builds

Creating a declared index, a uniqueness or key constraint, a full-text index or a vector index over existing data:

1. Rewrite the graph's `KS_CATALOG` entry with the body it has. Every write into the graph checks that entry after it installed its data keys, so from here on a write of any other transaction, whenever it began, fails with `CN_ERR_CONFLICT` until the build ends, and after the build's commit so does a write of a transaction whose snapshot is older. A second build, a `DROP`, a `CLEAR`, a re-creation and a fast-path load write the same entry and conflict the same way.
2. `txn_build_settle`: take a registration value `mark` from the snapshot table's counter, wait, cancellable, until every other read-write transaction with `reg < mark` has ended, then move the build's snapshot and catalog version to the latest publication. A write that passed its check before step 1 belongs to a transaction that registered before `mark`, so its rows are committed and visible to the scan, or rolled back.
3. Scan the trees at that snapshot, sort externally and bulk-build the object's trees. No other transaction can commit a write into the graph in between, so the object is exact for the current data.
4. Commit the object's catalog entry with a checkpoint commit. A transaction that begins after it reads the entry and maintains the object; one that began before it conflicts on its first write.

Readers never wait. A build runs only as an autocommit statement: inside an explicit transaction it fails with `CN_ERR_SEMANTIC` before step 1. Nothing about a build is durable before step 4. A build over no rows publishes no tree, and the first covered write makes the object's entries.

A failed or cancelled build rolls back its version of the graph's entry and reclaims its staging owner. A uniqueness build that finds a duplicate fails the same way. The builder allocates its pages as staged runs under a staging owner (05-tree.md rule 10), and the checkpoint commit of step 4 publishes that owner in the edit that adds the object's `KS_TREEDIR` entries. After a crash before step 4 there is no catalog entry, and the reclaim task frees the build's staged runs after the next open. The same `CREATE` can run at once.

## Statement atomicity

- A statement that fails after its first write makes its transaction abort-only (DuckDB's rule). A statement has written once it has called `txn_redo_append`, whether or not the append or the install that followed succeeded. Every later statement of the transaction returns `CN_ERR_TXN_ABORTED`, and `COMMIT` rolls it back and returns that error. None of its versions is visible to anyone, since its transaction never commits. Marking it abort-only reads nothing, writes nothing and allocates nothing.
- A failed statement that wrote nothing leaves the transaction as it was. An autocommit statement that fails rolls its transaction back.
- There are no savepoints.
- Rollback sets the transaction-table entry to `ABORTED` and removes it. An id absent from the table and from `KS_STATUS` is aborted. Its versions are removed by the trim (05-tree.md). Once the engine has halted, a transaction whose commit ended `CN_COMMIT_UNKNOWN` or failed after `txn_committing` leaves the table through `txn_abandon` without being published; its `KS_STATUS` row stays, and recovery decides its outcome from the log.
- The rows of a writing statement are released to the caller only after the statement has finished all its writes and its end-of-statement checks. They are held in a spillable result spool. In autocommit mode the commit also completes first, and if it fails, the caller gets the error and no row.
- A read-only statement streams. A runtime error can arrive after earlier rows were delivered, and it has no effect to undo.
- Writes always run to completion, whatever follows them in the statement (`LIMIT 0`, a filter, an aggregate).

`exec` runs the end-of-statement checks as the statement's last stage, before `txn_stmt_end` (10-operators.md), in this order. First comes the deferred relationship check for deleted nodes: every node that the statement deleted without `DETACH` is read from the statement's spillable deleted-node list, and its `KS_OUT` and `KS_IN` ranges must hold no entry visible to the transaction, or else the statement fails with `ConstraintVerificationFailed`/`DeleteConnectedNode`. Next come the declared constraints deferred to statement end (`store_stmt_check`): every foreign-key group the statement touched must have, for each visible child, a visible parent holding its tuple, and every relationship of a ruled type it created and every node it dropped a ruled label from is checked against the endpoint rules. Last comes the release of the statement's temp state.

## Merge horizon

- `M = min(published_csn, min S over read-write transactions)`, read at each drain step's freeze (05-tree.md). A drain splice edit reserves `2 × op(base) + 3 × op(meta) + (6 + ⌈f / 79⌉) × (2 × h_meta + 2 + 2 × sm_height)` pages before its first change, `f` being the pages and large values it frees (one splice counted twice, the `KS_TREEDIR` and `KS_DRAIN` puts and the publication, and their free flushes), `op(t)` being `bt_op_pages` of tree `t` (05-tree.md, Edits), so no drain fails inside its splice for space. A drain folds only versions with `csn ≤ M`, so every version a read-write transaction could conflict with (committed after its `S`) is still in the delta, and everything the base absorbed was visible to it.
- A read-only reader does not hold back `M`. It costs disk: pages freed since its view's epoch stay allocated. `cn_memory_stats` reports the bytes held by the oldest view and its age.
- A publication never waits for a view slot. No reader is ever ended unless the host set `max_snapshot_age_ms`, in which case the reader's next call returns `CN_ERR_SNAPSHOT_EXPIRED`.
- A long read-write transaction holds back `M`. The delta then grows past `2 × delta_cap`; once a drain pass finds nothing foldable at or below `M`, new write transactions begin without waiting (05-tree.md, Drain), and every transaction, the long one included, continues within the disk limit. `cn_memory_stats` gives the age of the oldest transaction (`oldest_txn_age_ms`). `max_txn_age_ms` (default off) aborts it.

## Serializable transactions

- The transaction records every key range that decided a result, empty ones included, as `[low, high)` over logical keys. A logical key begins with its keyspace tag, so one list covers every tree. The merged iterator of `store` is the one reader of a versioned tree for a statement, and it records when it closes or moves to another range: the whole range when it reached the end, else the range up to the last key it gave. A scan, a seek, an expansion, an index probe, an existence or constraint check and an exact count are all covered that way, and so is a leaf passed over by its zone map, which lies inside the range.
- Three reads are not recorded. The catalog cache answers without an iterator, so validation always scans the whole of `KS_CATALOG`. Histograms and `store_stat_estimate` choose a plan or a size and never an answer. A dictionary hit is a name or a term whose id never changes.
- `txn_read_all` marks a read that no range tells: a dictionary miss and a walk of a dictionary keyspace. The transaction then fails if any other one, system transactions aside, commits between `S` and `C`.
- Every committed logical change is a delta version: data, catalog entries, index entries, statistics. A fast-path bulk load and an index publication change the graph's or the index's catalog entry, which every statement that used the graph or the index has in its read set. Nothing reaches a base tree without such a version, and the delta keeps every version with `csn > M`, so the evidence a validator needs is retained while any validator with `S ≤` that `csn` is active.
- The ranges stay in 1 slab, 511 of them, each end cut to 63 bytes: a cut low end moves down and a cut high end moves up. A range that touches the last one recorded joins it. When the slab is full the ranges are sorted and joined, and those whose low ends share the most leading bytes become one covering range, until half of the slab is free. A range is widened and never dropped, so a long read costs false conflicts near what it read and no temp space.
- Validation has two parts. `txn_mgr` keeps `write_csn`, the newest `csn` given to a transaction other than a system one, set when the commit leader gives it (`txn_committing`); system transactions only intern names, which change no answer a reader got. Before entering the queue (`txn_commit_prepare`): capture `V = published_csn` first, pass if `write_csn` is at most `S`, else scan every read range in the delta for versions written by another transaction that committed with `csn` in `(S, V]`. In the queue (`txn_validate_final`, which the log path (P3) and the checkpoint path call alike, before the entry gets `C`): pass if `write_csn` is at most `V`, else scan the ranges again for versions of transactions with `csn` in `(V, C)`, published or `COMMITTING` with a smaller assigned `csn`. Every version of every key in the range is examined, not only the newest. One hit fails with `CN_ERR_SERIALIZATION`. Deletes and re-inserts of the same value count.
- Example: two serializable transactions each count two people on call and take their own one off call; the second to commit fails, and one person stays on call. The same holds when both find no `Ghost` node and create one. Two that read and change different people both commit.
- `CN_OPEN_REQUIRE_SERIALIZABLE` (`require_serializable`) makes `txn_begin` and `txn_begin_task` give every read-write transaction `TXN_SERIALIZABLE`, explicit and autocommit alike, unless the caller passed `TXN_SNAPSHOT`, which only an algorithm job does. A `COPY` runs in its connection's transaction and records what it reads like any statement. A system transaction, which only interns names, stays at snapshot isolation.
- Serializable entries are validated and assigned their `csn` one at a time, in queue order.
- Guarantee: every committed serializable transaction read values that were still current at its commit point. If every read-write transaction is serializable (`require_serializable`, and no algorithm job wrote), the history is serializable in `csn` order, with each read-only transaction placed at its snapshot. With mixed levels the guarantee is weaker (D-SERIAL): a serializable transaction that reads `x = 0` and writes `y = 1` and a snapshot transaction that reads `y = 0` and writes `x = 1` can both commit, with no serial order; snapshot transactions can also write-skew among themselves. The API documentation states this history.
- Proof sketch: a validated transaction `T` with commit number `C` saw no change to anything it read between `S` and `C` by any transaction ordered before it. So its reads equal what it would have read just before `C`. Ordering read-write transactions by `C` and read-only ones at their `S` gives a serial history with the same reads and writes. The proof needs complete read ranges, every change being a delta version, the same order for validation and publication, and all writes installed before entering the queue.

## Writes of an algorithm job

- A job computes from the image of its submission commit, at the pin's `csn` `P` (17-algorithms.md). Its transactions begin later, at snapshots `S > P`, so a validation between `S` and `C` could not tell whether the input is still current. They therefore begin with `TXN_SNAPSHOT` at every isolation setting, record no read range and never fail with `CN_ERR_SERIALIZATION`, whatever other transactions and other jobs commit meanwhile.
- What a job writes is the exact result for the graph at `P`. It does not take in any change committed after `P`, and the job does not report that there was one. With `require_serializable`, a history with a job is sure to be serializable only when no transaction that committed between `P` and the job's last commit changed what the algorithm reads.
- Example: a `PROPERTY` job of `wcc` is submitted at `P`, a transaction then joins two components after it read that no node has a component id, and the job commits. The transaction comes before the job, whose ids it did not see, and also after it, because the job did not see the new relationship: no serial order exists.
- Each transaction of a job is atomic: the output rows or property values since the last checkpoint, the saved state and the job's row commit together. A job commits several of them, so a reader can see the values of the first batches before the job is `DONE`, and they stay when the job later fails, is cancelled or is dropped. An application that needs all or nothing reads the property once the job is `DONE`.
- Its property writes follow the conflict table like those of any snapshot transaction. A value another transaction committed before `S` is overwritten. A write of the same key, or a delete of the node, by a transaction that is active or committed after `S` ends the job `FAILED`, and so does a node deleted between `P` and `S`.
- Other transactions see a job's writes as any other commit: a serializable transaction that read a key the job writes fails its validation.
- The row of a job that ends says so. If the transaction that records the end cannot begin or commit, the job tries it again every 100 ms until it commits; after a halt or a close, the next open starts or fails the job. Its pin is dropped in that same transaction. A transaction that rolls back takes its pin changes with it, and the open drops a pin that no `KS_JOB` row names.

## MERGE and snapshot isolation

Under snapshot isolation without a uniqueness constraint, two concurrent `MERGE` statements can both create the same pattern. With a uniqueness constraint, the `KS_KEY` rule makes one of them conflict. Under serializable isolation, one of them fails validation. See D-MERGEDUP.

## Status retention

A `KS_STATUS` entry is removable when all hold:

- No version in the delta is of its transaction. A walk of the whole delta (`txn_delta_walk_step`, 4,096 entries a step) finds the smallest transaction id among its entries and the transactions active when it began. An id is taken and registered in one hold, so what is installed behind the walk has a greater id. A walk that fails or is abandoned sets nothing.
- Its `csn` is older than the outcome window, and no unclean open holds the floor (08-log-recovery.md).
- The removal happens in an epoch later than every referenced frozen view, which is always the case, so those views keep the entry in their own `meta`.

The maintenance task removes them after each release pass and its sweep of staging owners (05-tree.md): it reads the first rows of `KS_STATUS` in id order, raises `outcome_floor_txn` past the ones to remove, then deletes at most 16 in one edit, and goes on until none is removable. It walks the delta only when the oldest row is past the window and the last walk does not already cover it, and not again before a drain has folded something. A crash between two edits leaves the remaining rows to the next open. A row removed after the last checkpoint is back after a crash, with the floor of that checkpoint below it.

## Interface

```c
/* txn.h — layer 7. */
struct txn;
struct txn_mgr;
struct ckpt;

enum : uint32_t {
    TXN_GUARDS = 1024,
    TXN_SEQ_RECENT = 8,
    TXN_STMT_MAX = UINT32_MAX - 1,
    TXN_RANGE_KEY = 63,        /* bytes a read range keeps of each end; a cut only widens it */
    TXN_STATUS_KEY_BYTES = 10, /* KS_STATUS key: tag, txn id */
    /* txn_begin flags */
    TXN_READ_ONLY = 1u << 0,
    TXN_SERIALIZABLE = 1u << 1,
    TXN_AUTOCOMMIT = 1u << 2,
    TXN_EDIT_ONLY = 1u << 3,
    TXN_CONTINUES = 1u << 4, /* the next transaction of a statement that commits as it goes: no begin gate holds it */
    TXN_SNAPSHOT = 1u << 5,  /* snapshot isolation under require_serializable too: an algorithm job's */
    /* begin_gate bits */
    TXN_GATE_DELTA = 1u << 0,
    TXN_GATE_CKPT = 1u << 1,
};

enum txn_state : uint8_t { TXN_ACTIVE = 1, TXN_COMMITTING, TXN_COMMITTED, TXN_ABORTED };
/* What a group check refuses besides a version another transaction wrote and the caller cannot see (CN_ERR_CONFLICT):
 * TXN_CHECK_EMPTY also refuses a live entry the caller sees (CN_ERR_CONSTRAINT). */
enum txn_check : uint8_t { TXN_CHECK_OTHERS, TXN_CHECK_EMPTY };

/* An OUTCOME_ONLY row reads as TXN_ABORTED. csn is set for COMMITTING and COMMITTED. */
struct txn_status {
    uint64_t csn;
    uint8_t state;
};

/* The roots one reader sees. While current, meta and delta point at the live trees and change in place; a frozen
 * view points at its own copies, whose pages never change. Read the pointers under the shared freeze gate. */
struct view {
    bt_tree *meta;
    bt_tree *delta;
    uint64_t epoch;
    bool frozen;
    bool pin; /* holds a reference for a durable pin of the root */
    uint8_t pad[2];
    uint32_t refs; /* txn's, under the snapshot-table mutex */
    uint64_t since_ns;   /* when a transaction first took it, 0 while only a pin holds it */
    uint64_t freed_mark; /* bt_meta_freed_pages at that time */
    bt_tree meta_copy;
    bt_tree delta_copy;
};

/* Registered by ckpt at open, so layer 7 calls ckpt without including it. seq_take is ckpt_seq_take; commit is
 * ckpt_commit without the info. store is the store layer's object, opaque here. */
struct txn_env {
    buf_pool *pool;
    struct sm *sm;
    struct sch *sch;
    struct sch_gate *gate;
    struct bt_meta *meta;
    _Atomic uint64_t *fold_gen;
    struct ckpt *ckpt;
    void *store;
    cn_status (*seq_take)(struct ckpt *, uint16_t seq, uint64_t graph, uint64_t n, struct sch_wait_desc *wait,
                          uint64_t *first);
    /* Workers only, never blocks: CN_WAIT with wait armed on the commit's durability, and the caller calls again
     * with the same txn, which nothing else touches meanwhile. */
    cn_status (*commit)(struct ckpt *, struct txn *, struct sch_wait_desc *wait);
    /* store: frees the statement state of txn_stmt_state; called with store at txn_stmt_end and txn_rollback when
     * the slot is set, and the slot is cleared after. */
    void (*stmt_clear)(void *store, void *state);
};

/* Host thread. env is borrowed for the manager's life; delta is the root's delta reference. */
struct txn_config {
    const struct txn_env *env;
    mem_runtime *runtime;
    struct tmp_space *temp; /* redo lists */
    struct fmt_tree_ref delta;
    uint64_t published_csn;
    uint64_t next_txn_id;
    uint64_t next_staging_owner;
    uint64_t batch_payload_max;
    uint64_t catalog_version;
    bool require_serializable;
};

/* A position of a group check, kept by the caller across CN_MISS; zero before the first call. */
struct txn_group_pos {
    uint8_t last[FMT_KEY_MAX + FMT_VERSION_SUFFIX_BYTES];
    uint16_t last_len;
    bool started;
    bool decided; /* the logical key of last has had its newest visible version */
};

/* One redo record, op an FMT_REC_ type (PUT, DEL, ADD, SEQ); for PUT the value is read in pieces with
 * txn_redo_iter_value. key borrows the iterator. */
struct txn_redo_rec {
    uint8_t op;
    bool is_lob;
    uint16_t seq;
    uint64_t graph;
    int64_t delta;
    uint64_t val_len;
    cn_slice key;
};

struct txn_redo_iter {
    struct tmp_reader reader;
    struct txn_redo_rec head; /* read, key not yet: a retry reads the key again */
    bool have_head;
    bool open;
    uint64_t val_left;
    uint8_t key[FMT_KEY_MAX];
};

/* Host thread; tables from MEM_ACC_FIXED. CN_ERR_NO_ENTROPY, the slab errors. */
[[nodiscard]] cn_status txn_mgr_open(const struct txn_config *config, struct txn_mgr **out);
/* After every transaction ended and every view reference was dropped. */
void txn_mgr_close(struct txn_mgr *mgr);
/* Bytes of the fixed tables at this arena, for 01-memory.md's T. */
uint64_t txn_fixed_bytes(uint64_t arena_bytes, uint32_t statements_max);
const struct txn_env *txn_mgr_env(const struct txn_mgr *mgr);

/* Host thread; parks holding nothing. busy_timeout_ms 0 is 30,000 ms, UINT32_MAX no limit; time held by a begin gate
 * does not count. CN_ERR_BUSY, CN_ERR_CANCELLED, CN_ERR_NO_GRANT is never returned: the transaction account waits; a
 * begin_gate status (CN_ERR_DISK_FULL) for read-write transactions. */
[[nodiscard]] cn_status txn_begin(struct txn_mgr *mgr, uint32_t flags, const _Atomic uint32_t *cancel,
                                  uint32_t busy_timeout_ms, struct txn **out);
/* txn_begin from a task: CN_WAIT with wait armed while the table is full or a gate holds a writer, never a park;
 * CN_ERR_CANCELLED, or a begin_gate status. account is the caller's, open for a read-write transaction's slabs (redo
 * list and read ranges) and closed by the caller after the transaction ends; 0 for a read-only one. txn_begin admits
 * its account once the gates are open, then calls it. */
[[nodiscard]] cn_status txn_begin_task(struct txn_mgr *mgr, uint32_t flags, mem_account account,
                                       const _Atomic uint32_t *cancel, struct sch_wait_desc *wait, struct txn **out);
/* store: TXN_GATE_DELTA; ckpt: TXN_GATE_CKPT. status is returned to new writers while the bit is set and not CN_OK. */
void txn_begin_gate_set(struct txn_mgr *mgr, uint32_t bit, bool set, cn_status status);
/* The first writing statement takes the transaction id: CN_ERR_ID_SPACE past 2^63 - 1. CN_ERR_TXN_ABORTED once
 * abort-only or past TXN_STMT_MAX statements. */
[[nodiscard]] cn_status txn_stmt_begin(struct txn *txn, bool writes, uint32_t *stmt_seq);
/* An error after the statement's first txn_redo_append makes the transaction abort-only; returns result. */
cn_status txn_stmt_end(struct txn *txn, cn_status result);
/* P1: closes the redo list to appends and seals spilled streams; serializable: V = published_csn, then the ranges against (S, V]. CN_ERR_TXN_ABORTED when
 * abort-only, CN_ERR_SERIALIZATION. */
[[nodiscard]] cn_status txn_commit_prepare(struct txn *txn);
/* Both commit paths, inside the queue: the ranges against (V, csn). */
[[nodiscard]] cn_status txn_validate_final(struct txn *txn, uint64_t csn);
/* The KS_STATUS key of id, and its row as the commit leader and recovery write it. */
void txn_status_key(uint8_t key[TXN_STATUS_KEY_BYTES], uint64_t id);
void txn_status_row(uint8_t key[TXN_STATUS_KEY_BYTES], uint8_t val[FMT_STATUS_ROW_BYTES], uint64_t id,
                    const struct fmt_status_row *row);
/* A delta version's key suffix, ~id then ~stmt, big-endian, so a key's newest version sorts first. */
void txn_suffix(uint8_t out[FMT_VERSION_SUFFIX_BYTES], uint64_t id, uint32_t stmt);
void txn_suffix_read(const uint8_t *suffix, uint64_t *id, uint32_t *stmt);
/* P3, after the KS_STATUS insert: the transaction reads as COMMITTING(csn). Cannot fail. */
void txn_committing(struct txn *txn, uint64_t csn);
/* Only once the engine halted, after a commit that ended CN_COMMIT_UNKNOWN or failed after txn_committing: frees the
 * COMMITTING transaction without publishing it. Its KS_STATUS row stays, so a reader in this open may still see it
 * committed; recovery decides the outcome from the log. */
void txn_abandon(struct txn *txn);
/* What a checkpoint commit installs besides the versions: n_trees KS_TREEDIR rows, read through tree, and the staging
 * owner it publishes in the catalog install's edit. ctx is borrowed until the commit returns. */
typedef cn_status txn_tree_fn(void *ctx, uint64_t nth, uint16_t *tag, uint64_t *graph, uint64_t *index,
                              struct fmt_tree_ref *ref);
[[nodiscard]] cn_status txn_publish_set(struct txn *txn, uint64_t owner, uint64_t n_trees, txn_tree_fn *tree,
                                        void *ctx);
/* ckpt: what txn_publish_set recorded; n_trees 0 and owner 0 when nothing. */
void txn_publish_get(const struct txn *txn, uint64_t *owner, uint64_t *n_trees, txn_tree_fn **tree, void **ctx);
/* P6: published_csn becomes the group's last csn and each moves to the status cache; cannot fail. The transactions
 * stay allocated until txn_end. */
void txn_publish(struct txn_mgr *mgr, struct txn *const *group, uint32_t n);
/* Never fails; the aborted state needs no I/O; stream drops follow. Also ends a read-only transaction. */
void txn_rollback(struct txn *txn);
/* After txn_publish: returns the entry, its account and its streams. */
void txn_end(struct txn *txn);

const struct txn_env *txn_env(const struct txn *txn);
uint64_t txn_id(const struct txn *txn);       /* T_R; 0 before the first writing statement */
uint32_t txn_stmt(const struct txn *txn);     /* q_R */
uint64_t txn_snapshot(const struct txn *txn); /* S */
uint64_t txn_catalog_version(const struct txn *txn);
uint64_t txn_nonce(const struct txn *txn);
/* 04-format.md's txn_log_bytes: TXN_BEGIN and TXN_COMMIT included; 0 for read-only. */
uint64_t txn_log_bytes(const struct txn *txn);
/* The keyspace and the other transaction of the last CN_ERR_CONFLICT. */
void txn_conflict(const struct txn *txn, uint16_t *keyspace, uint64_t *other);
/* store, for a conflict its own checks found, before it returns CN_ERR_CONFLICT. */
void txn_conflict_note(struct txn *txn, uint16_t keyspace, uint64_t other);
/* store's per-statement state, opaque here: null at each statement start, cleared through env->stmt_clear. */
void **txn_stmt_state(struct txn *txn);
/* store, whenever it writes KS_CATALOG: the transaction's publication raises the catalog version to its csn, so
 * transactions that begin afterwards read the new version. */
void txn_catalog_set(struct txn *txn);
/* ckpt at C3, under the exclusive freeze gate: the csn of the last published catalog change. */
uint64_t txn_catalog_current(struct txn_mgr *mgr);

/* Holding no page latch. guarded: under a key guard, a page that is not resident gives CN_MISS (txn_miss_wait). A
 * failed read returns its error, never "aborted". */
[[nodiscard]] cn_status txn_status_get(struct txn *txn, uint64_t txn_id, bool guarded, struct txn_status *out);
/* Rules 1, 2 and 4; the dictionary rule 3 is the caller's. */
bool txn_visible(const struct txn *txn, uint64_t writer, uint32_t stmt, const struct txn_status *outcome);
/* Status lookup and visibility in one call; *csn is the writer's csn when committed, else 0. */
[[nodiscard]] cn_status txn_version_visible(struct txn *txn, uint64_t writer, uint32_t stmt, bool guarded,
                                            bool *visible, uint64_t *csn);
/* Holding nothing, after CN_MISS from txn_status_get, txn_install or txn_group_check: reads the page that missed. */
[[nodiscard]] cn_status txn_miss_wait(struct txn *txn, bt_cursor *cur);
/* Whether what the transaction reads is recorded: a serializable read-write one. */
bool txn_records(const struct txn *txn);
/* Any worker, no mutex held. Records that the transaction read every logical key from low on, below high, or with
 * through set up to high and every key that high begins. Nothing for a transaction that records nothing. */
void txn_read_range(struct txn *txn, cn_slice low, cn_slice high, bool through);
/* Records a read that no range tells: any later commit of another transaction fails this one. */
void txn_read_all(struct txn *txn);
/* A registered writer always uses the current view. */
struct view *txn_view(struct txn *txn);
uint64_t txn_merge_horizon(struct txn_mgr *mgr);

/* Install steps 2 to 4 under the guard the caller holds, inside the caller's edit: walks the key's delta group, then
 * puts logical_key with the suffix (T_R, q_R). delta_value starts with its flag byte. bt_flags BT_PUT_ADD is the
 * MERGE_SUM install, which walks nothing. CN_OK, CN_MISS (release the guards, txn_miss_wait, call again),
 * CN_ERR_CONFLICT, or a read error. */
[[nodiscard]] cn_status txn_install(struct txn *txn, struct sm_edit *edit, bt_cursor *miss, cn_slice logical_key,
                                    cn_slice delta_value, uint32_t bt_flags);
/* Every delta version under prefix, after pos, under the prefix's guard. CN_OK at the end, CN_MISS with pos kept,
 * CN_ERR_CONFLICT, CN_ERR_CONSTRAINT (TXN_CHECK_EMPTY), or a read error. */
[[nodiscard]] cn_status txn_group_check(struct txn *txn, bt_cursor *cur, cn_slice prefix, enum txn_check check,
                                        struct txn_group_pos *pos);

/* Before each install, holding no latch and no guard. Key and value bytes are copied; a large value's bytes are
 * copied through lob_read. Any failure makes the transaction abort-only. */
[[nodiscard]] cn_status txn_redo_append(struct txn *txn, uint8_t type /* FMT_REC_PUT, DEL, ADD */, cn_slice logical_key,
                                        cn_slice value_enc, bool is_lob, int64_t delta);
[[nodiscard]] cn_status txn_redo_iter_open(struct txn *txn, struct txn_redo_iter *iter); /* commit leader only */
/* CN_EOF after the last record; a failed read moves nothing, and the leader retries an I/O error once. */
[[nodiscard]] cn_status txn_redo_iter_next(struct txn_redo_iter *iter, struct txn_redo_rec *out);
[[nodiscard]] cn_status txn_redo_iter_value(struct txn_redo_iter *iter, uint8_t *dst, uint32_t cap, uint32_t *n);
void txn_redo_iter_close(struct txn_redo_iter *iter);
/* n values of (seq, graph) through ckpt_seq_take, then a SEQ record unless one of the last 8 takes named it.
 * CN_ERR_ARGUMENT for a seq no record names, CN_ERR_ID_SPACE, CN_WAIT with wait armed as ckpt_seq_take. */
[[nodiscard]] cn_status txn_seq_take(struct txn *txn, uint16_t seq, uint64_t graph, uint64_t n,
                                     struct sch_wait_desc *wait, uint64_t *first);
/* Transaction ids and staging owners: never logged. */
uint64_t txn_counter_next(struct txn_mgr *mgr, uint16_t counter);

/* Key guards: exclusive, rank 1, released before any wait. */
uint32_t txn_guard_index(const struct txn_mgr *mgr, cn_slice logical_key); /* endpoint prefix or whole key */
void txn_key_guard(struct txn_mgr *mgr, cn_slice logical_key);
void txn_key_unguard(struct txn_mgr *mgr, cn_slice logical_key);
/* Ascending, a repeated index once; traps on another order. */
void txn_key_guard_n(struct txn_mgr *mgr, const uint32_t *indexes, uint32_t n);
void txn_key_unguard_n(struct txn_mgr *mgr, const uint32_t *indexes, uint32_t n);

/* Under the exclusive freeze gate: freezes the current view, makes a new current one at epoch. */
void txn_view_publish(struct txn_mgr *mgr, uint64_t epoch);
/* ckpt, for a durable pin of the root (08-log-recovery.md R11 and C8): a frozen view of that image, from the pins'
 * reserved slots, referenced until txn_view_drop. Cannot fail. */
struct view *txn_view_pin(struct txn_mgr *mgr, uint64_t epoch, const struct fmt_tree_ref *meta,
                          const struct fmt_tree_ref *delta);
void txn_view_drop(struct txn_mgr *mgr, struct view *view);
/* A read-only transaction on a durable pin's view (ckpt_pin_view) at the pin's csn as its snapshot, waiting as
 * txn_begin_task. The view stays referenced until the transaction ends. */
[[nodiscard]] cn_status txn_begin_view_task(struct txn_mgr *mgr, struct view *view, uint64_t snapshot,
                                            const _Atomic uint32_t *cancel, struct sch_wait_desc *wait,
                                            struct txn **out);
/* Sorted epochs of referenced views; the count, at most max. */
uint32_t txn_view_epochs(struct txn_mgr *mgr, uint64_t *out, uint32_t max);
/* C3, under the exclusive freeze gate. */
void txn_ckpt_capture(struct txn_mgr *mgr, uint64_t *txn_id_bound, uint64_t *oldest_active_txn);
struct fmt_tree_ref txn_delta_ref(struct txn_mgr *mgr);
/* A walk of the live delta that finds the oldest transaction it still names, zeroed before the first step. */
struct txn_delta_walk {
    uint64_t oldest;
    uint32_t len;
    uint8_t key[FMT_KEY_MAX + FMT_VERSION_SUFFIX_BYTES];
};
/* Worker, holding nothing: a bounded step of the walk. After *done no version in the delta, now or later, is of a
 * transaction below oldest. */
[[nodiscard]] cn_status txn_delta_walk_step(struct txn_mgr *mgr, struct txn_delta_walk *walk, bool *done);
/* Active or committing in this open: the outcome of a transaction no reader can see yet. */
bool txn_id_live(struct txn_mgr *mgr, uint64_t id, uint64_t nonce);

/* A schema build's autocommit transaction, after it wrote its graph's catalog entry and before it reads: CN_OK when
 * every other read-write transaction that registered before *mark (0: take the next registration value) has ended, the
 * snapshot and catalog version moved to the latest publication; CN_WAIT with wait armed while one is active. */
[[nodiscard]] cn_status txn_build_settle(struct txn *txn, uint64_t *mark, struct sch_wait_desc *wait);

/* The system transaction (interning): the reserved table entry and the MEM_ACC_RES_SYSTXN account; one at a time,
 * never waits. CN_ERR_BUSY while one is open. store commits it through env->commit, then calls txn_system_end. */
[[nodiscard]] cn_status txn_system_begin(struct txn_mgr *mgr, struct txn **out);
void txn_system_end(struct txn *txn);
```

Errors: `CN_ERR_CONFLICT`, `CN_ERR_SERIALIZATION`, `CN_ERR_BUSY`, `CN_ERR_TXN_ABORTED` (the transaction can only roll back; used after a failed writing statement, after `CN_COMMIT_UNKNOWN` and at `stmt_seq` overflow), `CN_ERR_SNAPSHOT_EXPIRED`, `CN_ERR_CONSTRAINT`.

## Invariants

1. Published commits form a prefix of the `csn` order.
2. For one logical key, at most one non-aborted version is uncommitted at any time (except for `MERGE_SUM` keys).
3. A version is visible to a transaction other than its writer only if its writer's status is `COMMITTED` with `csn ≤ S`.
4. `M ≤ S` holds for every read-write transaction. No drain or trim removes a version with `csn > M`.
5. In every snapshot, no relationship has a missing end node. No property, index entry or meta-property belongs to a missing element. No two live elements hold the same value of a unique key. No quad belongs to a dropped graph generation. Every id in data resolves in its dictionary.
6. A failed writing statement leaves no visible version, and nothing of its transaction reaches the log.
7. Rollback first makes the transaction aborted (table entry `ABORTED` then removed, snapshot unregistered, waiters woken), without I/O or allocation. After that it drops the redo stream and the read-range slab, and reclaims the staging owners of its unpublished large values and of the trees it built (once a pending freeze has ended). These steps may read pages. A failure there leaks only temp extents until the close, or staged runs until the next open's reclaim.
8. A `txn_id` that a durable root or the log holds is never issued again, including across crashes.
9. A read of one transaction never changes because another transaction committed, whatever path that commit took.

## Memory and spill

Fixed tables as listed. A read-write transaction takes a table entry of at most 1,152 bytes and its own account of 2 slabs (3 if serializable), admitted at `BEGIN` on the host thread or, in autocommit mode, with the first statement's grant (that statement asks `G_MIN + 2`, or `G_MIN + 3` if serializable, and lends the extra slabs). The slabs hold the tail of the redo stream until the seal in P1, the commit leader's read window in P4, and the read ranges. The account is closed after P7 or the rollback. The redo stream spills to a temp stream, and so does the deleted-node list of a statement. The read ranges keep to their slab. No RAM of a transaction grows with its writes: its versions are delta pages.

## Failure modes

| Failure | Result |
|---|---|
| Conflict | `CN_ERR_CONFLICT`; the transaction is abort-only if the statement had written |
| Serialization failure | `CN_ERR_SERIALIZATION` at commit, transaction rolled back |
| Temp disk full while spilling redo | The statement fails and the transaction is abort-only |
| Transaction table full | Wait or `CN_ERR_BUSY` |

## Tests

- `u_txn_ids_near_limit`: the transaction-id counter starts at 2^63 − 4: commits take ids up to 2^63 − 1; the next write transaction gets `CN_ERR_ID_SPACE` at its first write while readers continue. A transaction whose statement counter starts at 2^32 − 4 runs statements up to 2^32 − 2, and the next fails with `CN_ERR_TXN_ABORTED`.
- `u_txn_visibility`: the rules, with own statements, `OUTCOME_ONLY`, dictionary entries, frozen and current views.
- `u_txn_group_spans_leaves`: enough aborted versions of one key to fill its first leaf and hide a committed newer version on the next leaf; a writer with an older snapshot gets its conflict. The same for a unique-key group.
- `x_txn_history`: seeded random transactions on 2 to 4 connections over the engine, with appends to list values, scans, index seeks, counts, expansions, inserts and deletes. Every value is written once, so each read names the write it saw; the write, read and anti-dependencies of the committed transactions, phantoms included, make a graph in which the cycles the isolation level forbids fail the test: none among serializable transactions, and under snapshot isolation none without two anti-dependencies in a row. Rounds run all snapshot, all serializable or mixed, every fifth on one thread per connection. The snapshot rounds have to show a write skew, and a read falsified on purpose has to be found. `CN_ORACLE_SEED` and `CN_ORACLE_ROUNDS` make longer runs.
- `u_txn_status_read_error`: a `KS_STATUS` read fails once during a status lookup, a visibility check and an install walk: each returns `CN_ERR_IO`, none skips or hides the version, and the retry decides as a clean run.
- `u_txn_outcome_only_aborted`: an image version under the original id and its replayed twin: one visible value, no conflict for a later writer, drain folds only the twin.
- `u_txn_views_never_wait`: at the minimum limit, every snapshot-table entry holds a read-only view of a distinct epoch; checkpoints and drain steps still publish.
- `u_txn_rebuild_install_fails`: a rebuild installs over a delta without the versions it folded and then rolls back, as after a halt: a `BEGIN` waits during the installation, and a later reader and a later writer read the committed value.
- `u_txn_begin_gate`: each bit alone and both together hold a new writer, never a reader, a transaction already begun or a `TXN_CONTINUES` one; a clear from a worker wakes a parked `BEGIN` whose 1 ms busy timeout passed while the bit held it, and it begins; a bit's status is returned; a cancel ends the wait.
- `u_txn_begin_task`: from the host, a gate arms the wait on the manager's word, a gate's status is returned, a set cancel returns `CN_ERR_CANCELLED` and a reader passes the gate; a task's `txn_begin_task` returns `CN_WAIT` on the gate and resumes with a transaction when the clear changes the word; with the table full, a task's `txn_begin_view_task` waits for a free head and reads at the view's `csn`; a cancel while a task waits wakes it and its `BEGIN` returns `CN_ERR_CANCELLED`.
- `f_ckpt_status_trim` (ckpt_sim): 20 commits, then the outcome window. Before a drain a pass removes no status row, since the delta still names their transactions. After it, one edit removes 16 rows: their tokens answer `EXPIRED`, the others `COMMITTED`, and every row reads. A crash after a checkpoint in the middle keeps both answers, no row goes while the reopen holds the floor, and once the hold ends the rest goes; the page check is clean.
- `u_txn_cleanup_owns_installs`: an install succeeds and the next append fails with `CN_ERR_TEMP_FULL`; an install fails after its append; a transaction crosses `BATCH_PAYLOAD_MAX`, its stream is dropped and its temp extents return, then a statement fails: no install without its redo record exists and no version of the transaction is ever visible.
- `u_txn_install_rules`: an active writer conflicts; two installs of one statement leave one entry; a failed read-only statement leaves its transaction usable; a tombstone hides the key from its writer; two `MERGE_SUM` installs on one key never conflict.
- `u_txn_publish_many`: 3,000 `KS_TREEDIR` rows recorded for one commit read back unchanged, a second call with 2 rows replaces them, then 3,000 again; the rows past the first four are in a saved temp stream, and rollback frees its extents and leaves the transaction account with no slab out.
- `u_txn_redo_list`: `PUT`, `DEL`, `ADD`, `SEQ` and a large value read back in order with their bytes, the large value as its inner tag then its content; a second take of one `(seq, graph)` logs nothing; `txn_log_bytes` matches the log record sizes plus `TXN_BEGIN` and `TXN_COMMIT`; a malformed append, an empty `PUT` value and a one-byte key make the transaction abort-only; a record that ends on the batch limit keeps the list and one that ends a byte past it drops it.
- `u_txn_serializable_ranges`: a serializable reader of a key range against a writer that commits after its snapshot, in the range or outside it, before its prepare and between its prepare and its `csn`, and a writer that holds its `csn` but is not yet published: all fail with `CN_ERR_SERIALIZATION`; a snapshot reader commits; with no range recorded, a system transaction's commit passes a serializable writer and an earlier `csn` of its group fails it; a transaction abandoned after its `csn` leaves the table and its `KS_STATUS` row still answers `COMMITTED`.
- `u_txn_serializable_ranges_full`: a serializable reader of 3,000 separate nodes, more than its ranges hold: a later write of any node it read and a catalog change fail it, and a write of a node far from all of them does not.
- `u_txn_serializable_range_ends`: the ends kept of long keys, the low one cut and the high one cut and raised past every key it began; a short high end is kept, an empty range is no read, and ranges that touch are one.
- `u_api_e2e_write_skew`: the on-call and empty-`Ghost` histories of serializable transactions on two connections, with `CN_TXN_SERIALIZABLE` and again with only `CN_OPEN_REQUIRE_SERIALIZABLE`: exactly the second commit fails with `CN_ERR_SERIALIZATION`, and one person stays on call and one `Ghost` exists.
- `u_txn_build_settle`: a build waits for each writer that registered before its mark, whether it commits or rolls back, and not for one that registered after it; then its snapshot is the latest publication.
- `u_txn_system`: one system transaction at a time; a system transaction marked by `txn_catalog_set` raises the catalog version to its `csn` at publication, a transaction begun before keeps its version and one begun after reads the new one.
- `u_api_engine_algo_jobs_serializable`: with `CN_OPEN_REQUIRE_SERIALIZABLE`, two `pagerank` jobs run together while another connection commits: both end `DONE`, no pin is left, and both are dropped.
- `u_txn_id_index`: the open-addressing id index through 200 rounds of inserts of crowded ids and removals in random orders: after each removal every id still in it is found and no removed one is.
- `u_txn_install_race`: four writers read and increment three shared counters, each in its own transaction: every conflict names the other writer, and each counter ends at exactly its number of commits.
- `f_txn_cleanup_sweep`: on os_sim, the manager's open fails at its entropy read and at each slab commit, and a redo list's life fails at each of its temp writes and reads, and a failed append refuses the next one at once: after each, every fixed slab and temp extent is back and the next one runs clean.
- `m_commit_queue`, `m_statement_abort`, `m_write_conflicts` (24-testing.md).
- `x_txn_pairs`: 18 pairs of changes, each in both orders, with the second change made while the first is open, after its commit and after its rollback: a pair of the conflict table gives `CN_ERR_CONFLICT`, any other pair commits, and the full check finds nothing.
- `u_txn_merge_horizon_writer`: a writer open across a drain still gets its conflict.
- `u_txn_graph_instance`: a transaction that has read a graph gives the same rows after another connection bulk-loads the graph, and its next write to it is `CN_ERR_CONFLICT`.
- `x_txn_skew_paths`: two transactions each read what the other then writes, through every read path (scan, index equality and range, one index lookup per row, expansion in both directions, count, ordered limit) and every change (insert, set, delete), on nodes and on relationships, before and after the other commits: under snapshot isolation both commit and the graph of `x_txn_history` has a cycle, under serializable exactly one does.

## Lessons applied

7 (check, log, sync, publish in this order; publishing cannot fail), 14 and 15 (row-level versions on disk), 25 and 26 (statement semantics, deleted entities), 29 (state checkers for commit, recovery and conflict rules).

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X13 serializable granularity | Keep key ranges unless an important workload shows more than 5% false aborts and exact predicates halve them | Key ranges, widened only under pressure |
| X13 online index build with owner-version reconciliation at cutover | Replace the build only if one on the X13 data keeps writers failing longer than the target fixed before the run, and model M4 passes with the online variant | Writes of the graph conflict during a build |
| X13 key-guard count | More guards only if guard waits exceed 2% of active time at 16 writers | 1,024 |
| X12 snapshot-table mutex | Split only above 2% of active time | One mutex |
