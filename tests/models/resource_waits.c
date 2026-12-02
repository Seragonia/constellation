/* Resource waits on one worker: a waiting task parks instead of blocking the worker. */
#include <stdbool.h>
#include <stdint.h>

enum { NT = 6, POOL = 3, TXN_MAX = 2, PC_DONE = 14, PC_ERR = 15, MAX_OPS = 10 };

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
    uint8_t op, n;
} prog[NT][MAX_OPS] = {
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
    [T_E] = {{OP_GRANT, POOL + 1}, {OP_DONE, 0}},
};

static const char *const task_name[NT] = {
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
    int8_t pc[NT], sub[NT], grant[NT], txn[NT];
    int8_t pool, txn_free, c_owner, s_owner, sys_req, sys_done;
} model_state;

/* An action is task * 3 + kind. Kind 0: the task's current op; 1: host returns credit; 2: worker collects an I/O. */
#define MODEL_NAME       "resource_waits"
#define MODEL_MAX_ACTS   NT
#define MODEL_MAX_STATES (1u << 20)
#include "state_search.h"

static int op_rank(int op)
{
    switch (op) {
    case OP_TXN: return 1;
    case OP_GRANT: return 2;
    case OP_SYSRES: return 3;
    case OP_CTAKE: return 4;
    default: return 0;
    }
}

static int held_rank(const model_state *s, int t)
{
    int r = 0;
    if (s->txn[t]) r = 1;
    if (s->grant[t] > 0) r = 2;
    if (s->s_owner == t) r = 3;
    if (s->c_owner == t) r = 4;
    return r;
}

static bool worker_free(const model_state *s)
{
#if CN_MODEL_BROKEN
    /* Broken rule: a statement blocks the one worker until its system transaction is acknowledged, instead of parking.
     */
    return !(s->sys_req && !s->sys_done);
#else
    (void)s;
    return true;
#endif
}

static int model_acts(const model_state *s, uint32_t *out)
{
    bool wf = worker_free(s);
    int n = 0;
    for (int t = 0; t < NT; t++) {
        int p = s->pc[t], arg, kind = 0;
        bool ok;
        if (p == PC_DONE || p == PC_ERR) continue;
        arg = prog[t][p].n;
        switch (prog[t][p].op) {
        case OP_HOST:
            kind = s->sub[t] ? 1 : 0;
            ok = s->sub[t] || wf;
            break;
        case OP_IO:
            kind = s->sub[t] ? 2 : 0;
            ok = wf;
            break;
        case OP_SYS: ok = wf && (s->sub[t] == 0 || s->sys_done); break;
        case OP_TXN: ok = wf && s->txn_free > 0; break;
        case OP_GRANT: ok = wf && (arg > POOL || s->pool >= arg); break;
        case OP_WAITREQ: ok = wf && s->sys_req; break;
        case OP_SYSRES: ok = wf && s->s_owner < 0; break;
        case OP_CTAKE: ok = wf && s->c_owner < 0; break;
        default: ok = wf; break;
        }
        if (ok) out[n++] = (uint32_t)(t * 3 + kind);
    }
    return n;
}

static void release_grant(model_state *o, int t)
{
    o->pool += o->grant[t];
    o->grant[t] = 0;
}

static void release_txn(model_state *o, int t)
{
    if (o->txn[t]) {
        o->txn[t] = 0;
        o->txn_free++;
    }
}

static const char *model_apply(const model_state *s, uint32_t a, model_state *o)
{
    int t = (int)(a / 3), p = s->pc[t];
    *o = *s;
    if (a % 3 != 0) {
        o->sub[t] = 0;
        o->pc[t] = (int8_t)(p + 1);
        return NULL;
    }
    switch (prog[t][p].op) {
    case OP_TXN:
        o->txn[t] = 1;
        o->txn_free--;
        o->pc[t]++;
        break;
    case OP_GRANT:
        if (prog[t][p].n > POOL) {
            release_grant(o, t);
            release_txn(o, t);
            o->pc[t] = PC_ERR;
        } else {
            o->pool = (int8_t)(o->pool - prog[t][p].n);
            o->grant[t] = (int8_t)prog[t][p].n;
            o->pc[t]++;
        }
        break;
    case OP_RUN: o->pc[t]++; break;
    case OP_SYS:
        if (s->sub[t] == 0) {
            o->sub[t] = 1;
            o->sys_req = 1;
        } else {
            o->sub[t] = 0;
            o->pc[t]++;
        }
        break;
    case OP_IO:
    case OP_HOST: o->sub[t] = 1; break;
    case OP_REL:
        release_grant(o, t);
        o->pc[t]++;
        break;
    case OP_CTAKE:
        o->c_owner = (int8_t)t;
        o->pc[t]++;
        break;
    case OP_CREL:
        o->c_owner = -1;
        o->pc[t]++;
        break;
    case OP_DONE:
        release_grant(o, t);
        release_txn(o, t);
        o->pc[t] = PC_DONE;
        break;
    case OP_WAITREQ: o->pc[t]++; break;
    case OP_SYSRES:
        o->s_owner = (int8_t)t;
        o->pc[t]++;
        break;
    case OP_SYSDONE:
        o->s_owner = -1;
        o->sys_done = 1;
        o->pc[t]++;
        break;
    default: break;
    }
    return NULL;
}

/* Invariants of every reached state, and the final-state checks when nothing is enabled. */
static const char *model_check(const model_state *s, const uint32_t *acts, int na)
{
    int held = 0, txns = 0;
    for (int t = 0; t < NT; t++) {
        held += s->grant[t];
        txns += s->txn[t];
    }
    if (s->pool < 0 || held + s->pool != POOL) return "grant pool does not add up (a slab was lost or lent)";
    if (s->txn_free < 0 || txns + s->txn_free != TXN_MAX) return "transaction slots do not add up";
    if (s->c_owner < -1 || s->c_owner >= NT || s->s_owner < -1 || s->s_owner >= NT) return "reserve owner out of range";
    for (int t = 0; t < NT; t++) {
        int p = s->pc[t];
        int rank;
        bool parked = true;
        if (p == PC_DONE || p == PC_ERR) continue;
        rank = op_rank(prog[t][p].op);
        for (int i = 0; i < na; i++)
            if ((int)(acts[i] / 3) == t) parked = false;
        if (rank > 0 && parked && held_rank(s, t) >= rank)
            return "a task waits for a resource while holding a later one";
    }
    if (na == 0) {
        for (int t = 0; t < NT; t++)
            if (s->pc[t] != PC_DONE && s->pc[t] != PC_ERR) return "deadlock: no task can advance";
        if (s->pool != POOL || s->txn_free != TXN_MAX || s->c_owner >= 0 || s->s_owner >= 0)
            return "run ended without returning every slab, slot and reserve";
        if (s->sys_req != s->sys_done) return "system transaction requested but not acknowledged";
    }
    return NULL;
}

static void model_print(const model_state *before, uint32_t a)
{
    int t = (int)(a / 3);
    if (a % 3 == 1)
        printf("%s: the host returns the credit", task_name[t]);
    else if (a % 3 == 2)
        printf("%s: the worker collects the I/O completion", task_name[t]);
    else
        printf("%s: %s", task_name[t], op_name[prog[t][before->pc[t]].op]);
}

int main(void)
{
    model_state init = {.pool = POOL, .txn_free = TXN_MAX, .c_owner = -1, .s_owner = -1};
    uint32_t n = 0;
    int r = search_run(&init, &n);
    if (r == 0) printf("resource_waits: %u states explored, no violation\n", n);
    return r;
}
