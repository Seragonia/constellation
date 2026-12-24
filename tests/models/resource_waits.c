/* Resource waits on one worker: a waiting task parks instead of blocking the worker. */
#include <stdbool.h>
#include <stdint.h>

enum {
    TASK_COUNT = 6,
    SLAB_COUNT = 3,
    TXN_SLOT_COUNT = 2,
    INDEX_DONE = 14,
    INDEX_ERROR = 15,
    MAX_OPS = 10,
};

enum op {
    OP_TXN,
    OP_GRANT,
    OP_RUN,
    OP_SYS,
    OP_IO,
    OP_HOST,
    OP_CTAKE,
    OP_CREL,
    OP_REL,
    OP_DONE,
    OP_WAITREQ,
    OP_SYSRES,
    OP_SYSDONE,
};

enum task { T_A, T_B, T_D, T_C, T_S, T_E };

static const struct {
    uint8_t op, slabs;
} task_program[TASK_COUNT][MAX_OPS] = {
    [T_A] = {{OP_TXN, 0},
             {OP_GRANT, 2},
             {OP_RUN, 0},
             {OP_SYS, 0},
             {OP_RUN, 0},
             {OP_REL, 0},
             {OP_CTAKE, 0},
             {OP_RUN, 0},
             {OP_CREL, 0},
             {OP_DONE, 0}},
    [T_B] = {{OP_TXN, 0},
             {OP_GRANT, 2},
             {OP_RUN, 0},
             {OP_HOST, 0},
             {OP_RUN, 0},
             {OP_REL, 0},
             {OP_CTAKE, 0},
             {OP_RUN, 0},
             {OP_CREL, 0},
             {OP_DONE, 0}},
    [T_D] = {{OP_GRANT, 2}, {OP_RUN, 0}, {OP_IO, 0}, {OP_REL, 0}, {OP_DONE, 0}},
    [T_C] = {{OP_RUN, 0}, {OP_IO, 0}, {OP_CTAKE, 0}, {OP_RUN, 0}, {OP_CREL, 0}, {OP_DONE, 0}},
    [T_S] = {{OP_WAITREQ, 0}, {OP_SYSRES, 0}, {OP_CTAKE, 0}, {OP_RUN, 0}, {OP_CREL, 0}, {OP_SYSDONE, 0}, {OP_DONE, 0}},
    [T_E] = {{OP_GRANT, SLAB_COUNT + 1}, {OP_DONE, 0}},
};

static const char *const task_name[TASK_COUNT] = {
    "statement A", "statement B", "drain D", "checkpoint C", "system transaction S", "statement E",
};

static const char *const op_name[] = {
    "takes an ordinary transaction slot",
    "takes its grant",
    "runs one turn",
    "asks for a system transaction and waits for its ack",
    "issues an I/O",
    "waits for host credit",
    "takes the commit reserve",
    "releases the commit reserve",
    "releases its grant",
    "finishes",
    "waits for a system transaction request",
    "takes the system transaction reserve",
    "acknowledges the system transaction",
};

typedef struct {
    uint8_t op_index[TASK_COUNT], awaiting_completion[TASK_COUNT], held_slabs[TASK_COUNT], holds_txn_slot[TASK_COUNT];
    int8_t free_slabs, free_txn_slots;
    /* Owners hold task + 1, so that 0 means no owner. */
    uint8_t commit_reserve_owner, system_reserve_owner, system_txn_requested, system_txn_acked;
} model_state;

/* An action is task * 3 + kind. Kind 0 is the task's current op, 1 is the host returning credit, and 2 is the worker
 * collecting an I/O. */
#define MODEL_NAME       "resource_waits"
#define MODEL_MAX_ACTS   TASK_COUNT
#define MODEL_MAX_STATES (1u << 20)
#include "state_search.h"

static int op_rank(int operation)
{
    switch (operation) {
    case OP_TXN: return 1;
    case OP_GRANT: return 2;
    case OP_SYSRES: return 3;
    case OP_CTAKE: return 4;
    default: return 0;
    }
}

static int held_rank(const model_state *state, int task)
{
    int rank = 0;
    if (state->holds_txn_slot[task]) rank = 1;
    if (state->held_slabs[task] > 0) rank = 2;
    if (state->system_reserve_owner == task + 1) rank = 3;
    if (state->commit_reserve_owner == task + 1) rank = 4;
    return rank;
}

static bool worker_free(const model_state *state)
{
#if CN_MODEL_BROKEN
    /* Broken rule: a statement blocks the one worker until its system transaction is acknowledged, instead of parking.
     */
    return !(state->system_txn_requested && !state->system_txn_acked);
#else
    (void)state;
    return true;
#endif
}

static int model_acts(const model_state *state, uint32_t *out)
{
    bool worker_is_free = worker_free(state);
    int n = 0;
    for (int task = 0; task < TASK_COUNT; task++) {
        int op_index = state->op_index[task], slabs, kind = 0;
        bool ok;
        if (op_index == INDEX_DONE || op_index == INDEX_ERROR) continue;
        slabs = task_program[task][op_index].slabs;
        switch (task_program[task][op_index].op) {
        case OP_HOST:
            kind = state->awaiting_completion[task] ? 1 : 0;
            ok = state->awaiting_completion[task] || worker_is_free;
            break;
        case OP_IO:
            kind = state->awaiting_completion[task] ? 2 : 0;
            ok = worker_is_free;
            break;
        case OP_SYS: ok = worker_is_free && (!state->awaiting_completion[task] || state->system_txn_acked); break;
        case OP_TXN: ok = worker_is_free && state->free_txn_slots > 0; break;
        case OP_GRANT: ok = worker_is_free && (slabs > SLAB_COUNT || state->free_slabs >= slabs); break;
        case OP_WAITREQ: ok = worker_is_free && state->system_txn_requested; break;
        case OP_SYSRES: ok = worker_is_free && state->system_reserve_owner == 0; break;
        case OP_CTAKE: ok = worker_is_free && state->commit_reserve_owner == 0; break;
        default: ok = worker_is_free; break;
        }
        if (ok) out[n++] = (uint32_t)(task * 3 + kind);
    }
    return n;
}

