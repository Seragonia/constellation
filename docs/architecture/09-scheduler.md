# Scheduler and threads

## Responsibilities

- Create exactly `N` worker threads at runtime init and keep that number until the runtime ends. They run every piece of engine work: statements, compilation, I/O completion handling, cleaning, commits, checkpoints, drains, index merges, imports and algorithms.
- Run work as tasks that advance in bounded turns, so `N = 1` serves several statements and all background work.
- Carry requests from host threads to workers and results back, with cancellation that always gets through.
- Define the lock ranks and the wait order that make deadlock impossible, and check them in every build.

## Thread model

- `N` is `cn_open_options.threads` (default: the number of physical cores, at most 64). The engine creates no other thread. The Windows loader, the JVM and Python create their own, which `u_os_thread_count` lists separately.
- A host thread that calls the API never runs engine work. It fills a request in its own memory, which becomes a task, parks on the request's wait word, and on wake-up copies at most one bounded result batch.
- A worker is in one of three places: running a task turn; inside `sch_wait_io`, serving I/O completions until the one that its task needs arrives; or idle, waiting for a completion, a wake token or work.
- One thread at a time is the collector, inside `os_io_collect`. Every other waiting worker parks on the scheduler's I/O event word, which the collector bumps each time it returns or gives up the role. `os_io_collect` runs each request's completion handler (`os_io.complete`) and publishes its `done` word, so no completion and no wake token is taken by a thread that would sleep on it, and a waiter whose request another thread collected wakes at once.
- There are no fibers, no coroutines and no thread-local state outside `os/`. A task's state between turns lives in its own structure in charged memory.

## Tasks

A task is `{turn function, state pointer, statement or owner, class, stride state}` (72 bytes, from a fixed pool of `tasks_max`). A turn does bounded work, at most about 1 ms, and returns one of:

