/* Model M2 (24-testing.md): commit queue, batches, serializable validation, publication and
 * checkpoint commits. Sizes: 3 transactions, 4 keys, batches of at most 2 log blocks, each
 * transaction logs 1 or 2 blocks. Four configurations; each is searched to exhaustion. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef CN_MODEL_BROKEN
#define CN_MODEL_BROKEN 0
#endif

enum {
    NT = 3,
    NK = 4,
    MAXQ = NT,
    BBMAX = 2,
    NCFG = 4,
    MAX_STATES = 1 << 21,
    TAB_SIZE = 1 << 22,
};

enum { K_X, K_Y, K_Z, K_CAT };
#define KEY(k) ((uint8_t)(1u << (k)))

enum { ISO_SNAP, ISO_SER };
enum { PH_NONE, PH_ACTIVE, PH_QUEUED, PH_BATCH, PH_COMMITTING, PH_COMMITTED, PH_ABORTED };
enum { LD_IDLE, LD_ACCEPT, LD_P4, LD_P5, LD_CKPT, LD_PUBLISH };
enum {
    A_BEGIN,
    A_COMMIT,
    A_TAKE,
    A_ACCEPT,
    A_ACCEPT_FAIL,
    A_END_ACCEPT,
    A_P4_OK,
    A_P4_FAIL,
    A_P5_OK,
    A_P5_FAIL,
    A_PUBLISH,
    A_CKPT_OK,
    A_CKPT_FAIL_OLD,
    A_CKPT_FAIL_NEW,
    A_CHECKPOINT,
    A_NKIND
};

typedef struct {
    const char *name;
    uint8_t iso[NT];
    uint8_t rs[NT];
    uint8_t ws[NT];
    uint8_t ck[NT];
} Cfg;

static const Cfg cfgs[NCFG] = {
    { "serializable, write skew in one batch",
      { ISO_SER, ISO_SER, ISO_SER },
      { KEY(K_Y), KEY(K_X), KEY(K_CAT) },
      { KEY(K_X), KEY(K_Y), KEY(K_Z) },
      { 0, 0, 0 } },
    { "serializable, catalog change between reads and commit",
      { ISO_SER, ISO_SER, ISO_SER },
      { KEY(K_CAT), 0, KEY(K_X) },
      { KEY(K_X), KEY(K_CAT), KEY(K_Z) },
      { 0, 1, 0 } },
    { "mixed isolation, history Q31",
      { ISO_SER, ISO_SNAP, ISO_SNAP },
      { KEY(K_X), KEY(K_Y), 0 },
      { KEY(K_Y), KEY(K_X), KEY(K_Z) },
      { 0, 0, 0 } },
    { "mixed isolation, checkpoint-path commit",
      { ISO_SNAP, ISO_SER, ISO_SNAP },
      { KEY(K_Y), KEY(K_X), KEY(K_CAT) },
      { KEY(K_X), KEY(K_Y), KEY(K_Z) },
      { 0, 1, 0 } },
};

typedef struct {
    uint8_t ph[NT];
    uint8_t snap[NT];
    uint8_t vcap[NT];
    uint8_t size[NT];
    uint8_t csn[NT];
    uint8_t seen[NT][NK];
    uint8_t q[MAXQ];
    uint8_t qn;
    uint8_t bt[MAXQ];
    uint8_t bn;
    uint8_t bproc;
    uint8_t pub;
    uint8_t next;
    uint8_t halted;
    uint8_t ldr;
    uint8_t ckpt_csn;
    uint8_t img;
} State;

typedef struct {
    uint8_t kind;
    uint8_t t;
    uint8_t arg;
} Act;

static const char *MSG_PREFIX = "published commits are not a prefix of csn order";
static const char *MSG_CSN = "csn numbers are not consecutive";
static const char *MSG_SNAP_ABOVE = "snapshot above published_csn";
static const char *MSG_SNAP_READ = "snapshot read differs from the visible version";
static const char *MSG_CKPT = "checkpoint image is not the commits up to ckpt_csn";
static const char *MSG_OUTCOME = "outcome reports committed before publication";
static const char *MSG_SERIAL = "committed history is not serial in csn order";

static int uses_t(int kind) {
    return kind == A_BEGIN || kind == A_COMMIT || kind == A_ACCEPT || kind == A_ACCEPT_FAIL;
}

static int is_assigned(uint8_t ph) {
    return ph == PH_COMMITTING || ph == PH_COMMITTED;
}

static uint8_t visible(const Cfg *c, const State *s, uint8_t snap, int k) {
    uint8_t best = 0;
    uint8_t bestcsn = 0;
    for (int u = 0; u < NT; u++) {
        if (s->ph[u] == PH_COMMITTED && (c->ws[u] & KEY(k)) && s->csn[u] <= snap &&
            s->csn[u] > bestcsn) {
            bestcsn = s->csn[u];
            best = (uint8_t)(u + 1);
        }
    }
    return best;
}

static uint8_t image_mask(const State *s, uint8_t upto) {
    uint8_t m = 0;
    for (int u = 0; u < NT; u++) {
        if (is_assigned(s->ph[u]) && s->csn[u] >= 1 && s->csn[u] <= upto) {
            m = (uint8_t)(m | (1u << u));
        }
    }
    return m;
}

static int pre_conflict(const Cfg *c, const State *s, int t) {
    for (int u = 0; u < NT; u++) {
        if (u != t && s->ph[u] == PH_COMMITTED && s->csn[u] > s->snap[t] &&
            s->csn[u] <= s->pub && (c->ws[u] & c->rs[t])) {
            return 1;
        }
    }
    return 0;
}

static int valid(const Cfg *c, const State *s, int t) {
    if (c->iso[t] == ISO_SNAP) {
        return 1;
    }
    for (int u = 0; u < NT; u++) {
        if (u == t) {
            continue;
        }
        /* Broken rule: P3 validates against published commits only, so an entry does not
         * see the earlier entries of its own batch (07-mvcc.md, Serializable transactions). */