static void release_slabs(model_state *next, int task)
{
    next->free_slabs = (int8_t)(next->free_slabs + next->held_slabs[task]);
    next->held_slabs[task] = 0;
}

static void release_txn_slot(model_state *next, int task)
{
    if (next->holds_txn_slot[task]) {
        next->holds_txn_slot[task] = 0;
        next->free_txn_slots++;
    }
}

static const char *model_apply(const model_state *state, uint32_t action, model_state *next)
{
    int task = (int)(action / 3), op_index = state->op_index[task];
    *next = *state;
    if (action % 3 != 0) {
        next->awaiting_completion[task] = 0;
        next->op_index[task] = (uint8_t)(op_index + 1);
        return NULL;
    }
    switch (task_program[task][op_index].op) {
    case OP_TXN:
        next->holds_txn_slot[task] = 1;
        next->free_txn_slots--;
        next->op_index[task]++;
        break;
    case OP_GRANT: {
        uint8_t slabs = task_program[task][op_index].slabs;
        if (slabs > SLAB_COUNT) {
            release_slabs(next, task);
            release_txn_slot(next, task);
            next->op_index[task] = INDEX_ERROR;
        } else {
            next->free_slabs = (int8_t)(next->free_slabs - slabs);
            next->held_slabs[task] = slabs;
            next->op_index[task]++;
        }
        break;
    }
    case OP_RUN: next->op_index[task]++; break;
    case OP_SYS:
        if (state->awaiting_completion[task] == 0) {
            next->awaiting_completion[task] = 1;
            next->system_txn_requested = 1;
        } else {
            next->awaiting_completion[task] = 0;
            next->op_index[task]++;
        }
        break;
    case OP_IO:
    case OP_HOST: next->awaiting_completion[task] = 1; break;
    case OP_REL:
        release_slabs(next, task);
        next->op_index[task]++;
        break;
    case OP_CTAKE:
        next->commit_reserve_owner = (uint8_t)(task + 1);
        next->op_index[task]++;
        break;
    case OP_CREL:
        next->commit_reserve_owner = 0;
        next->op_index[task]++;
        break;
    case OP_DONE:
        release_slabs(next, task);
        release_txn_slot(next, task);
        next->op_index[task] = INDEX_DONE;
        break;
    case OP_WAITREQ: next->op_index[task]++; break;
    case OP_SYSRES:
        next->system_reserve_owner = (uint8_t)(task + 1);
        next->op_index[task]++;
        break;
    case OP_SYSDONE:
        next->system_reserve_owner = 0;
        next->system_txn_acked = 1;
        next->op_index[task]++;
        break;
    default: break;
    }
    return NULL;
}

/* The invariants of every reached state, and the final-state checks when nothing is enabled. */
static const char *model_check(const model_state *state, const uint32_t *actions, int action_count)
{
    int held = 0, txns = 0;
    for (int task = 0; task < TASK_COUNT; task++) {
        held += state->held_slabs[task];
        txns += state->holds_txn_slot[task];
    }
    if (state->free_slabs < 0 || held + state->free_slabs != SLAB_COUNT)
        return "grant pool does not add up (a slab was lost or lent)";
    if (state->free_txn_slots < 0 || txns + state->free_txn_slots != TXN_SLOT_COUNT)
        return "transaction slots do not add up";
    if (state->commit_reserve_owner > TASK_COUNT || state->system_reserve_owner > TASK_COUNT)
        return "reserve owner out of range";
    for (int task = 0; task < TASK_COUNT; task++) {
        int op_index = state->op_index[task];
        int rank;
        bool parked = true;
        if (op_index == INDEX_DONE || op_index == INDEX_ERROR) continue;
        rank = op_rank(task_program[task][op_index].op);
        for (int i = 0; i < action_count; i++)
            if ((int)(actions[i] / 3) == task) parked = false;
        if (rank > 0 && parked && held_rank(state, task) >= rank)
            return "a task waits for a resource while holding a later one";
    }
    if (action_count == 0) {
        for (int task = 0; task < TASK_COUNT; task++)
            if (state->op_index[task] != INDEX_DONE && state->op_index[task] != INDEX_ERROR)
                return "deadlock: no task can advance";
        if (state->free_slabs != SLAB_COUNT || state->free_txn_slots != TXN_SLOT_COUNT ||
            state->commit_reserve_owner != 0 || state->system_reserve_owner != 0)
            return "run ended without returning every slab, slot and reserve";
        if (state->system_txn_requested != state->system_txn_acked)
            return "system transaction requested but not acknowledged";
    }
    return NULL;
}

static void model_print(const model_state *before, uint32_t action)
{
    int task = (int)(action / 3);
    if (action % 3 == 1)
        printf("%s: the host returns the credit", task_name[task]);
    else if (action % 3 == 2)
        printf("%s: the worker collects the I/O completion", task_name[task]);
    else
        printf("%s: %s", task_name[task], op_name[task_program[task][before->op_index[task]].op]);
}

int main(void)
{
    model_state init = {.free_slabs = SLAB_COUNT, .free_txn_slots = TXN_SLOT_COUNT};
    uint32_t state_count = 0;
    int result = search_run(&init, &state_count);
    if (result == 0) printf("resource_waits: %u states explored, no violation\n", state_count);
    return result;
}
