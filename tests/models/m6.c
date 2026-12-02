/* M6 resources (24-testing.md). One worker (N = 1) runs every turn. A task waits for a
   resource by not being enabled, and for an event outside the engine (host credit, I/O
   completion, system-transaction ack) by its own sub-step. Sizes are scaled down: a pool of
   3 dynamic slabs instead of the arena, grants of 2 slabs (and one of 4 that cannot fit)
   instead of G_MIN = 13. The rank order of the resource waits is the one of 09-scheduler.md. */

#ifndef CN_MODEL_BROKEN
#define CN_MODEL_BROKEN 0
#endif

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

enum {
    NT = 6,
    POOL = 3,
    TXN_MAX = 2,
    PC_DONE = 14,
    PC_ERR = 15,
    MAX_OPS = 10,
    MAX_NODES = 1 << 20,
    HASH_SLOTS = 1 << 21,
};

enum op {
    OP_TXN, OP_GRANT, OP_RUN, OP_SYS, OP_IO, OP_HOST, OP_CTAKE, OP_CREL,
    OP_REL, OP_DONE, OP_WAITREQ, OP_SYSRES, OP_SYSDONE,
};

enum task { T_A, T_B, T_D, T_C, T_S, T_E };

struct step { int op; int n; };

static const struct step prog[NT][MAX_OPS] = {
    [T_A] = { {OP_TXN, 0}, {OP_GRANT, 2}, {OP_RUN, 0}, {OP_SYS, 0}, {OP_RUN, 0},
              {OP_REL, 0}, {OP_CTAKE, 0}, {OP_RUN, 0}, {OP_CREL, 0}, {OP_DONE, 0} },
    [T_B] = { {OP_TXN, 0}, {OP_GRANT, 2}, {OP_RUN, 0}, {OP_HOST, 0}, {OP_RUN, 0},
              {OP_REL, 0}, {OP_CTAKE, 0}, {OP_RUN, 0}, {OP_CREL, 0}, {OP_DONE, 0} },
    [T_D] = { {OP_GRANT, 2}, {OP_RUN, 0}, {OP_IO, 0}, {OP_REL, 0}, {OP_DONE, 0} },
    [T_C] = { {OP_RUN, 0}, {OP_IO, 0}, {OP_CTAKE, 0}, {OP_RUN, 0}, {OP_CREL, 0},
              {OP_DONE, 0} },
    [T_S] = { {OP_WAITREQ, 0}, {OP_SYSRES, 0}, {OP_CTAKE, 0}, {OP_RUN, 0}, {OP_CREL, 0},
              {OP_SYSDONE, 0}, {OP_DONE, 0} },
    [T_E] = { {OP_GRANT, POOL + 1}, {OP_DONE, 0} },
};

static const char *const task_name[NT] = {
    "statement A", "statement B", "drain D", "checkpoint C", "system transaction S",
    "statement E",
};

static const char *const op_name[] = {
    "takes an ordinary transaction slot", "takes its grant", "runs one turn",
    "asks for a system transaction and waits for its ack", "issues an I/O",
    "waits for host credit", "takes the commit reserve", "releases the commit reserve",
    "releases its grant", "finishes", "waits for a system transaction request",
    "takes the system transaction reserve", "acknowledges the system transaction",
};

struct state {
    int pc[NT], sub[NT], grant[NT], txn[NT];
    int pool, txn_free, c_owner, s_owner, sys_req, sys_done;
};

/* kind 0: the task's current op; 1: host returns credit; 2: worker collects an I/O. */
struct act { int task, kind; };

struct node { struct state s; int parent; struct act via; };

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

static int held_rank(const struct state *s, int t)
{
    int r = 0;
    if (s->txn[t]) r = 1;
    if (s->grant[t] > 0) r = 2;
    if (s->s_owner == t) r = 3;
    if (s->c_owner == t) r = 4;
    return r;
}

