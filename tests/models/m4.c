/* M4 graph conflicts: the conflict table of 07-mvcc.md, dictionary interning and invariant 5.
   Three transactions. T0 and T1 each run one of eleven operations and may roll back; T2 writes
   one private key and must commit. Not modelled: index build gates, fast-path load, CREATE and
   CLEAR GRAPH, checkpoint and drain between steps, trim, the endpoint-guard trim case.
   Each install and each check is one atomic step; key guards are implicit in that. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef CN_MODEL_BROKEN
#define CN_MODEL_BROKEN 0
#endif

#define NTX 3u
#define NKEY 14u
#define MAXV 3u
#define MAXACT 32u
#define NONE32 0xFFFFFFFFu
/* Sizes: about 0.5 GB for the state queue at CAP; the search stops with an error above it. */
#define CAP (1u << 22)
#define HCAP (1u << 23)

enum { K_N1, K_N2, K_P1, K_E0, K_E1, K_UK, K_PAR, K_CH0, K_CH1, K_GR, K_Q0, K_Q1, K_X, K_DICT };
enum { PH_IDLE, PH_RUN, PH_COMMIT, PH_ABORT };
enum { OP_EDGE, OP_N1DEL, OP_N2DEL, OP_SETP, OP_LBLRM, OP_UKINS, OP_CHILD, OP_PDEL, OP_QINS, OP_GDROP,
       OP_INTERN, OP_X, OP_COUNT };
enum { ST_WN1, ST_WN2, ST_WP1, ST_WUK, ST_WPAR, ST_WGR, ST_WX, ST_WDICT, ST_WEOWN, ST_WCHOWN, ST_WQOWN,
       ST_WQ0, ST_WQ1, ST_CHECK, ST_LOOKUP, ST_END };
enum { ACT_BEGIN, ACT_STEP, ACT_COMMIT, ACT_ROLLBACK };
enum { CK_OK, CK_CONFLICT, CK_ABORT };

/* Node record: bit 0 alive, bit 1 carries the label the edge type requires. */
static const uint8_t base[NKEY] = {3, 1, 1, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0};

static const uint8_t prog[OP_COUNT][5] = {
    [OP_EDGE] = {ST_WEOWN, ST_CHECK, ST_END},
    [OP_N1DEL] = {ST_WN1, ST_WP1, ST_CHECK, ST_END},
    [OP_N2DEL] = {ST_WN2, ST_CHECK, ST_END},
    [OP_SETP] = {ST_WP1, ST_WN1, ST_END},
    [OP_LBLRM] = {ST_WN1, ST_CHECK, ST_END},
    [OP_UKINS] = {ST_WUK, ST_CHECK, ST_END},
    [OP_CHILD] = {ST_WCHOWN, ST_CHECK, ST_END},
    [OP_PDEL] = {ST_WPAR, ST_CHECK, ST_END},
    [OP_QINS] = {ST_WQOWN, ST_CHECK, ST_END},
    [OP_GDROP] = {ST_WGR, ST_WQ0, ST_WQ1, ST_CHECK, ST_END},
    [OP_INTERN] = {ST_LOOKUP, ST_WDICT, ST_END},
    [OP_X] = {ST_WX, ST_END},
};

/* Pairs whose operations conflict in the table of 07-mvcc.md, or share a key. Both orders apply. */
static const uint8_t conflict_pairs[][2] = {
    {OP_EDGE, OP_N1DEL},   {OP_EDGE, OP_N2DEL},   {OP_EDGE, OP_LBLRM},
    {OP_N1DEL, OP_N1DEL},  {OP_N1DEL, OP_SETP},   {OP_N1DEL, OP_LBLRM},   {OP_SETP, OP_SETP},
    {OP_SETP, OP_LBLRM},   {OP_LBLRM, OP_LBLRM},  {OP_N2DEL, OP_N2DEL},   {OP_UKINS, OP_UKINS},
    {OP_CHILD, OP_PDEL},   {OP_PDEL, OP_PDEL},    {OP_QINS, OP_GDROP},    {OP_GDROP, OP_GDROP},
    {OP_INTERN, OP_INTERN},
};

