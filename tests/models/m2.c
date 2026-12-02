/* Commit queue, batches, serializable validation, publication and checkpoint commits. */
#include <stdint.h>

enum {
    NT = 3,
    NK = 4,
    MAXQ = NT,
    BBMAX = 2,
    NCFG = 4,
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
    uint8_t iso[NT];
    uint8_t rs[NT];
    uint8_t ws[NT];
    uint8_t ck[NT];
} Cfg;

static const Cfg cfgs[NCFG] = {
    /* serializable, write skew in one batch */
    { { ISO_SER, ISO_SER, ISO_SER },
      { KEY(K_Y), KEY(K_X), KEY(K_CAT) },
      { KEY(K_X), KEY(K_Y), KEY(K_Z) },
      { 0, 0, 0 } },
    /* serializable, catalog change between reads and commit */
    { { ISO_SER, ISO_SER, ISO_SER },
      { KEY(K_CAT), 0, KEY(K_X) },
      { KEY(K_X), KEY(K_CAT), KEY(K_Z) },
      { 0, 1, 0 } },
    /* mixed isolation, history Q31 */
    { { ISO_SER, ISO_SNAP, ISO_SNAP },
      { KEY(K_X), KEY(K_Y), 0 },
      { KEY(K_Y), KEY(K_X), KEY(K_Z) },
      { 0, 0, 0 } },
    /* mixed isolation, checkpoint-path commit */
    { { ISO_SNAP, ISO_SER, ISO_SNAP },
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
} model_state;

typedef struct {
    uint8_t kind, t, arg;
} Act;

#define MODEL_NAME "m2"
#define MODEL_MAX_ACTS (A_NKIND * NT * (BBMAX + 1))
#define MODEL_MAX_STATES (1u << 21)
#include "bfs.h"

static const Cfg *cfg;

static const char *MSG_PREFIX = "published commits are not a prefix of csn order";
static const char *MSG_CSN = "csn numbers are not consecutive";
static const char *MSG_SNAP_ABOVE = "snapshot above published_csn";
static const char *MSG_SNAP_READ = "snapshot read differs from the visible version";
static const char *MSG_CKPT = "checkpoint image is not the commits up to ckpt_csn";
static const char *MSG_OUTCOME = "outcome reports committed before publication";
static const char *MSG_SERIAL = "committed history is not serial in csn order";

static const char *const act_names[A_NKIND] = {
    "BEGIN", "COMMIT", "TAKE", "ACCEPT", "ACCEPT_FAIL", "END_ACCEPT",
    "P4_OK", "P4_FAIL", "P5_OK", "P5_FAIL", "PUBLISH",
    "CKPT_OK", "CKPT_FAIL_OLD", "CKPT_FAIL_NEW", "CHECKPOINT",
};

static int uses_t(int kind) {
    return kind == A_BEGIN || kind == A_COMMIT || kind == A_ACCEPT || kind == A_ACCEPT_FAIL;
}

static int is_assigned(uint8_t ph) {
    return ph == PH_COMMITTING || ph == PH_COMMITTED;
}

static uint32_t act_pack(Act a) {
    return (uint32_t)a.kind << 16 | (uint32_t)a.t << 8 | a.arg;
}

static Act act_unpack(uint32_t v) {
    Act a = { (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    return a;
}

static uint8_t visible(const model_state *s, uint8_t snap, int k) {
    uint8_t best = 0;
    uint8_t bestcsn = 0;
    for (int u = 0; u < NT; u++) {
        if (s->ph[u] == PH_COMMITTED && (cfg->ws[u] & KEY(k)) && s->csn[u] <= snap &&
            s->csn[u] > bestcsn) {
            bestcsn = s->csn[u];
            best = (uint8_t)(u + 1);
        }
    }
    return best;
}

static uint8_t image_mask(const model_state *s, uint8_t upto) {
    uint8_t m = 0;
    for (int u = 0; u < NT; u++) {
        if (is_assigned(s->ph[u]) && s->csn[u] >= 1 && s->csn[u] <= upto) {
            m = (uint8_t)(m | (1u << u));
        }
    }
    return m;
}

static int pre_conflict(const model_state *s, int t) {
    for (int u = 0; u < NT; u++) {
        if (u != t && s->ph[u] == PH_COMMITTED && s->csn[u] > s->snap[t] &&
            s->csn[u] <= s->pub && (cfg->ws[u] & cfg->rs[t])) {
            return 1;
        }
    }
    return 0;
}

static int valid(const model_state *s, int t) {
    if (cfg->iso[t] == ISO_SNAP) {
        return 1;
    }
    for (int u = 0; u < NT; u++) {
        if (u == t) {
            continue;
        }
        /* Broken rule: P3 validates against published commits only, so an entry does not
         * see the earlier entries of its own batch. */
#if CN_MODEL_BROKEN
        int in_scope = s->ph[u] == PH_COMMITTED;
#else
        int in_scope = is_assigned(s->ph[u]);
#endif
        if (in_scope && s->csn[u] > s->vcap[t] && (cfg->ws[u] & cfg->rs[t])) {
            return 0;
        }
    }
    return 1;
}

static int can(const model_state *s, Act a) {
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
               valid(s, t);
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

static const char *model_apply(const model_state *s, uint32_t packed, model_state *ns) {
    Act a = act_unpack(packed);
    int t = a.t;
    *ns = *s;
    switch (a.kind) {
    case A_BEGIN:
        ns->ph[t] = PH_ACTIVE;
        ns->snap[t] = s->pub;
        for (int k = 0; k < NK; k++) {
            if (cfg->rs[t] & KEY(k)) {
                ns->seen[t][k] = visible(s, s->pub, k);
            }
        }
        break;
    case A_COMMIT:
        ns->vcap[t] = s->pub;
        if (s->halted || (cfg->iso[t] == ISO_SER && pre_conflict(s, t))) {
            ns->ph[t] = PH_ABORTED;
            break;
        }
        ns->size[t] = a.arg;
        ns->ph[t] = PH_QUEUED;
        ns->q[s->qn] = (uint8_t)t;
        ns->qn = (uint8_t)(s->qn + 1);
        break;
    case A_TAKE: {
        uint8_t blocks = 0;
        ns->bn = 0;
        while (ns->qn > 0) {
            uint8_t h = ns->q[0];
            if (ns->bn > 0 && (cfg->ck[h] || blocks + ns->size[h] > BBMAX)) {
                break;
            }
            ns->bt[ns->bn] = h;
            ns->bn = (uint8_t)(ns->bn + 1);
            blocks = (uint8_t)(blocks + ns->size[h]);
            ns->ph[h] = PH_BATCH;
            for (int i = 0; i + 1 < ns->qn; i++) {
                ns->q[i] = ns->q[i + 1];
            }
            ns->qn = (uint8_t)(ns->qn - 1);
            if (cfg->ck[h]) {
                break;
            }
        }
        ns->ldr = LD_ACCEPT;
        ns->bproc = 0;
        break;
    }
    case A_ACCEPT:
        ns->csn[t] = s->next;
        ns->next = (uint8_t)(s->next + 1);
        ns->ph[t] = PH_COMMITTING;
        ns->bproc = (uint8_t)(s->bproc + 1);
        break;
    case A_ACCEPT_FAIL:
        ns->ph[t] = PH_ABORTED;
        for (int i = s->bproc; i + 1 < s->bn; i++) {
            ns->bt[i] = s->bt[i + 1];
        }
        ns->bn = (uint8_t)(s->bn - 1);
        break;
    case A_END_ACCEPT:
        if (s->bn == 0) {
            ns->ldr = LD_IDLE;
        } else if (cfg->ck[s->bt[0]]) {
            ns->ldr = LD_CKPT;
        } else {
            ns->ldr = LD_P4;
        }
        break;
    case A_P4_OK:
        ns->ldr = LD_P5;
        break;
    case A_P5_OK:
        ns->ldr = LD_PUBLISH;
        break;
    case A_P4_FAIL:
    case A_P5_FAIL:
    case A_CKPT_FAIL_OLD:
        ns->halted = 1;
        ns->ldr = LD_IDLE;
        ns->bn = 0;
        ns->bproc = 0;
        break;
    case A_PUBLISH: {
        uint8_t mx = 0;
        for (int i = 0; i < s->bn; i++) {
            ns->ph[s->bt[i]] = PH_COMMITTED;
            if (s->csn[s->bt[i]] > mx) {
                mx = s->csn[s->bt[i]];
            }
        }
        ns->pub = mx;
        ns->bn = 0;
        ns->bproc = 0;
        ns->ldr = LD_IDLE;
        break;
    }
    case A_CKPT_OK:
    case A_CKPT_FAIL_NEW:
        ns->ckpt_csn = s->csn[s->bt[0]];
        ns->img = image_mask(ns, ns->ckpt_csn);
        if (a.kind == A_CKPT_OK) {
            ns->ldr = LD_PUBLISH;
        } else {
            ns->halted = 1;
            ns->ldr = LD_IDLE;
            ns->bn = 0;
            ns->bproc = 0;
        }
        break;
    case A_CHECKPOINT:
        ns->ckpt_csn = s->pub;
        ns->img = image_mask(ns, s->pub);
        break;
    default:
        break;
    }
    return NULL;
}

static const char *model_check(const model_state *s, const uint32_t *acts, int n) {
    (void)acts;
    if (n == 0 && !s->halted)
        for (int t = 0; t < NT; t++)
            if (s->ph[t] != PH_NONE && s->ph[t] != PH_COMMITTED && s->ph[t] != PH_ABORTED)
                return "a transaction is stuck: nothing can run and writes did not halt";
    int all_ser = 1;
    for (int t = 0; t < NT; t++) {
        if (cfg->iso[t] != ISO_SER) {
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
            if ((cfg->rs[t] & KEY(k)) && s->seen[t][k] != visible(s, s->snap[t], k)) {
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
        uint8_t last[NK] = { 0 };
        for (int k = 1; k <= s->pub; k++) {
            for (int t = 0; t < NT; t++) {
                if (s->ph[t] != PH_COMMITTED || s->csn[t] != k) {
                    continue;
                }
                for (int key = 0; key < NK; key++) {
                    if ((cfg->rs[t] & KEY(key)) && s->seen[t][key] != last[key]) {
                        return MSG_SERIAL;
                    }
                }
                for (int key = 0; key < NK; key++) {
                    if (cfg->ws[t] & KEY(key)) {
                        last[key] = (uint8_t)(t + 1);
                    }
                }
            }
        }
    }
    return NULL;
}

static int model_acts(const model_state *s, uint32_t *acts) {
    int n = 0;
    for (uint8_t kind = 0; kind < A_NKIND; kind++) {
        int tmax = uses_t(kind) ? NT : 1;
        uint8_t amin = kind == A_COMMIT ? 1 : 0;
        uint8_t amax = kind == A_COMMIT ? BBMAX : 0;
        for (uint8_t t = 0; t < tmax; t++) {
            for (uint8_t arg = amin; arg <= amax; arg++) {
                Act a = { kind, t, arg };
                if (can(s, a)) {
                    acts[n++] = act_pack(a);
                }
            }
        }
    }
    return n;
}

static void model_print(const model_state *before, uint32_t packed) {
    Act a = act_unpack(packed);
    (void)before;
    if (a.kind == A_COMMIT) {
        printf("COMMIT t%u size %u", a.t, a.arg);
    } else if (uses_t(a.kind)) {
        printf("%s t%u", act_names[a.kind], a.t);
    } else {
        printf("%s", act_names[a.kind]);
    }
}

int main(void) {
    model_state init = { .next = 1 };
    uint32_t total = 0;
    for (int ci = 0; ci < NCFG; ci++) {
        uint32_t n = 0;
        cfg = &cfgs[ci];
        int r = bfs_run(&init, &n);
        if (r != 0) {
            printf("in configuration %d\n", ci);
            return r;
        }
        total += n;
    }
    printf("m2: %u states explored, no violation\n", total);
    return 0;
}