#if CN_MODEL_BROKEN
        int in_scope = s->ph[u] == PH_COMMITTED;
#else
        int in_scope = is_assigned(s->ph[u]);
#endif
        if (in_scope && s->csn[u] > s->vcap[t] && (c->ws[u] & c->rs[t])) {
            return 0;
        }
    }
    return 1;
}

static int can(const Cfg *c, const State *s, Act a) {
    int t = a.t;
    switch (a.kind) {
    case A_BEGIN:
        return s->ph[t] == PH_NONE;
    case A_COMMIT:
        return s->ph[t] == PH_ACTIVE;
    case A_TAKE:
        return s->ldr == LD_IDLE && !s->halted && s->qn > 0;
    case A_ACCEPT:
        return s->ldr == LD_ACCEPT && s->bproc < s->bn && s->bt[s->bproc] == t &&
               valid(c, s, t);
    case A_ACCEPT_FAIL:
        return s->ldr == LD_ACCEPT && s->bproc < s->bn && s->bt[s->bproc] == t;
    case A_END_ACCEPT:
        return s->ldr == LD_ACCEPT && s->bproc == s->bn;
    case A_P4_OK:
    case A_P4_FAIL:
        return s->ldr == LD_P4;
    case A_P5_OK:
    case A_P5_FAIL:
        return s->ldr == LD_P5;
    case A_PUBLISH:
        return s->ldr == LD_PUBLISH;
    case A_CKPT_OK:
    case A_CKPT_FAIL_OLD:
    case A_CKPT_FAIL_NEW:
        return s->ldr == LD_CKPT;
    case A_CHECKPOINT:
        return s->ldr == LD_IDLE && !s->halted;
    default:
        return 0;
    }
}

