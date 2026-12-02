/* M8 jobs (24-testing.md, 17-algorithms.md "Jobs, snapshots and resume", 08-log-recovery.md C1-C8 and R1-R11).
   A resumable job is submitted by a checkpoint commit that writes its pin into the first root record,
   then the second root record. Its output is STREAM rows at dense positions, each acknowledged before the
   next. Graph commits are one step each (synced in the log; the log's own crash cases are M1 and M2); the
   freeze, the sync of the pinned view, both root writes, drains and crashes between any two steps are modelled.
   Sizes: graph versions 0 to 2, two drains, two crashes, three output rows. The submitter's snapshot is not
   state: a commit before the freeze is an interleaving, and the job must read the version at the freeze. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef CN_MODEL_BROKEN
#define CN_MODEL_BROKEN 0
#endif

#define GMAX 2
#define DRAINS_MAX 2
#define CRASHES_MAX 2
#define NROWS 3
#define MAX_STATES ((uint32_t)1 << 22)
#define HASH_SLOTS ((uint32_t)1 << 23)

enum { A_COMMIT, A_DRAIN, A_HOLD, A_SYNC, A_ROOT_A, A_ROOT_B, A_DELIVER, A_ACK, A_CRASH, A_COUNT };

static const char *const action_name[A_COUNT] = {
    "graph commit",
    "drain replaces the view",
    "submit: freeze the view and take the pin's version",
    "submit: sync the frozen view",
    "submit: write the first root with the pin",
    "submit: write the second root",
    "deliver the next row",
    "acknowledge the delivered position",
    "crash and reopen",
};

/* Packed state: only uint8_t fields, so it hashes and compares as bytes. */
typedef struct {
    uint8_t g;
    uint8_t dirty;
    uint8_t rdirty;
    uint8_t drains;
    uint8_t sub_tried;
    uint8_t phase;
    uint8_t ref_g;
    uint8_t pin_g;
    uint8_t slot_g[2];
    uint8_t slot_dur[2];
    uint8_t slot_pin[2];
    uint8_t last;
    uint8_t crashes;
    uint8_t inflight;
    uint8_t st;
    uint8_t cnt;
    uint8_t pos;
    uint8_t mismatch;
    uint8_t rows[NROWS];
} m8_state;
static_assert(sizeof(m8_state) == 24, "m8_state must have no padding");

typedef struct {
    m8_state s;
    uint32_t parent;
    uint8_t act;
} m8_node;

static m8_node nodes[MAX_STATES];
static uint32_t table[HASH_SLOTS];
static uint32_t n_nodes;

static uint8_t row_of(uint8_t snap, uint8_t p) {
    return (uint8_t)((snap + 1) * 10 + p);
}

static bool enabled(const m8_state *s, int a) {
    switch (a) {
    case A_COMMIT:
        return (s->phase == 0 || s->phase == 4) && s->g < GMAX;
    case A_DRAIN:
        return s->drains < DRAINS_MAX;
    case A_HOLD:
        return s->phase == 0 && !s->sub_tried;
    case A_SYNC:
        return s->phase == 1;
    case A_ROOT_A:
#if CN_MODEL_BROKEN
        /* Broken rule: the first root with the pin is written before the frozen view is synced. */
        return s->phase == 1 || (s->phase == 2 && s->rdirty == 0);
#else
        return s->phase == 2 && s->rdirty == 0;
#endif
    case A_ROOT_B:
        return s->phase == 3;
    case A_DELIVER:
        return s->phase == 4 && !s->inflight && s->pos < NROWS;
    case A_ACK:
        return s->phase == 4 && s->inflight;
    case A_CRASH:
        return s->crashes < CRASHES_MAX;
    default:
        return false;
    }
}

static m8_state apply(const m8_state *s, int a) {
    m8_state n = *s;
    uint8_t other = (uint8_t)(1 - s->last);
    switch (a) {
    case A_COMMIT:
        n.g = (uint8_t)(n.g + 1);
        n.dirty = 1;
        break;
    case A_DRAIN:
        n.drains = (uint8_t)(n.drains + 1);
        n.dirty = 1;
        break;
    case A_HOLD:
        n.sub_tried = 1;
        n.phase = 1;
        n.ref_g = s->g;
        n.rdirty = s->dirty;
        n.dirty = 0;
        break;
    case A_SYNC:
        n.rdirty = 0;
        n.phase = 2;
        break;
    case A_ROOT_A:
        n.slot_g[other] = s->ref_g;
        n.slot_dur[other] = (uint8_t)(s->rdirty == 0);
        n.slot_pin[other] = 1;
        n.last = other;
        n.phase = 3;
        break;
    case A_ROOT_B:
        n.slot_g[other] = s->slot_g[s->last];
        n.slot_dur[other] = s->slot_dur[s->last];
        n.slot_pin[other] = s->slot_pin[s->last];
        n.phase = 4;
        n.pin_g = s->ref_g;
        break;
    case A_DELIVER:
        if (n.rows[s->pos] == 0) {
            n.rows[s->pos] = row_of(s->pin_g, s->pos);
        } else if (n.rows[s->pos] != row_of(s->pin_g, s->pos)) {
            n.mismatch = 1;
        }
        n.inflight = 1;
        break;
    case A_ACK:
        n.inflight = 0;
        n.pos = (uint8_t)(s->pos + 1);
        n.st = n.pos;
        n.cnt = n.pos;
        break;
    case A_CRASH:
        n.crashes = (uint8_t)(s->crashes + 1);
        n.inflight = 0;
        n.dirty = 0;
        n.rdirty = 0;
        n.phase = s->slot_pin[s->last] ? 4 : 0;
        n.pin_g = s->slot_pin[s->last] ? s->slot_g[s->last] : 0;
        break;
    default:
        break;
    }
    return n;
}