| Return | Meaning |
|---|---|
| `SCH_AGAIN` | More work; reschedule by stride order |
| `SCH_WAIT(word, value)` | Park the task until `*word != value` (memory admission, a transaction slot, the commit queue, a system transaction's acknowledgement, the end of older writers, a host read of a full result credit, a busy latch seen by `try`). Code below the turn function never parks: it arms the task's wait descriptor `{word, value}` and returns `CN_WAIT`, and the turn function returns `SCH_WAIT` from that descriptor |
| `SCH_DONE(status)` | Finished |

In `sch.h` these are `enum sch_turn_result`. A `sch_turn_fn` receives its state, the task's wait descriptor and a status slot, and returns `SCH_WAIT` after the descriptor was armed or `SCH_DONE` after the status was set. `sch_runtime_start` takes the memory runtime, charges every table to `MEM_ACC_FIXED` and returns the `struct sch`. Owners come from `sch_owner_open`, which borrows the connection's cancel flag. They go back with `sch_owner_close`, which parks the host thread until the owner's last task has returned `SCH_DONE` and its turn is booked, so a task may signal its end from inside its last turn.

Inside a turn the code is ordinary blocking C: a page miss, and a page whose read or write is still in flight, waits in `sch_wait_io` or `sch_wait_frame`, during which the worker collects and handles completions for everyone but runs no other task. Every wait for an engine resource that another task produces (memory, a slot, a commit or system-transaction acknowledgement, the end of older writers) is a `SCH_WAIT` at a turn boundary: the operator keeps its position in its own state and resumes there, so the worker is free to run the task it waits for. A worker never sleeps on a condition that only an uncollected I/O completion can change: every such wait is one of these two calls. At `N = 1` this is what keeps the single worker from waiting for itself. Between turns a task holds no latch, no pin and no lock; its grant slabs and its cursors (saved keys, not pins) stay.

| Class | A turn is | Notes |
|---|---|---|
| Statement pipeline | One morsel: one input batch through the pipeline, or one batch of a blocking operator's build, merge or probe | A statement has one driver task per pipeline instance; parallel instances share a morsel counter and need a larger grant (10-operators.md) |
| Compile | One pass over at most 256 tokens or plan nodes and at most 1 MiB of source bytes; a longer token continues in the next turn from the scanner's saved state | Part of the statement's task, never on a host stack |
| Commit leader | One protocol step of 08-log-recovery.md | One leader task per database. The sync call blocks its worker |
| Checkpoint | One step, or a batch of 16 page writes | One task per database |
| Cleaner | One `buf_clean_step` | No task of this class exists: a worker short of frames, a tree build and the checkpoint run it inline |
| Drain, trim, release, purge, index build | At most 64 leaves | One of each kind at a time |
| Import stage, algorithm round | One batch of the stage's sorter or one partition slice | Background grant |
| Housekeeping | One bounded check | A task that returns `SCH_AGAIN` runs again after 100 ms of monotonic time. The engine has no such task |

The api starts one tree-maintenance task per database after a commit that leaves the delta above `delta_cap` or follows a checkpoint, and at an open that finds either: between its drain steps the task releases the freed runs the last checkpoint made releasable (05-tree.md rule 4), drains until a pass folds nothing, then trims until no `KS_DRAIN` row is left, then purges dropped graphs and indexes, and ends; without a delta above the cap it only releases and purges; a commit that finds the task running leaves the delta to it, and the task drains again before it ends when such a commit left the delta above the cap; it is admitted in the background lane at 8 slabs without waiting, and a close cancels it and waits for its last turn (05-tree.md, `store_delta_size`).

## Scheduling

A worker can share independent pieces with idle workers through `sch_parallel`. Each helper takes one piece at a time under the scheduler lock. The caller runs every unclaimed piece and then waits for the pieces still running on helpers. A piece may serve synchronous page I/O; it returns a task wait to the caller, and never depends on a sibling running concurrently.

- Stride scheduling over runnable owners. Each open statement and each background kind is an owner with tickets (default 100; `CN_STMT_PRIORITY` sets 10 to 1,000 for a statement, and an algorithm job has 10). A worker picks the runnable owner with the smallest pass value and runs one of its tasks for one turn; the pass advances by `(turn_cost << 16) / tickets`, at least 1, where `turn_cost` is the turn's measured time plus 100 µs per I/O request it waited for in `sch_wait_io`, so an I/O-heavy owner cannot crowd out a CPU-heavy one and a short turn of a 1,000-ticket owner still costs something. Virtual time is the smallest pass seen at a pick, never the pass of a background owner picked for its share, and never moves back; an owner that becomes runnable or opens starts at least at virtual time. Passes are 64-bit and compared by signed difference, so they may wrap; they start 2^32 below the wrap, so every run crosses it. The difference is valid only inside a window of 2^52 ahead of virtual time, so every stored pass stays inside it: a turn's cost is capped at 2^36 ns (so its stride fits and the shift never overflows), at a turn end a pass outside the window, read as an unsigned difference (left behind during a long turn), first moves to virtual time, and after the stride one more than the window ahead (an owner run by forced background picks) is pulled back to its edge; an owner that becomes runnable with a pass outside `[virtual time, virtual time + 2^52]`, read as an unsigned difference, starts at virtual time, so an owner that slept while virtual time ran more than half the wrap ahead is not read as ahead. Worker `i` runs on os thread slot `i`, so `os_thread_slot()` finds the worker that waits.
- Background kinds keep a minimum share: at least one background turn in every 8 turns while any is runnable.
- The urgent queue runs ahead of every owner. It takes every commit-leader task, and every task marked with `sch_task_set_urgent` from the next time it becomes runnable; the name-interning task is the only one marked.
- One scheduler mutex (rank 12) guards the run queue. With turns near 1 ms the queue sees at most about `N × 1,000` operations per second.
- A wait on a word that a lower layer changes without calling `sch_wake` (the admission word of `mem_admit`, 01-memory.md; the freeze-pending word of the gate) is armed with `sch_wait_arm_polled`. Such tasks, the housekeeping timers and waits armed with a deadline by `sch_wait_arm_until` (the checkpoint task's 60 s timer, 08-log-recovery.md) sit on a small polled list, which a turn end or an idle worker rechecks at most once per millisecond while a polled word is on it, else at the earliest deadline; `sch_wake` also walks it, so a deadline wait ends at its word's change or its time, whichever comes first; every other parked task waits for `sch_wake`, which wakes it only if `*word != value` under the run-queue mutex, so a wake that arrives after the word went back to the parked value is ignored. A task whose word already changed when its turn ends is made runnable at once.
- Idle workers wait as the collector or on the I/O event word, with no timeout while nothing is runnable, nothing is polled and no housekeeping is due; `os_io_wake` wakes one worker per new runnable task. The token can reach another collector, so an idle worker checks that its idle bit is still set after reading the I/O event word, and again after taking the collector role; a cleared bit means it was woken, and it looks at the queue again.
- A latch acquire that fails parks at once, without spinning.
- Workers are not pinned to cores.

## Host requests

- A request is `struct sch_request {turn, state, owner, handoff, provider, provider_ctx, status, host_word}`, filled in by the host thread in its own memory. `sch_request_run` spawns a statement task for it from the task table (`CN_ERR_BUSY` when the table is full) and parks on its one host word, which changes when the task hands the slab to the host and when the task ends. The worker that finishes the task stores the status and sets the done bit of the host word with release, which is its last write to the request. The host thread then closes the handoff slot. The cancel flag lives in the connection, not in the request.
- A connection runs one request at a time, and a second call on a busy connection returns `CN_ERR_BUSY_CONNECTION`. Different connections run in parallel.
- Cancellation: `cn_cancel` sets the cancel flag in the connection itself (not a queued request), then calls `sch_wake` on it, which makes each parked task of the owner runnable once in the task's life; a task that was running instead is made runnable when its turn parks. A task that must keep waiting, such as a commit already queued, parks again and stays parked. A cancel never ends a handoff's wait (`ignores_cancel`): the task resumes only once the host has given the slab back, and sees the flag then. Every operator checks the flag at each morsel boundary and inside any loop that can run longer than a morsel. `sch_wait_io` does not check it: the wait is bounded by the device, and the turn sees the flag when it ends. A cancelled statement finishes its current turn, rolls back, and completes its request with `CN_ERR_CANCELLED`. A full task table cannot block a cancel because cancel uses no slot. The cancel word of an owner holds `call_seq << 1 | cancelled`. The API publishes a new `call_seq` with the bit clear at the start of each call on the connection; `cn_cancel` and the interrupt poll set the bit with a compare-and-swap that keeps `call_seq`, and only while a call is running. A cancel that arrives between calls does nothing, and one that races the end of a call cannot reach the next. `sch_cancelled` tests bit 0. In-flight I/O is not abandoned: the request and its buffer stay reserved until completion.
- No host stream callback is ever invoked from a worker. A statement that reads from or writes to a host-provided stream (an Arrow stream, an import source, an export sink) uses a handoff slot: the worker task fills or drains one slab, parks on the slot's word, and the host thread that is blocked in the API call for that statement wakes, runs the provider callback on its own stack, and wakes the task. One slot per statement, one slab per slot, charged to the statement: `sch_handoff_init` takes the slab from the statement's account and `sch_handoff_deinit` returns it. The worker side is `sch_handoff`, which hands `len` bytes over and returns `CN_WAIT` with the task's wait descriptor armed on the slot's word; the host side is `sch_request_run`: whenever the slot holds a handover, the host thread blocked in that statement's API call runs the provider (`sch_handoff_fn`) on the slab and wakes the task, so it serves the stream and the request on one word. A handoff is made only by a request's task; the host-side call is internal to `sch`, so every provider error reaches the request's cancel flag. A provider error empties the slab and sets the cancel flag before the slab goes back and the task wakes, so a failed stream never looks like a short one; any later handover of that request gets the slab back empty without a provider call. When the task has ended, `sch_request_run` closes the slot, so serving it again returns `CN_ERR_CANCELLED` at once. `sch_handoff_deinit` is called only by the request's own task, which then holds the slab, or once `sch_request_run` has returned; any other thread that tears a statement down cancels its request and waits for it. A slot serves one request, and the statement's account outlives `sch_request_run`. Native functions, aggregates and table functions registered with `cn_register_*` are trusted native code and do run on workers, under the rules of 20-c-api.md. Progress and logs are polled (`cn_progress`).
- Close: `cn_close` stops new requests, cancels running statements, waits for tasks and in-flight I/O, runs `ckpt_close_clean` (it first ends the interning task, whose commit for a cancelled statement still needs the commit leader), joins nothing (workers belong to the runtime), closes the file. The runtime ends when its last database closes: workers are told to stop and are joined by the closing host thread. Handle generations survive it (20-c-api.md). `cn_close` from a worker is impossible by construction, since workers run no host code.
- Bindings release their own lock (the Python GIL, a Java monitor) before parking.
- Host wait seam: `sch_request_run` takes the connection's interrupt period and the host's poll function (`cn_conn_set_interrupt`, 20-c-api.md; no timeout when none is set) and parks on the request's host word with that period as the timeout. At each period, even while handovers keep it busy, it calls the poll function on its own stack, holding no engine lock. A nonzero answer sets the connection's cancel flag exactly as `cn_cancel` does, and the thread parks again until the request completes. A provider error sets the flag the same way, and the request returns the first provider error. A commit request ignores the flag once its transaction is in the commit queue (P2 of 08-log-recovery.md) and completes with the real outcome.

## Limits derived from the arena

| Table | Formula | At a 29 MiB arena, `N = 1` |
|---|---|---|
| `connections_max` | `clamp(arena_bytes / 1 MiB, 4, 1,024)` | 29 |
| `statements_max` (open statements and cursors) | `clamp((arena_slabs − T − O − R − K − 2 × N − G_MIN − 8 − X − c) / 3, 4, 4,096)` with the terms of 01-memory.md: every open statement at its parked floor of 3 slabs, one statement running at `G_MIN`, one background task at 8 slabs, the CLI's account `c` | 4 at `L_MIN`, about 135 here |
| `txn_max` | `clamp(arena_bytes / 512 KiB, 16, 1,024)` | 58 |
| `tasks_max` | `4 × statements_max + 4 × N + 32` | About 576 |

A call that finds no transaction slot or no memory waits, holding nothing, for `busy_timeout_ms` (0 means 30,000 ms, `UINT32_MAX` means no limit), then returns `CN_ERR_BUSY`. A full connection table gives `CN_ERR_BUSY` at once.

## Lock ranks

Locks are taken only in increasing rank. No lock is recursive. The rank values are `enum os_lock_rank` in `os.h` (02-os.md). The latch word's bits are `SCH_LATCH_EXCLUSIVE` (31), `SCH_LATCH_WAITERS` (30), `SCH_LATCH_WRITER_WAITS` (29) and `SCH_LATCH_SHARED_MASK` (0–28), with the protocol of 03-buffer.md. A `try` acquire never waits; on failure the task releases what the rule requires and retries on a later turn.

| Rank | Lock | Rule |
|---:|---|---|
| 1 | Key guard (07-mvcc.md) | Exclusive, for one version install or one group check. Several guards of one step (both endpoints of a relationship) are taken in ascending guard index, and an index already held is not taken again; the txn layer checks this order, the rank checker sees only the rank. Released before any wait for I/O or status; the step then restarts |
| 2 | Freeze gate (reader-writer) | Shared for one tree operation; exclusive for a checkpoint freeze. Never held across a turn boundary or an I/O wait: a tree operation that must wait for a page releases the gate with its latches first. The gate also counts open edits (05-tree.md): `sch_edit_begin` is called holding nothing and waits while a freeze is pending; an open edit is not a latch, has no rank and may span I/O waits, never a turn boundary. A checkpoint freeze counts itself in the pending word, waits for the open-edit count to reach zero, then takes the gate exclusively and keeps its count until its release. The word counts every freezer that waits or holds, so one freezer's release leaves another's mark up: the edit that brings the count to zero still sees it and wakes the freezer parked on the count, and no edit opens between a freezer's reading zero and its release |
| 3 | Tree page latches (frame latches of `INNER`, `LEAF_*`, `LOB_*`) | Parent before child; left before right at one level; never upward. Only one tree at a time |
| 4 | Space-map page latches | Taken while holding rank 3 latches only by `sm_alloc`, `sm_claim_commit` and `sm_clear_run`, never the reverse; `sm_free` buffers and takes none. A residency pin (`BUF_PIN`) is not a latch and has no rank, so a space-map page may be pinned before tree pages are latched |
| 5 | Page-table stripe | One at a time; no page latch is awaited under it |
| 6 | Clock and free-frame list | No frame latch is taken under it |
| 7 | `sm` state mutex; temp-space mutex (10-operators.md) | Uses only reserved memory. The temp-space mutex allocates nothing and is never held across a trunk transfer |
| 8 | Commit queue mutex | State changes only; never I/O |
| 9 | Transaction tables with the snapshots and views, serializable read ranges, name interning, handle table, template table | One mutex each; never two of rank 9 at once |
| 10 | Checkpoint sequence table (08-log-recovery.md) | Takes nothing under it; the `KS_SEQ` row of a miss is read with the mutex released, so a sequence value can be taken under a rank 9 mutex |
| 11 | Memory budget | Never calls a spill function |
| 12 | Scheduler run queue | No task code under it |
| 13 | File-access grants (`src/io/io_path.c`) | No other lock is taken under it |

Resource waits follow one order: connection slot, transaction slot, statement admission (memory grant), disk and log reservation, commit queue, checkpoint, I/O. A task may wait for a later resource while holding earlier ones, but never the reverse. To ask for an earlier one, it first releases the later ones or fails. Autocommit takes its transaction slot before its grant. The commit leader already holds its memory, slots and log space. The checkpoint needs only reserved memory and I/O. I/O needs nothing.

Proof sketch. Latches: assign each held latch the tuple (rank, tree depth, left-to-right position), and each key guard the tuple (1, guard index). Key guards are taken in ascending index order and before any other latch. Every blocking acquire is for a larger tuple than all the held ones, so a wait cycle would need the tuples to increase all the way round, which is impossible. `try` acquires add no wait edge. Resources: the same argument applies to the wait order. Across the two: no task waits for a resource while holding a latch (conventions.md), so no cycle mixes them. I/O waits inside a turn hold no latch (03-buffer.md), and the waiting worker itself collects the completion, so they depend only on the device, even with one worker.

One checker covers mutexes and latches in every build, through the held ranks `os` keeps per thread. A mutex gets its rank at `os_mutex_init`; latches and gates pass theirs to `os_rank_enter` and `os_rank_leave`. Several latches of one rank may be held (a parent and a child, several key guards). A blocking acquire traps when a mutex of its rank or above, or a latch above its rank, is held; a recursive mutex acquire traps; a `try` acquire only records. `os_park`, `os_io_submit` and `os_io_collect` trap while any latch is held; the one park allowed with latches held is a blocking latch acquire (`os_park_latch`). A turn end and `sch_edit_begin` trap when any rank is held. The scheduler counts each worker's open edits, and a turn end with one open traps. Key-guard index order is checked by the txn layer (07-mvcc.md); one tree at a time is not checked. Every build counts contended acquires and their wait per rank in the thread's `os_counters` block (02-os.md). `os_counters_read` returns them.

## Interface

```c
/* sch.h — layer 3. */
/* Latch word: bit 31 exclusive held, bit 30 waiters parked, bit 29 a writer waits, bits 0-28 shared count. */
enum : uint32_t {
    SCH_LATCH_EXCLUSIVE = 1u << 31,
    SCH_LATCH_WAITERS = 1u << 30,
    SCH_LATCH_WRITER_WAITS = 1u << 29,
    SCH_LATCH_SHARED_MASK = (1u << 29) - 1,
};

enum : uint32_t { SCH_TICKETS_MIN = 10, SCH_TICKETS_DEFAULT = 100, SCH_TICKETS_MAX = 1000 };

enum sch_task_class : uint8_t {
    SCH_CLASS_STATEMENT,
    SCH_CLASS_COMPILE,
    SCH_CLASS_COMMIT_LEADER,
    SCH_CLASS_CHECKPOINT,
    SCH_CLASS_CLEANER,
    SCH_CLASS_TREE_MAINTENANCE,
    SCH_CLASS_BACKGROUND_JOB,
    SCH_CLASS_HOUSEKEEPING,
};

enum sch_handoff_direction : uint8_t { SCH_HANDOFF_FROM_HOST, SCH_HANDOFF_TO_HOST };

/* SCH_WAIT parks the task on its armed wait descriptor; SCH_DONE ends it with *status. */
enum sch_turn_result : uint8_t { SCH_AGAIN, SCH_WAIT, SCH_DONE };

/* One per task; the code that returns CN_WAIT arms it. A polled wait is for a word whose writer never calls
 * sch_wake; a cancel does not end a handoff's wait, the slab's return does. */
struct sch_wait_desc {
    _Atomic uint32_t *word;
    uint32_t value;
    bool polled;
    bool ignores_cancel;
    uint64_t due_ns; /* when not 0, the wait also ends at this monotonic time */
};

/* One bounded turn, about 1 ms; returns holding no latch, pin, mutex or open edit. */
typedef enum sch_turn_result sch_turn_fn(void *state, struct sch_wait_desc *wait, cn_status *status);

/* Writer-preferring: a latch word, the open-edit count and the freeze-pending word, which counts the freezers that wait
 * or hold. */
struct sch_gate {
    _Atomic uint32_t latch_word;
    _Atomic uint32_t open_edits;
    _Atomic uint32_t freeze_pending;
};

/* One per statement that reads or writes a host stream, serving one request; the slab is charged to the statement's
 * account, which must outlive sch_request_run. The slot outlives the sch_request_run that serves it, which sets
 * host_word and cancel meanwhile. */
struct sch_handoff {
    mem_runtime *runtime;
    mem_slab slab;
    _Atomic uint32_t word;
    _Atomic uint32_t *host_word;
    _Atomic uint32_t *cancel;
    uint32_t len;
    mem_account account;
    uint8_t direction;
};

/* Runs on the host thread: fills slab and sets *len (from host), or consumes *len bytes (to host). */
typedef cn_status sch_handoff_fn(void *ctx, uint8_t *slab, uint32_t *len);

struct sch;
struct sch_owner;
struct sch_task;

/* The host's interrupt poll: nonzero cancels the running request. */
typedef uint32_t sch_poll_fn(void *ctx);

/* Filled by the host thread; sch_request_run runs turn as a statement task of owner and returns its status. handoff,
 * when set, is the statement's slot, served with provider on the host thread. */
struct sch_request {
    sch_turn_fn *turn;
    void *state;
    struct sch_owner *owner;
    struct sch_handoff *handoff;
    sch_handoff_fn *provider;
    void *provider_ctx;
    cn_status status;
    _Atomic uint32_t host_word;
};

enum : uint32_t { SCH_SCRATCH_EXPRESSION, SCH_SCRATCH_DECODE };

/* Host thread; starts exactly n_workers threads with tables charged to MEM_ACC_FIXED. */
[[nodiscard]] cn_status sch_runtime_start(mem_runtime *runtime, uint32_t n_workers, struct sch **out);
/* The bytes sch_runtime_start takes from MEM_ACC_FIXED for its tables at this statements_max, which is
 * mem_statements_max; the 2 scratch slabs per worker come from an account of their own, opened on mem's floor. */
uint64_t sch_fixed_bytes(uint32_t n_workers, uint32_t statements_max);
/* Host thread; stops and joins every worker. */
void sch_runtime_stop(struct sch *sch);
/* Worker only: one of the calling worker's two scratch slabs, valid within a turn. */
mem_slab sch_worker_scratch(struct sch *sch, uint32_t which);
void sch_turn_waits(struct sch *sch, uint64_t *parked_ns, uint32_t *io_requests); /* worker, inside a turn: the time the turn has waited for I/O so far and the requests it waited for */

/* cancel is the connection's flag, borrowed for the owner's life; CN_ERR_BUSY when the owner table is full. */
[[nodiscard]] cn_status sch_owner_open(struct sch *sch, uint32_t tickets, _Atomic uint32_t *cancel,
                                       struct sch_owner **out);
/* Parks the host thread until the owner's last task has returned SCH_DONE, so a task may signal its end from inside
 * its last turn. */
void sch_owner_close(struct sch *sch, struct sch_owner *owner);
/* Bit 0 of the cancel word; the bits above it are the API's call sequence, which a cancel keeps. */
bool sch_cancelled(const struct sch_owner *owner);
/* Whether the calling thread is one of the runtime's workers. */
bool sch_on_worker(void);
/* Splits independent work with idle workers. Each index runs once before the call returns. A callback can serve
 * synchronous page I/O, but it must return to the caller for task waits and must never depend on another piece making
 * progress. */
void sch_parallel(struct sch *sch, uint32_t count, void (*piece)(void *, uint32_t), void *ctx);

/* state and *out stay valid until the task returns SCH_DONE; CN_ERR_BUSY when the task table is full. */
[[nodiscard]] cn_status sch_task_spawn(struct sch *sch, struct sch_owner *owner, uint8_t task_class, sch_turn_fn *turn,
                                       void *state, struct sch_task **out);
/* From the task's next time it becomes runnable, it runs ahead of every owner, like the commit leader. */
void sch_task_set_urgent(struct sch *sch, struct sch_task *task);
/* Any thread: makes runnable every task parked on word whose value changed. On an owner's cancel word it also wakes
 * each task of that owner, once in the task's life; a task that then waits again stays parked. */
void sch_wake(struct sch *sch, _Atomic uint32_t *word);
void sch_wait_arm(struct sch_wait_desc *wait, _Atomic uint32_t *word, uint32_t value);
/* For a word that changes without sch_wake (memory admission): rechecked about once per millisecond. */
void sch_wait_arm_polled(struct sch_wait_desc *wait, _Atomic uint32_t *word, uint32_t value);
/* sch_wait_arm that also ends at monotonic time due_ns; 0 for none. */
void sch_wait_arm_until(struct sch_wait_desc *wait, _Atomic uint32_t *word, uint32_t value, uint64_t due_ns);

/* Worker inside a turn, no latch held: serves I/O completions until req completes. */
void sch_wait_io(struct sch *sch, os_io *req);
void sch_wait_io_many(struct sch *sch, os_io **reqs, uint32_t n);
/* Worker, no latch held: serves completions while (*state & mask) == value. */
void sch_wait_frame(struct sch *sch, const _Atomic uint32_t *state, uint32_t mask, uint32_t value);

/* CN_ERR_NO_GRANT when the account cannot take one more slab. */
[[nodiscard]] cn_status sch_handoff_init(mem_runtime *runtime, mem_account account, struct sch_handoff *slot);
/* Only from the request's own task or once sch_request_run has returned; any other thread cancels the request and
 * waits for it. */
void sch_handoff_deinit(struct sch_handoff *slot);
/* Worker inside a request's task: hands slot->len bytes over and returns CN_WAIT with wait armed until the host gives
 * the slab back. */
[[nodiscard]] cn_status sch_handoff(struct sch_handoff *slot, uint8_t direction, struct sch_wait_desc *wait);
/* Host thread: queues the request and parks until its task is done, serving its handoffs. Every interrupt_ms (0: never)
 * it calls poll, and a nonzero answer sets the owner's cancel flag, as does a provider error, after which the provider
 * is not called again. Returns the first provider error, else the task's status; CN_ERR_BUSY when the task table is
 * full. */
[[nodiscard]] cn_status sch_request_run(struct sch *sch, struct sch_request *request, uint32_t interrupt_ms,
                                        sch_poll_fn *poll, void *poll_ctx);

/* Blocking acquires are allowed only toward a higher rank than every latch held. */
void sch_latch_shared(_Atomic uint32_t *latch_word, enum os_lock_rank rank);
bool sch_latch_try_shared(_Atomic uint32_t *latch_word, enum os_lock_rank rank);
void sch_latch_excl(_Atomic uint32_t *latch_word, enum os_lock_rank rank);
bool sch_latch_try_excl(_Atomic uint32_t *latch_word, enum os_lock_rank rank);
void sch_latch_release_shared(_Atomic uint32_t *latch_word, enum os_lock_rank rank);
void sch_latch_release_excl(_Atomic uint32_t *latch_word, enum os_lock_rank rank);

/* Never held across a turn boundary or an I/O wait. */
void sch_gate_shared(struct sch_gate *gate);
void sch_gate_release(struct sch_gate *gate);
/* Called holding nothing. A pending freeze arms wait and returns CN_WAIT, or parks the caller when wait is null, for a
 * synchronous commit edit. A worker's turn that ends with an edit open traps. */
[[nodiscard]] cn_status sch_edit_begin(struct sch *sch, struct sch_gate *gate, struct sch_wait_desc *wait);
void sch_edit_end(struct sch *sch, struct sch_gate *gate);
/* Marks a freeze pending, waits for no open edit, then holds the gate exclusively with no edit open. */
void sch_gate_freeze(struct sch_gate *gate);
```

## Data structures

| Structure | Size | Count |
|---|---|---|
| Worker | 64 bytes (one cache line) + its stack | `N` |
| Task | 72 bytes | `tasks_max` |
| Owner | 48 bytes | `statements_max + 16` |
| Request | 56 bytes, in host memory | One per running host call |
| Freeze gate | 12 bytes: one latch word, writer-preferring; the open-edit count; the freeze-pending word | 1 per database |

Workers, tasks and owners are in `ACC_FIXED`. The gate is in its database's object.

## Invariants

1. From runtime start to runtime stop, the process has exactly `N` threads created by the engine.
2. A task between turns holds no latch, pin, mutex or open edit.
3. A waiter for memory, a slot or the commit queue holds no latch and no later-ordered resource.
4. Every runnable owner gets a turn within `owners × 8` turns.
5. A cancel flag set at time `t` is observed within one turn plus one I/O completion.
6. Results do not depend on `N` or on turn order: operators that must keep order merge by batch sequence number (10-operators.md).

## Memory and spill

Fixed tables only. A task's state is its owner's memory. Each worker has 2 scratch slabs (expression scratch and a decode buffer), the term `2 × N` of `L_MIN` (01-memory.md), taken at runtime start from an account of their own (`mem_account_open`, never `ACC_FIXED`) and returned by `sch_worker_scratch`.

## Failure modes

| Failure | Result |
|---|---|
| Worker creation fails | Runtime init fails cleanly |
| Device never completes an I/O | The waiting task and its statement hang until the device answers; cancel is reported as pending in `cn_progress`. Other statements continue on other workers; at `N = 1` everything waits |
| Task or owner table full | `CN_ERR_BUSY` |
| Wrong lock order | Trap |

## Tests

- `u_sch_n_threads`, `u_sch_fixed_bytes` (at 1 and 8 workers, the fixed slabs `sch_runtime_start` takes are `sch_fixed_bytes`, and its scratch account holds 2 slabs per worker), `u_sch_owner_close` (a task that signals its end inside its last turn and keeps running), `u_sch_stride_fair` (a CPU-bound owner against one that reads 4 pages per turn, charged 100 µs per read; a 1,000-ticket owner with empty turns against a 100-ticket one), `u_sch_pass_window` (with constant turn costs: an owner woken after virtual time ran 3/4 of the wrap past it, and a 10-ticket background owner next to a 1,000-ticket one with a cost that would overflow the stride, each keep invariant 4 and the background its forced share; at `N = 2`, an owner whose one turn lasts while virtual time runs 3/4 of the wrap past it is picked within 2 × 8 picks of its return, not after the 655,360 a misread lead would cost; the order of the picks is read from the turn-cost hook, which runs under `run_lock` just before each pick), `u_sch_wake_bound` (invariant 4 at `N = 1` next to a background owner), `u_sch_urgent`, `u_sch_background_share`, `u_sch_cancel_full_queue` (also a task that keeps waiting after the cancel stays parked), `u_sch_request_run` (also a cancel from the host's poll, which sets bit 0 of the cancel word and keeps the call sequence above it, and `sch_on_worker` on a worker and on the host), `u_sch_turn_waits` (a turn reads the time it waited for a frame), `u_sch_wait_frame`, `u_sch_worker_scratch`, `u_sch_housekeeping_period`, `u_sch_latch`, `u_sch_freeze_gate`, `u_sch_freeze_two` (two freezers queued on the gate: the first begins an edit the moment it releases, and the second holds the gate only once that edit ended), `u_sch_freeze_wake` (two freezers at a time with edits beginning and backing out all along: a freezer parked on the open-edit count is woken by the edit that brings it to zero, also when the other freezer released the gate in between), `u_sch_handoff` (a host stream through `sch_request_run`; a request torn down from the host's poll while its slab is handed over ends cancelled, its task dropping its own slot and the slab returning to the account; dropping a handed-over slot from the host thread traps), `u_sch_handoff_cancel` (the task ends before the first handover, after the last, and with a cancel during the provider; a provider error; a turn that hands over again after it; polls during an endless stream), `u_sch_handoff_hosts` (4 host threads at `N` = 2 and 3, with random handovers, provider errors, poll cancels, a cancelling thread and dropped slots), `u_sch_polled_wait`.
- `b_sch` (with `-DCN_BENCH=ON`): `unit_sch` with its elapsed-time bounds checked: a housekeeping period under 1 s and a polled wait woken within 200 ms.
- `m_resource_waits`: two statements, two host transactions, a checkpoint, spilling, cancellation, a system transaction at `N = 1` and every table limit; some task always progresses or a clean error returns.
- `m_frame_latch`: the reader, writer, park and wake states, with exclusion and no lost wake-up.
- `u_sch_rank_checker`: a deliberately swapped acquire traps; the staged-run hold of 05-tree.md rule 10 (`SM_LEAF` pinned with `BUF_PIN`, then path latched, then `SM_LEAF` latched) and the release hold of rule 4 pass; latching the `SM_LEAF` before the path traps; `sch_edit_begin` while holding any latch or guard traps, an edit open at a turn boundary traps, and an edit that waits for a page read with no latch held passes.
- `u_sch_header`: the latch word's fields do not overlap, the shared mask is 29 bits, and the default ticket count is within its limits.
- `u_sch_wait_until`: a task that waits on a word until a time resumes at that time with no wake, and on the wake when the time is an hour away.

## Lessons applied

19 (results independent of threads), 21 (release buffers as soon as no worker needs them), 32 (no lock held across I/O), 37 (bindings never run on engine threads).

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X12 scheduler mutex | Per-worker queues only if the mutex takes more than 2% of active time at 16 threads | One mutex |
| X12 latch spin | Keep a spin only if it improves an important workload by 5% at `N` ≥ 8 | No spin |
| X2 default `N` | Physical cores unless hyper-threads improve the benchmark mix by 10% | Physical cores |
| X3 turn length | 1 ms unless p99 of concurrent point queries improves by 10% at 0.5 ms | 1 ms |