static State apply(const Cfg *c, const State *s, Act a) {
    State ns = *s;
    int t = a.t;
    switch (a.kind) {
    case A_BEGIN:
        ns.ph[t] = PH_ACTIVE;
        ns.snap[t] = s->pub;
        for (int k = 0; k < NK; k++) {
            if (c->rs[t] & KEY(k)) {
                ns.seen[t][k] = visible(c, s, s->pub, k);
            }
        }
        break;
    case A_COMMIT:
        ns.vcap[t] = s->pub;
        if (s->halted || (c->iso[t] == ISO_SER && pre_conflict(c, s, t))) {
            ns.ph[t] = PH_ABORTED;
            break;
        }
        ns.size[t] = (uint8_t)a.arg;
        ns.ph[t] = PH_QUEUED;
        ns.q[s->qn] = (uint8_t)t;
        ns.qn = (uint8_t)(s->qn + 1);
        break;
    case A_TAKE: {
        uint8_t blocks = 0;
        ns.bn = 0;
        while (ns.qn > 0) {
            uint8_t h = ns.q[0];
            if (ns.bn > 0 && (c->ck[h] || blocks + ns.size[h] > BBMAX)) {
                break;
            }
            ns.bt[ns.bn] = h;
            ns.bn = (uint8_t)(ns.bn + 1);
            blocks = (uint8_t)(blocks + ns.size[h]);
            ns.ph[h] = PH_BATCH;
            for (int i = 0; i + 1 < ns.qn; i++) {
                ns.q[i] = ns.q[i + 1];
            }
            ns.qn = (uint8_t)(ns.qn - 1);
            if (c->ck[h]) {
                break;
            }
        }
        ns.ldr = LD_ACCEPT;
        ns.bproc = 0;
        break;
    }
    case A_ACCEPT:
        ns.csn[t] = s->next;
        ns.next = (uint8_t)(s->next + 1);
        ns.ph[t] = PH_COMMITTING;
        ns.bproc = (uint8_t)(s->bproc + 1);
        break;
    case A_ACCEPT_FAIL:
        ns.ph[t] = PH_ABORTED;
        for (int i = s->bproc; i + 1 < s->bn; i++) {
            ns.bt[i] = s->bt[i + 1];
        }
        ns.bn = (uint8_t)(s->bn - 1);
        break;
    case A_END_ACCEPT:
        if (s->bn == 0) {
            ns.ldr = LD_IDLE;
        } else if (c->ck[s->bt[0]]) {
            ns.ldr = LD_CKPT;
        } else {
            ns.ldr = LD_P4;
        }
        break;
    case A_P4_OK:
        ns.ldr = LD_P5;
        break;
    case A_P5_OK:
        ns.ldr = LD_PUBLISH;
        break;
    case A_P4_FAIL:
    case A_P5_FAIL:
    case A_CKPT_FAIL_OLD:
        ns.halted = 1;
        ns.ldr = LD_IDLE;
        ns.bn = 0;
        ns.bproc = 0;
        break;
    case A_PUBLISH: {
        uint8_t mx = 0;
        for (int i = 0; i < s->bn; i++) {
            ns.ph[s->bt[i]] = PH_COMMITTED;
            if (s->csn[s->bt[i]] > mx) {
                mx = s->csn[s->bt[i]];
            }
        }
        ns.pub = mx;
        ns.bn = 0;
        ns.bproc = 0;
        ns.ldr = LD_IDLE;
        break;
    }
    case A_CKPT_OK:
    case A_CKPT_FAIL_NEW:
        ns.ckpt_csn = s->csn[s->bt[0]];
        ns.img = image_mask(&ns, ns.ckpt_csn);
        if (a.kind == A_CKPT_OK) {
            ns.ldr = LD_PUBLISH;
        } else {
            ns.halted = 1;
            ns.ldr = LD_IDLE;
            ns.bn = 0;
            ns.bproc = 0;
        }
        break;
    case A_CHECKPOINT:
        ns.ckpt_csn = s->pub;
        ns.img = image_mask(&ns, s->pub);
        break;
    default:
        break;
    }
    return ns;
}