static const char *const opname[OP_COUNT] = {
    "edge insert", "node 1 delete", "node 2 delete", "set property", "label removal", "unique insert",
    "child insert", "parent delete", "quad insert", "graph drop", "intern", "plain write",
};

static const char *const stepname[ST_END + 1] = {
    "write node 1", "write node 2", "write property", "write unique key", "write parent", "write graph",
    "write plain key", "write dictionary entry", "write edge", "write child", "write quad",
    "tombstone quad 0", "tombstone quad 1", "check",
    "lookup dictionary", "end",
};

typedef struct {
    uint8_t ph[NTX], op[NTX], pc[NTX], snap[NTX], csn[NTX], got[NTX];
    uint8_t clock;
    uint8_t nver[NKEY];
    uint8_t wr[NKEY][MAXV], val[NKEY][MAXV];
} state;

static bool conflicts(uint8_t a, uint8_t b) {
    for (size_t i = 0; i < sizeof conflict_pairs / sizeof conflict_pairs[0]; i++) {
        if ((conflict_pairs[i][0] == a && conflict_pairs[i][1] == b) ||
            (conflict_pairs[i][0] == b && conflict_pairs[i][1] == a))
            return true;
    }
    return false;
}

/* The value transaction r sees for key k: its own version, or the newest version committed at or before its snapshot. */
static uint8_t view(const state *s, uint8_t r, uint8_t k) {
    for (int i = s->nver[k]; i > 0; i--) {
        uint8_t w = s->wr[k][i - 1];
        if (w == r || (s->ph[w] == PH_COMMIT && s->csn[w] <= s->snap[r]))
            return s->val[k][i - 1];
    }
    return base[k];
}

/* The newest committed value of k, whatever the snapshot: used by dictionary lookups and by invariant 5. */
static uint8_t latest(const state *s, uint8_t k) {
    uint8_t v = base[k], best = 0;
    for (uint8_t i = 0; i < s->nver[k]; i++) {
        uint8_t w = s->wr[k][i];
        if (s->ph[w] == PH_COMMIT && s->csn[w] > best) {
            best = s->csn[w];
            v = s->val[k][i];
        }
    }
    return v;
}

static uint8_t count_present(const state *s, uint8_t k) {
    uint8_t n = (uint8_t)(base[k] != 0);
    for (uint8_t i = 0; i < s->nver[k]; i++) {
        if (s->ph[s->wr[k][i]] == PH_COMMIT && s->val[k][i] != 0)
            n++;
    }
    return n;
}

/* A version of another transaction that t's write or check must respect: still running, or committed after t's snapshot. */
static bool blocks(const state *s, uint8_t t, uint8_t w) {
    return w != t && (s->ph[w] == PH_RUN || (s->ph[w] == PH_COMMIT && s->csn[w] > s->snap[t]));
}

static bool same_key_block(const state *s, uint8_t t, uint8_t k, uint8_t *who) {
    if (s->nver[k] == 0)
        return false;
    uint8_t w = s->wr[k][s->nver[k] - 1];
    *who = w;
    return blocks(s, t, w);
}

static bool other_live(const state *s, uint8_t t, uint8_t k, uint8_t *who) {
    for (uint8_t i = 0; i < s->nver[k]; i++) {
        if (blocks(s, t, s->wr[k][i])) {
            *who = s->wr[k][i];
            return true;
        }
    }
    return false;
}

/* A node version that deletes the node or drops the label the edge type requires. A property-only version is not one. */
static bool endpoint_broken(uint8_t k, uint8_t v) {
    return k == K_N1 ? (v & 3u) != 3u : (v & 1u) == 0;
}