static bool worker_free(const struct state *s)
{
#if CN_MODEL_BROKEN
    /* Broken rule: a statement blocks the one worker until its system transaction is acknowledged, instead of parking (09-scheduler.md turn-boundary waits). */
    return !(s->sys_req && !s->sys_done);
#else
    (void)s;
    return true;
#endif
}

static int enabled_acts(const struct state *s, struct act *out)
{
    bool wf = worker_free(s);
    int n = 0;
    for (int t = 0; t < NT; t++) {
        int p = s->pc[t];
        int op, arg, kind = 0;
        bool ok;
        if (p == PC_DONE || p == PC_ERR) continue;
        op = prog[t][p].op;
        arg = prog[t][p].n;
        switch (op) {
        case OP_HOST: kind = s->sub[t] ? 1 : 0; ok = s->sub[t] ? true : wf; break;
        case OP_IO: kind = s->sub[t] ? 2 : 0; ok = wf; break;
        case OP_SYS: ok = wf && (s->sub[t] == 0 || s->sys_done); break;
        case OP_TXN: ok = wf && s->txn_free > 0; break;
        case OP_GRANT: ok = wf && (arg > POOL || s->pool >= arg); break;
        case OP_WAITREQ: ok = wf && s->sys_req; break;
        case OP_SYSRES: ok = wf && s->s_owner < 0; break;
        case OP_CTAKE: ok = wf && s->c_owner < 0; break;
        default: ok = wf; break;
        }
        if (ok) {
            out[n].task = t;
            out[n].kind = kind;
            n++;
        }
    }
    return n;
}

static void release_grant(struct state *o, int t)
{
    o->pool += o->grant[t];
    o->grant[t] = 0;
}

static void release_txn(struct state *o, int t)
{
    if (o->txn[t]) {
        o->txn[t] = 0;
        o->txn_free++;
    }
}

static void apply_act(const struct state *s, struct act a, struct state *o)
{
    int t = a.task;
    int p = s->pc[t];
    *o = *s;
    if (a.kind != 0) {
        o->sub[t] = 0;
        o->pc[t] = p + 1;
        return;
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
            o->pool -= prog[t][p].n;
            o->grant[t] = prog[t][p].n;
            o->pc[t]++;
        }
        break;
    case OP_RUN:
        o->pc[t]++;
        break;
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
    case OP_HOST:
        o->sub[t] = 1;
        break;
    case OP_REL:
        release_grant(o, t);
        o->pc[t]++;
        break;
    case OP_CTAKE:
        o->c_owner = t;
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
    case OP_WAITREQ:
        o->pc[t]++;
        break;
    case OP_SYSRES:
        o->s_owner = t;
        o->pc[t]++;
        break;
    case OP_SYSDONE:
        o->s_owner = -1;
        o->sys_done = 1;
        o->pc[t]++;
        break;
    default:
        break;
    }
}

/* Invariants of every reached state, and the final-state checks when nothing is enabled. */
static const char *check_state(const struct state *s, const struct act *acts, int na)
{
    int held = 0, txns = 0;
    for (int t = 0; t < NT; t++) {
        held += s->grant[t];
        txns += s->txn[t];
    }
    if (s->pool < 0 || held + s->pool != POOL)
        return "grant pool does not add up (a slab was lost or lent)";
    if (s->txn_free < 0 || txns + s->txn_free != TXN_MAX)
        return "transaction slots do not add up";
    if (s->c_owner < -1 || s->c_owner >= NT || s->s_owner < -1 || s->s_owner >= NT)
        return "reserve owner out of range";
    for (int t = 0; t < NT; t++) {
        int p = s->pc[t];
        int rank;
        bool parked = true;
        if (p == PC_DONE || p == PC_ERR) continue;
        rank = op_rank(prog[t][p].op);
        for (int i = 0; i < na; i++)
            if (acts[i].task == t) parked = false;
        if (rank > 0 && parked && held_rank(s, t) >= rank)
            return "a task waits for a resource while holding a later one";
    }
    if (na == 0) {
        for (int t = 0; t < NT; t++)
            if (s->pc[t] != PC_DONE && s->pc[t] != PC_ERR)
                return "deadlock: no task can advance";
        if (s->pool != POOL || s->txn_free != TXN_MAX || s->c_owner >= 0 || s->s_owner >= 0)
            return "run ended without returning every slab, slot and reserve";
        if (s->sys_req != s->sys_done)
            return "system transaction requested but not acknowledged";
    }
    return NULL;
}