static const char *check(const Cfg *c, const State *s) {
    int all_ser = 1;
    for (int t = 0; t < NT; t++) {
        if (c->iso[t] != ISO_SER) {
            all_ser = 0;
        }
    }

    int ncom = 0;
    for (int t = 0; t < NT; t++) {
        if (s->ph[t] == PH_COMMITTED) {
            ncom++;
            if (s->csn[t] > s->pub) {
                return MSG_PREFIX;
            }
        }
    }
    if (ncom != s->pub) {
        return MSG_PREFIX;
    }
    for (int k = 1; k <= s->pub; k++) {
        int found = 0;
        for (int t = 0; t < NT; t++) {
            if (s->ph[t] == PH_COMMITTED && s->csn[t] == k) {
                found = 1;
            }
        }
        if (!found) {
            return MSG_PREFIX;
        }
    }

    int nas = 0;
    for (int t = 0; t < NT; t++) {
        if (!is_assigned(s->ph[t])) {
            continue;
        }
        nas++;
        if (s->csn[t] < 1 || s->csn[t] >= s->next) {
            return MSG_CSN;
        }
        for (int u = 0; u < t; u++) {
            if (is_assigned(s->ph[u]) && s->csn[u] == s->csn[t]) {
                return MSG_CSN;
            }
        }
    }
    if (nas != s->next - 1) {
        return MSG_CSN;
    }

    for (int t = 0; t < NT; t++) {
        if (s->ph[t] == PH_NONE) {
            continue;
        }
        if (s->snap[t] > s->pub) {
            return MSG_SNAP_ABOVE;
        }
        for (int k = 0; k < NK; k++) {
            if ((c->rs[t] & KEY(k)) && s->seen[t][k] != visible(c, s, s->snap[t], k)) {
                return MSG_SNAP_READ;
            }
        }
    }

    for (int t = 0; t < NT; t++) {
        int want = s->csn[t] >= 1 && s->csn[t] <= s->ckpt_csn;
        int have = (s->img >> t) & 1;
        if (want != have) {
            return MSG_CKPT;
        }
    }

    for (int t = 0; t < NT; t++) {
        if (s->ph[t] == PH_COMMITTING && s->csn[t] <= s->pub) {
            return MSG_OUTCOME;
        }
    }

    if (all_ser) {
        uint8_t last[NK];
        memset(last, 0, sizeof last);
        for (int k = 1; k <= s->pub; k++) {
            for (int t = 0; t < NT; t++) {
                if (s->ph[t] != PH_COMMITTED || s->csn[t] != k) {
                    continue;
                }
                for (int key = 0; key < NK; key++) {
                    if ((c->rs[t] & KEY(key)) && s->seen[t][key] != last[key]) {
                        return MSG_SERIAL;
                    }
                }
                for (int key = 0; key < NK; key++) {
                    if (c->ws[t] & KEY(key)) {
                        last[key] = (uint8_t)(t + 1);
                    }
                }
            }
        }
    }
    return NULL;
}

static void act_name(Act a, char *buf, size_t cap) {
    static const char *names[A_NKIND] = {
        "BEGIN", "COMMIT", "TAKE", "ACCEPT", "ACCEPT_FAIL", "END_ACCEPT",
        "P4_OK", "P4_FAIL", "P5_OK", "P5_FAIL", "PUBLISH",
        "CKPT_OK", "CKPT_FAIL_OLD", "CKPT_FAIL_NEW", "CHECKPOINT",
    };
    if (a.kind == A_COMMIT) {
        snprintf(buf, cap, "COMMIT t%u size %u", (unsigned)a.t, (unsigned)a.arg);
    } else if (uses_t(a.kind)) {
        snprintf(buf, cap, "%s t%u", names[a.kind], (unsigned)a.t);
    } else {
        snprintf(buf, cap, "%s", names[a.kind]);
    }
}