static bool other_breaking(const state *s, uint8_t t, uint8_t k, uint8_t *who) {
    for (uint8_t i = 0; i < s->nver[k]; i++) {
        if (blocks(s, t, s->wr[k][i]) && endpoint_broken(k, s->val[k][i])) {
            *who = s->wr[k][i];
            return true;
        }
    }
    return false;
}

static bool edge_visible(const state *s, uint8_t t) {
    return view(s, t, K_E0) == 1 || view(s, t, K_E1) == 1;
}

static bool pre_ok(const state *s, uint8_t t, uint8_t op) {
    switch (op) {
    case OP_EDGE: return (view(s, t, K_N1) & 3) == 3 && (view(s, t, K_N2) & 1) != 0;
    case OP_N1DEL: return (view(s, t, K_N1) & 1) != 0;
    case OP_N2DEL: return (view(s, t, K_N2) & 1) != 0;
    case OP_SETP: return (view(s, t, K_N1) & 1) != 0 && view(s, t, K_P1) == 1;
    case OP_LBLRM: return (view(s, t, K_N1) & 3) == 3;
    case OP_CHILD:
    case OP_PDEL: return view(s, t, K_PAR) == 1;
    case OP_QINS:
    case OP_GDROP: return view(s, t, K_GR) == 1;
    default: return true;
    }
}

static uint8_t value_for(const state *s, uint8_t t, uint8_t op, uint8_t k) {
    switch (op) {
    case OP_SETP: return view(s, t, k);
    case OP_LBLRM: return (uint8_t)(view(s, t, K_N1) & 1u);
    case OP_INTERN: return (uint8_t)(t + 1u);
    case OP_N1DEL:
    case OP_N2DEL:
    case OP_PDEL:
    case OP_GDROP: return 0;
    default: return 1;
    }
}

static uint8_t key_of(uint8_t code, uint8_t t) {
    switch (code) {
    case ST_WN1: return K_N1;
    case ST_WN2: return K_N2;
    case ST_WP1: return K_P1;
    case ST_WUK: return K_UK;
    case ST_WPAR: return K_PAR;
    case ST_WGR: return K_GR;
    case ST_WX: return K_X;
    case ST_WDICT: return K_DICT;
    case ST_WQ0: return K_Q0;
    case ST_WQ1: return K_Q1;
    case ST_WEOWN: return (uint8_t)(t == 0 ? K_E0 : K_E1);
    case ST_WCHOWN: return (uint8_t)(t == 0 ? K_CH0 : K_CH1);
    default: return (uint8_t)(t == 0 ? K_Q0 : K_Q1);
    }
}

static uint8_t endpos(uint8_t op) {
    uint8_t e = 0;
    while (prog[op][e] != ST_END)
        e++;
    return e;
}

/* The checks run after the writes of the operation, so each side writes before it reads the other. */
static int check(const state *s, uint8_t t, uint8_t op, uint8_t *who) {
    switch (op) {
    case OP_EDGE:
        if (other_breaking(s, t, K_N1, who) || other_breaking(s, t, K_N2, who))
            return CK_CONFLICT;
        return CK_OK;
    case OP_N1DEL:
    case OP_N2DEL:
    case OP_LBLRM:
        if (edge_visible(s, t))
            return CK_ABORT;
#if CN_MODEL_BROKEN
        /* broken: a node delete skips its KS_OUT/KS_IN check, so a concurrent relationship can commit to a deleted end node */
        if (op != OP_LBLRM)
            return CK_OK;
#endif
        if (other_live(s, t, K_E0, who) || other_live(s, t, K_E1, who))
            return CK_CONFLICT;
        return CK_OK;
    case OP_UKINS:
        /* A value held by a committed, undeleted element is a duplicate whatever the snapshot. */
        if (latest(s, K_UK) == 1)
            return CK_ABORT;
        if (other_live(s, t, K_UK, who))
            return CK_CONFLICT;
        return CK_OK;
    case OP_CHILD:
        if (other_live(s, t, K_PAR, who))
            return CK_CONFLICT;
        return CK_OK;
    case OP_PDEL:
        if (view(s, t, K_CH0) == 1 || view(s, t, K_CH1) == 1)
            return CK_ABORT;
        if (other_live(s, t, K_CH0, who) || other_live(s, t, K_CH1, who))
            return CK_CONFLICT;
        return CK_OK;
    case OP_QINS:
        if (other_live(s, t, K_GR, who))
            return CK_CONFLICT;
        return CK_OK;
    case OP_GDROP:
        if (other_live(s, t, K_Q0, who) || other_live(s, t, K_Q1, who))
            return CK_CONFLICT;
        return CK_OK;
    default: return CK_OK;
    }
}

