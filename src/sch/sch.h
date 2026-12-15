/* Layer 3: workers, tasks, owners, host requests, handoff slots, latches and the freeze gate. */
#ifndef CN_SCH_H
#define CN_SCH_H

#include "base.h"
#include "mem.h"
#include "os.h"

#ifdef SCH_TEST_FAULTS
void sch_test_fail_nth(uint64_t nth);
uint64_t sch_test_calls(void);
#endif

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
};

/* One bounded turn, about 1 ms; returns holding no latch, pin, mutex or open edit. */
typedef enum sch_turn_result sch_turn_fn(void *state, struct sch_wait_desc *wait, cn_status *status);

/* Writer-preferring: a latch word, the open-edit count and the freeze-pending word. */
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
/* Worker only, inside a turn: the time the turn has spent waiting for I/O so far and the requests it waited for. */
void sch_turn_waits(struct sch *sch, uint64_t *parked_ns, uint32_t *io_requests);
/* Turns of task_class that ran longer than 50 ms since start. */
uint32_t sch_turn_overruns(struct sch *sch, uint8_t task_class);

/* cancel is the connection's flag, borrowed for the owner's life; CN_ERR_BUSY when the owner table is full. */
[[nodiscard]] cn_status sch_owner_open(struct sch *sch, uint32_t tickets, _Atomic uint32_t *cancel,
                                       struct sch_owner **out);
/* Parks the host thread until the owner's last task has returned SCH_DONE, so a task may signal its end from inside
 * its last turn. */
void sch_owner_close(struct sch *sch, struct sch_owner *owner);
void sch_owner_set_tickets(struct sch_owner *owner, uint32_t tickets);
/* Bit 0 of the cancel word; the bits above it are the API's call sequence, which a cancel keeps. */
bool sch_cancelled(const struct sch_owner *owner);
/* Whether the calling thread is one of the runtime's workers. */
bool sch_on_worker(void);
/* Split independent work with idle workers. Each index runs once before return. A callback can serve synchronous
 * page I/O, but must return to the caller for task waits and never depend on another piece making progress. */
void sch_parallel(struct sch *sch, uint32_t count, void (*piece)(void *, uint32_t), void *ctx);

/* state and *out stay valid until the task returns SCH_DONE; CN_ERR_BUSY when the task table is full. */
[[nodiscard]] cn_status sch_task_spawn(struct sch *sch, struct sch_owner *owner, uint8_t task_class, sch_turn_fn *turn,
                                       void *state, struct sch_task **out);
/* From the task's next time it becomes runnable, it runs ahead of every owner, like the commit leader. */
void sch_task_set_urgent(struct sch *sch, struct sch_task *task, bool urgent);
/* Any thread: makes runnable every task parked on word whose value changed. On an owner's cancel word it also wakes
 * each task of that owner, once in the task's life; a task that then waits again stays parked. */
void sch_wake(struct sch *sch, _Atomic uint32_t *word);
void sch_wait_arm(struct sch_wait_desc *wait, _Atomic uint32_t *word, uint32_t value);
/* For a word that changes without sch_wake (memory admission): rechecked about once per millisecond. */
void sch_wait_arm_polled(struct sch_wait_desc *wait, _Atomic uint32_t *word, uint32_t value);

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
void sch_gate_excl(struct sch_gate *gate);
void sch_gate_release(struct sch_gate *gate);
/* Called holding nothing. A pending freeze arms wait and returns CN_WAIT, or parks the caller when wait is null
 * for a synchronous commit edit. A worker's turn that ends with an edit open traps. */
[[nodiscard]] cn_status sch_edit_begin(struct sch *sch, struct sch_gate *gate, struct sch_wait_desc *wait);
void sch_edit_end(struct sch *sch, struct sch_gate *gate);
/* Marks a freeze pending, waits for no open edit, then holds the gate exclusively with no edit open. */
void sch_gate_freeze(struct sch_gate *gate);

#endif