static int add_state(State *st, uint32_t *par, Act *act, uint32_t *tab, uint32_t *n,
                     const State *ns, uint32_t parent, Act a) {
    uint64_t h = 1469598103934665603ULL;
    const uint8_t *p = (const uint8_t *)ns;
    for (size_t i = 0; i < sizeof *ns; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    uint32_t slot = (uint32_t)(h & (uint64_t)(TAB_SIZE - 1));
    while (tab[slot] != 0) {
        if (memcmp(&st[tab[slot] - 1], ns, sizeof *ns) == 0) {
            return 0;
        }
        slot = (slot + 1) & (uint32_t)(TAB_SIZE - 1);
    }
    if (*n >= MAX_STATES) {
        return -1;
    }
    st[*n] = *ns;
    par[*n] = parent;
    act[*n] = a;
    *n += 1;
    tab[slot] = *n;
    return 1;
}

static void print_trace(const Cfg *c, const char *msg, uint32_t last, const uint32_t *par,
                        const Act *act) {
    uint32_t depth = 0;
    for (uint32_t j = last; j != 0; j = par[j]) {
        depth++;
    }
    printf("FAIL %s: %s\n", c->name, msg);
    printf("shortest trace, %u steps:\n", (unsigned)depth);
    Act *steps = malloc(sizeof *steps * (depth == 0 ? 1 : depth));
    if (steps == NULL) {
        return;
    }
    uint32_t i = depth;
    for (uint32_t j = last; j != 0; j = par[j]) {
        steps[--i] = act[j];
    }
    for (uint32_t k = 0; k < depth; k++) {
        char buf[64];
        act_name(steps[k], buf, sizeof buf);
        printf("  %2u %s\n", (unsigned)(k + 1), buf);
    }
    free(steps);
}

static int run(const Cfg *c, State *st, uint32_t *par, Act *act, uint32_t *tab, uint32_t *count) {
    uint32_t n = 0;
    State s0;
    memset(&s0, 0, sizeof s0);
    s0.next = 1;
    memset(tab, 0, sizeof(uint32_t) * TAB_SIZE);
    if (add_state(st, par, act, tab, &n, &s0, 0, (Act){0, 0, 0}) != 1) {
        return 2;
    }

    for (uint32_t head = 0; head < n; head++) {
        const State *s = &st[head];
        const char *msg = check(c, s);
        if (msg != NULL) {
            print_trace(c, msg, head, par, act);
            return 1;
        }
        for (int kind = 0; kind < A_NKIND; kind++) {
            int tmax = uses_t(kind) ? NT : 1;
            int amin = kind == A_COMMIT ? 1 : 0;
            int amax = kind == A_COMMIT ? BBMAX : 0;
            for (int t = 0; t < tmax; t++) {
                for (int arg = amin; arg <= amax; arg++) {
                    Act a = { (uint8_t)kind, (uint8_t)t, (uint8_t)arg };
                    if (!can(c, s, a)) {
                        continue;
                    }
                    State ns = apply(c, s, a);
                    if (add_state(st, par, act, tab, &n, &ns, head, a) < 0) {
                        printf("%s: state limit %u reached\n", c->name, (unsigned)MAX_STATES);
                        return 2;
                    }
                }
            }
        }
    }
    *count = n;
    return 0;
}

int main(void) {
    State *st = calloc(MAX_STATES, sizeof *st);
    uint32_t *par = calloc(MAX_STATES, sizeof *par);
    Act *act = calloc(MAX_STATES, sizeof *act);
    uint32_t *tab = calloc(TAB_SIZE, sizeof *tab);
    if (st == NULL || par == NULL || act == NULL || tab == NULL) {
        fputs("out of memory\n", stderr);
        return 2;
    }

    uint32_t total = 0;
    for (int ci = 0; ci < NCFG; ci++) {
        uint32_t count = 0;
        int r = run(&cfgs[ci], st, par, act, tab, &count);
        if (r != 0) {
            return 1;
        }
        printf("config %d, %s: %u states\n", ci, cfgs[ci].name, (unsigned)count);
        total += count;
    }
    printf("explored %u states in %d configurations; invariants held\n", (unsigned)total, NCFG);
    free(st);
    free(par);
    free(act);
    free(tab);
    return 0;
}