static void install(state *s, uint8_t t, uint8_t k, uint8_t v) {
    uint8_t n = s->nver[k];
    s->wr[k][n] = t;
    s->val[k][n] = v;
    s->nver[k] = (uint8_t)(n + 1u);
}

/* Rollback removes the transaction's versions, so an aborted version never affects a later check. */
static void abort_txn(state *s, uint8_t t) {
    s->ph[t] = PH_ABORT;
    for (uint8_t k = 0; k < NKEY; k++) {
        uint8_t n = 0;
        for (uint8_t i = 0; i < s->nver[k]; i++) {
            if (s->wr[k][i] != t) {
                s->wr[k][n] = s->wr[k][i];
                s->val[k][n] = s->val[k][i];
                n++;
            }
        }
        for (uint8_t i = n; i < s->nver[k]; i++) {
            s->wr[k][i] = 0;
            s->val[k][i] = 0;
        }
        s->nver[k] = n;
    }
}

/* A conflict is legal only between operations the table names; anything else is a false conflict. */
static const char *conflict_result(const state *s, uint8_t t, uint8_t who) {
    if (conflicts(s->op[t], s->op[who]))
        return NULL;
    return "conflict between operations the conflict table does not relate";
}

static const char *apply(const state *in, uint8_t kind, uint8_t t, uint8_t arg, state *out) {
    *out = *in;
    if (kind == ACT_BEGIN) {
        out->ph[t] = PH_RUN;
        out->op[t] = arg;
        out->pc[t] = 0;
        out->snap[t] = in->clock;
        return NULL;
    }
    if (kind == ACT_COMMIT) {
        out->clock++;
        out->ph[t] = PH_COMMIT;
        out->csn[t] = out->clock;
        return NULL;
    }
    if (kind == ACT_ROLLBACK) {
        abort_txn(out, t);
        return NULL;
    }

    uint8_t op = in->op[t];
    uint8_t code = prog[op][in->pc[t]];
    if (code == ST_LOOKUP) {
        uint8_t v = latest(in, K_DICT);
        if (v != 0) {
            out->got[t] = v;
            out->pc[t] = endpos(op);
        } else {
            out->pc[t]++;
        }
        return NULL;
    }
    if (code == ST_CHECK) {
        uint8_t who = 0;
        int r = check(in, t, op, &who);
        if (r == CK_OK) {
            out->pc[t]++;
        } else if (r == CK_ABORT) {
            abort_txn(out, t);
        } else {
            const char *e = conflict_result(in, t, who);
            if (e != NULL)
                return e;
            abort_txn(out, t);
        }
        return NULL;
    }

    if (in->pc[t] == 0 && !pre_ok(in, t, op)) {
        abort_txn(out, t);
        return NULL;
    }
    uint8_t k = key_of(code, t);
    uint8_t who = 0;
    if (same_key_block(in, t, k, &who)) {
        const char *e = conflict_result(in, t, who);
        if (e != NULL)
            return e;
        if (op == OP_INTERN) {
            /* Dictionary interning retries from the lookup with a new snapshot, as a system transaction does. */
            out->pc[t] = 0;
            out->snap[t] = in->clock;
            return NULL;
        }
        abort_txn(out, t);
        return NULL;
    }
    uint8_t v = value_for(in, t, op, k);
    install(out, t, k, v);
    if (op == OP_INTERN)
        out->got[t] = v;
    out->pc[t]++;
    return NULL;
}