static uint64_t pack(const struct state *s)
{
    uint64_t k = 0;
    int sh = 0;
    for (int t = 0; t < NT; t++, sh += 4) k |= (uint64_t)s->pc[t] << sh;
    for (int t = 0; t < NT; t++, sh += 1) k |= (uint64_t)s->sub[t] << sh;
    for (int t = 0; t < NT; t++, sh += 2) k |= (uint64_t)s->grant[t] << sh;
    for (int t = 0; t < NT; t++, sh += 1) k |= (uint64_t)s->txn[t] << sh;
    k |= (uint64_t)s->pool << sh;
    sh += 2;
    k |= (uint64_t)s->txn_free << sh;
    sh += 2;
    k |= (uint64_t)(s->c_owner + 1) << sh;
    sh += 3;
    k |= (uint64_t)(s->s_owner + 1) << sh;
    sh += 3;
    k |= (uint64_t)s->sys_req << sh;
    sh += 1;
    k |= (uint64_t)s->sys_done << sh;
    return k | (UINT64_C(1) << 63);
}

static bool seen_insert(uint64_t *table, uint64_t key)
{
    uint64_t mask = HASH_SLOTS - 1;
    uint64_t i = ((key * UINT64_C(0x9E3779B97F4A7C15)) >> 40) & mask;
    while (table[i] != 0) {
        if (table[i] == key) return false;
        i = (i + 1) & mask;
    }
    table[i] = key;
    return true;
}

static void print_act(const struct state *before, struct act a)
{
    int t = a.task;
    int p = before->pc[t];
    if (a.kind == 1)
        printf("%s: the host returns the credit", task_name[t]);
    else if (a.kind == 2)
        printf("%s: the worker collects the I/O completion", task_name[t]);
    else
        printf("%s: %s", task_name[t], op_name[prog[t][p].op]);
}

static int trace_fail(const struct node *nodes, int idx, const char *msg)
{
    static int path[MAX_NODES];
    int depth = 0;
    for (int i = idx; nodes[i].parent >= 0; i = nodes[i].parent) path[depth++] = i;
    printf("FAIL m6: %s\n", msg);
    printf("trace (%d steps):\n", depth);
    for (int k = depth - 1, n = 1; k >= 0; k--, n++) {
        int i = path[k];
        printf("  %3d. ", n);
        print_act(&nodes[nodes[i].parent].s, nodes[i].via);
        printf("\n");
    }
    return 1;
}

int main(void)
{
    static struct node nodes[MAX_NODES];
    static uint64_t seen[HASH_SLOTS];
    struct state init = {0};
    int head = 0, tail = 1;

    init.pool = POOL;
    init.txn_free = TXN_MAX;
    init.c_owner = -1;
    init.s_owner = -1;
    nodes[0].s = init;
    nodes[0].parent = -1;
    nodes[0].via.task = 0;
    nodes[0].via.kind = 0;
    seen_insert(seen, pack(&init));

    while (head < tail) {
        struct act acts[NT];
        int na = enabled_acts(&nodes[head].s, acts);
        const char *msg = check_state(&nodes[head].s, acts, na);
        if (msg) return trace_fail(nodes, head, msg);
        for (int i = 0; i < na; i++) {
            struct state ns;
            apply_act(&nodes[head].s, acts[i], &ns);
            if (!seen_insert(seen, pack(&ns))) continue;
            if (tail == MAX_NODES) {
                printf("FAIL m6: state table full at %d states\n", tail);
                return 2;
            }
            nodes[tail].s = ns;
            nodes[tail].parent = head;
            nodes[tail].via = acts[i];
            tail++;
        }
        head++;
    }
    printf("m6: %d states explored, no violation\n", tail);
    return 0;
}