/* Returns the first violated rule, or NULL. */
static const char *violation(const m8_state *s) {
    for (uint8_t t = 0; t < 2; t++) {
        if (s->slot_pin[t] && !s->slot_dur[t]) {
            return "a root record pins an image that is not durable";
        }
        if (!s->slot_dur[t]) {
            return "a root record names an image that is not durable";
        }
    }
    if (s->mismatch) {
        return "a position was delivered again with another row";
    }
    if (s->st != s->pos || s->cnt != s->pos) {
        return "state, counter and position moved apart";
    }
    if (s->phase == 4 && s->pin_g != s->ref_g) {
        return "the job reads a version other than the one at its submission";
    }
    for (uint8_t p = 0; p < NROWS; p++) {
        if (s->rows[p] == 0) {
            continue;
        }
        if (p > s->pos) {
            return "a position is delivered beyond the acknowledged one";
        }
        if (p > 0 && s->rows[p - 1] == 0) {
            return "output positions have a gap";
        }
        if (s->phase == 4 && s->rows[p] != row_of(s->pin_g, p)) {
            return "a delivered row is not the row of the pinned version";
        }
    }
    if (s->pos == NROWS) {
        for (uint8_t p = 0; p < NROWS; p++) {
            if (s->rows[p] != row_of(s->ref_g, p)) {
                return "the finished job's rows differ from the rows at its submission";
            }
        }
    }
    return NULL;
}

static uint32_t hash_state(const m8_state *s) {
    const uint8_t *p = (const uint8_t *)s;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < sizeof *s; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

/* Returns true when the state is new; it is appended to nodes and the visited table. */
static bool insert(const m8_state *s, uint32_t parent, uint8_t act) {
    uint32_t mask = HASH_SLOTS - 1;
    uint32_t h = hash_state(s) & mask;
    while (table[h] != 0) {
        if (memcmp(&nodes[table[h] - 1].s, s, sizeof *s) == 0) {
            return false;
        }
        h = (h + 1) & mask;
    }
    if (n_nodes == MAX_STATES) {
        fputs("M8: state limit reached\n", stderr);
        exit(1);
    }
    nodes[n_nodes].s = *s;
    nodes[n_nodes].parent = parent;
    nodes[n_nodes].act = act;
    n_nodes++;
    table[h] = n_nodes;
    return true;
}

static void report_trace(const char *msg, uint32_t idx) {
    static uint32_t path[MAX_STATES];
    uint32_t steps = 0;
    for (uint32_t i = idx; i != 0; i = nodes[i].parent) {
        path[steps++] = i;
    }
    printf("M8 violation: %s\n", msg);
    printf("shortest trace, %u steps:\n", steps);
    for (uint32_t k = 0; k < steps; k++) {
        printf("  %u. %s\n", k + 1, action_name[nodes[path[steps - 1 - k]].act]);
    }
}

int main(void) {
    m8_state init;
    memset(&init, 0, sizeof init);
    init.slot_dur[0] = 1;
    init.slot_dur[1] = 1;
    insert(&init, 0, A_COUNT);
    const char *init_msg = violation(&init);
    if (init_msg != NULL) {
        report_trace(init_msg, 0);
        return 1;
    }

    for (uint32_t head = 0; head < n_nodes; head++) {
        m8_state cur = nodes[head].s;
        for (int a = 0; a < A_COUNT; a++) {
            if (!enabled(&cur, a)) {
                continue;
            }
            m8_state next = apply(&cur, a);
            if (!insert(&next, head, (uint8_t)a)) {
                continue;
            }
            const char *msg = violation(&next);
            if (msg != NULL) {
                report_trace(msg, n_nodes - 1);
                return 1;
            }
        }
    }
    printf("M8 jobs: %u states explored, invariants and final-state check hold in every state\n", n_nodes);
    return 0;
}