static bool wrote(const state *s, uint8_t t) {
    for (uint8_t k = 0; k < NKEY; k++) {
        for (uint8_t i = 0; i < s->nver[k]; i++) {
            if (s->wr[k][i] == t)
                return true;
        }
    }
    return false;
}

static const char *invariants(const state *s) {
    if (s->ph[2] == PH_ABORT)
        return "non-conflicting writer was aborted";

    for (uint8_t a = 0; a < NTX; a++) {
        for (uint8_t b = 0; b < NTX; b++) {
            if (a == b || s->ph[a] != PH_COMMIT || s->ph[b] != PH_COMMIT || s->csn[a] >= s->csn[b])
                continue;
            if (s->snap[b] < s->csn[a] && wrote(s, a) && wrote(s, b) && conflicts(s->op[a], s->op[b]))
                return "two conflicting transactions both committed";
        }
    }

    uint8_t n1 = latest(s, K_N1), n2 = latest(s, K_N2), p1 = latest(s, K_P1);
    uint8_t par = latest(s, K_PAR), gr = latest(s, K_GR);
    for (uint8_t k = K_E0; k <= K_E1; k++) {
        if (latest(s, k) == 1 && !((n1 & 3) == 3 && (n2 & 1) != 0))
            return "relationship committed without its end nodes or their label";
    }
    if (p1 == 1 && (n1 & 1) == 0)
        return "property committed on a missing node";
    for (uint8_t k = K_CH0; k <= K_CH1; k++) {
        if (latest(s, k) == 1 && par != 1)
            return "child committed without its parent";
    }
    for (uint8_t k = K_Q0; k <= K_Q1; k++) {
        if (latest(s, k) == 1 && gr != 1)
            return "quad committed into a dropped graph";
    }
    if (count_present(s, K_UK) > 1)
        return "two live elements hold one unique key value";
    if (count_present(s, K_DICT) > 1)
        return "one dictionary entry committed with two ids";
    for (uint8_t t = 0; t < NTX; t++) {
        if (s->ph[t] == PH_COMMIT && s->op[t] == OP_INTERN && s->got[t] != latest(s, K_DICT))
            return "a committed transaction holds an id other than the entry's";
    }
    return NULL;
}

static unsigned enum_actions(const state *s, uint8_t out[MAXACT][3]) {
    unsigned n = 0;
    for (uint8_t t = 0; t < NTX; t++) {
        if (s->ph[t] == PH_IDLE) {
            uint8_t first = t < 2 ? 0 : OP_X;
            uint8_t last = t < 2 ? OP_INTERN : OP_X;
            for (uint8_t op = first; op <= last; op++) {
                out[n][0] = ACT_BEGIN;
                out[n][1] = t;
                out[n][2] = op;
                n++;
            }
        } else if (s->ph[t] == PH_RUN) {
            if (prog[s->op[t]][s->pc[t]] == ST_END) {
                out[n][0] = ACT_COMMIT;
                out[n][1] = t;
                out[n][2] = 0;
                n++;
            } else {
                out[n][0] = ACT_STEP;
                out[n][1] = t;
                out[n][2] = prog[s->op[t]][s->pc[t]];
                n++;
            }
            if (t < 2) {
                out[n][0] = ACT_ROLLBACK;
                out[n][1] = t;
                out[n][2] = 0;
                n++;
            }
        }
    }
    return n;
}

static void act_name(const uint8_t a[3], char *buf, size_t len) {
    switch (a[0]) {
    case ACT_BEGIN: snprintf(buf, len, "T%u begin %s", (unsigned)a[1], opname[a[2]]); break;
    case ACT_STEP: snprintf(buf, len, "T%u %s", (unsigned)a[1], stepname[a[2]]); break;
    case ACT_COMMIT: snprintf(buf, len, "T%u commit", (unsigned)a[1]); break;
    default: snprintf(buf, len, "T%u rollback", (unsigned)a[1]); break;
    }
}

static uint32_t hash_state(const state *s) {
    const uint8_t *p = (const uint8_t *)s;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < sizeof *s; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

/* Returns the table slot: the match if found, else the empty slot where the state goes. */
static uint32_t probe(const uint32_t *tab, const state *q, const state *s, bool *found) {
    uint32_t h = hash_state(s) & (HCAP - 1u);
    for (;;) {
        uint32_t e = tab[h];
        if (e == NONE32) {
            *found = false;
            return h;
        }
        if (memcmp(&q[e], s, sizeof *s) == 0) {
            *found = true;
            return h;
        }
        h = (h + 1u) & (HCAP - 1u);
    }
}

static void report(const uint8_t (*act)[3], const uint32_t *par, uint32_t from, const uint8_t *extra,
                   const char *msg) {
    uint32_t depth = 0;
    for (uint32_t i = from; i != NONE32; i = par[i])
        depth++;
    uint32_t *chain = malloc((depth + 1u) * sizeof *chain);
    if (chain == NULL)
        exit(1);
    uint32_t j = 0;
    for (uint32_t i = from; i != NONE32; i = par[i])
        chain[j++] = i;
    printf("violation: %s\n", msg);
    printf("trace:\n");
    unsigned steps = 0;
    char buf[96];
    for (uint32_t k = j; k-- > 0;) {
        if (chain[k] == 0)
            continue;
        act_name(act[chain[k]], buf, sizeof buf);
        printf("  %u. %s\n", ++steps, buf);
    }
    if (extra != NULL) {
        act_name(extra, buf, sizeof buf);
        printf("  %u. %s\n", ++steps, buf);
    }
    printf("trace length: %u\n", steps);
    free(chain);
    exit(1);
}

int main(void) {
    state *q = calloc(CAP, sizeof *q);
    uint32_t *par = calloc(CAP, sizeof *par);
    uint8_t(*act)[3] = calloc(CAP, sizeof *act);
    uint32_t *tab = malloc(HCAP * sizeof *tab);
    if (q == NULL || par == NULL || act == NULL || tab == NULL) {
        puts("out of memory");
        return 1;
    }
    memset(tab, 0xFF, HCAP * sizeof *tab);

    state init;
    memset(&init, 0, sizeof init);
    q[0] = init;
    par[0] = NONE32;
    bool found = false;
    tab[probe(tab, q, &init, &found)] = 0;
    uint32_t nq = 1;

    for (uint32_t head = 0; head < nq; head++) {
        state cur = q[head];
        uint8_t acts[MAXACT][3];
        unsigned na = enum_actions(&cur, acts);
        if (na == 0 && cur.ph[2] != PH_COMMIT)
            report(act, par, head, NULL, "search ended with the non-conflicting writer not committed");
        for (unsigned i = 0; i < na; i++) {
            state nxt;
            const char *err = apply(&cur, acts[i][0], acts[i][1], acts[i][2], &nxt);
            if (err == NULL)
                err = invariants(&nxt);
            if (err != NULL)
                report(act, par, head, acts[i], err);
            uint32_t slot = probe(tab, q, &nxt, &found);
            if (found)
                continue;
            if (nq >= CAP) {
                puts("state space exceeds the queue; shrink the model");
                return 1;
            }
            q[nq] = nxt;
            tab[slot] = nq;
            par[nq] = head;
            memcpy(act[nq], acts[i], 3);
            nq++;
        }
    }

    printf("m4 graph conflicts: %u states explored, invariants checked in every state, no violation\n", nq);
    free(q);
    free(par);
    free(act);
    free(tab);
    return 0;
}
