/* M7: one frame latch word, its readers, writers and cleaners, with the frame state word and clock hand. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NREAD 2
#define NWRIT 2
#define NCLEAN 2
#define NTH (NREAD + NWRIT + NCLEAN)
#define WIDX0 NREAD
#define CIDX0 (NREAD + NWRIT)
#define WRITER_TURNS 1
#define NHIT 2
#define HAND_STEPS 2
#define NACT (NTH + 1 + NHIT + 1)
#define EXCL ((uint32_t)1 << 31)
#define WAITERS ((uint32_t)1 << 30)
#define WWAIT ((uint32_t)1 << 29)
#define COUNT_MASK (WWAIT - 1)
#define HOLD_MASK (EXCL | COUNT_MASK)
#define MAX_STATES ((uint32_t)1 << 22)
#define HASH_SLOTS ((uint32_t)1 << 23)

enum { P_TRY, P_PARK, P_PARKED, P_HOLD, P_REL, P_CLAIM, P_DONE };

typedef struct {
    uint32_t latch;
    uint32_t expect[NTH];
    uint8_t pc[NTH];
    uint8_t left[NTH];
    uint8_t dirty, io, inflight, ref, ver, disk, img;
    uint8_t hit_done[NHIT];
    uint8_t hand_left;
    uint8_t pad[2];
} m7_state;
static_assert(sizeof(m7_state) == 4 + 4 * NTH + 2 * NTH + 7 + NHIT + 1 + 2, "m7_state must have no padding");

typedef struct {
    m7_state s;
    uint32_t parent;
    uint8_t act;
} m7_node;

static m7_node nodes[MAX_STATES];
static uint32_t path[MAX_STATES];
static uint32_t table[HASH_SLOTS];
static uint32_t n_nodes;
static uint64_t n_transitions;

static uint32_t hash_state(const m7_state *s) {
    const uint8_t *p = (const uint8_t *)s;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < sizeof *s; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

static bool insert(const m7_state *s, uint32_t parent, int act, uint32_t *idx) {
    uint32_t h = hash_state(s) & (HASH_SLOTS - 1);
    while (table[h] != 0) {
        if (memcmp(&nodes[table[h] - 1].s, s, sizeof *s) == 0) return false;
        h = (h + 1) & (HASH_SLOTS - 1);
    }
    if (n_nodes == MAX_STATES) {
        fprintf(stderr, "m7: state limit reached\n");
        exit(2);
    }
    nodes[n_nodes].s = *s;
    nodes[n_nodes].parent = parent;
    nodes[n_nodes].act = (uint8_t)act;
    table[h] = n_nodes + 1;
    *idx = n_nodes;
    n_nodes++;
    return true;
}

static bool is_writer(int t) { return t >= WIDX0 && t < CIDX0; }

static bool can_share(const m7_state *s) { return (s->latch & (EXCL | WWAIT)) == 0; }
static bool can_excl(const m7_state *s) { return (s->latch & HOLD_MASK) == 0; }

/* Action ids: thread steps 0..NTH-1, the write completion, the hits, then the clock hand. */
static bool enabled(const m7_state *s, int a) {
    if (a < NTH) return s->pc[a] != P_PARKED && s->pc[a] != P_DONE;
    if (a == NTH) return s->inflight != 0;
    if (a <= NTH + NHIT) return s->hit_done[a - NTH - 1] == 0;
    return s->hand_left != 0;
}

static void wake_all(m7_state *s) {
    s->latch &= ~WAITERS;
    for (int u = 0; u < NTH; u++)
        if (s->pc[u] == P_PARKED) s->pc[u] = P_TRY;
}

static void step_thread(m7_state *s, int t) {
    switch (s->pc[t]) {
    case P_TRY:
        if (is_writer(t)) {
            if (can_excl(s)) {
                s->latch = (s->latch | EXCL) & ~WWAIT;
                s->pc[t] = P_HOLD;
            } else {
#if CN_MODEL_BROKEN
                /* Broken: a failed exclusive acquire does not set bit 29, so a parked writer can have both bits clear. */
                s->latch |= WAITERS;
#else
                s->latch |= WAITERS | WWAIT;
#endif
                s->expect[t] = s->latch;
                s->pc[t] = P_PARK;
            }
        } else if (can_share(s)) {
            s->latch += 1;
            s->pc[t] = t < NREAD ? P_HOLD : P_CLAIM;
        } else if (t < NREAD) {
            s->latch |= WAITERS;
            s->expect[t] = s->latch;
            s->pc[t] = P_PARK;
        } else {
            s->pc[t] = P_DONE;
        }
        break;
    case P_PARK:
        s->pc[t] = s->latch == s->expect[t] ? P_PARKED : P_TRY;
        s->expect[t] = 0;
        break;
    case P_HOLD:
        if (is_writer(t)) {
            s->dirty = 1;
            s->ver = (uint8_t)(s->ver + 1);
        }
        s->pc[t] = P_REL;
        break;
    case P_CLAIM:
        if (s->dirty && !s->io) {
            s->dirty = 0;
            s->io = 1;
            s->inflight = 1;
            s->img = s->ver;
        }
        s->pc[t] = P_REL;
        break;
    case P_REL:
        if (is_writer(t)) s->latch &= ~EXCL;
        else s->latch -= 1;
        if ((s->latch & HOLD_MASK) == 0 && (s->latch & WAITERS)) wake_all(s);
        if (is_writer(t) && s->left[t] > 0) {
            s->left[t] = (uint8_t)(s->left[t] - 1);
            s->pc[t] = P_TRY;
        } else {
            s->pc[t] = P_DONE;
        }
        break;
    default:
        break;
    }
}

static void apply(m7_state *s, int a) {
    if (a < NTH) {
        step_thread(s, a);
    } else if (a == NTH) {
        s->disk = s->img;
        s->io = 0;
        s->inflight = 0;
        s->img = 0;
    } else if (a <= NTH + NHIT) {
        s->hit_done[a - NTH - 1] = 1;
        s->ref = 1;
    } else {
        s->ref = 0;
        s->hand_left = (uint8_t)(s->hand_left - 1);
    }
}

static const char *check(const m7_state *s) {
    uint32_t sh = 0, xh = 0;
    for (int t = 0; t < NTH; t++) {
        uint8_t p = s->pc[t];
        if (is_writer(t)) {
            if (p == P_HOLD || p == P_REL) xh++;
        } else if (p == P_HOLD || p == P_REL || p == P_CLAIM) {
            sh++;
        }
    }
    if (xh > 1) return "two writers hold the latch";
    if (xh == 1 && sh != 0) return "a reader holds the latch together with the writer";
    if ((s->latch & COUNT_MASK) != sh) return "shared count differs from the shared holders";
    if (((s->latch & EXCL) != 0) != (xh == 1)) return "exclusive bit differs from the writer";
    uint32_t parked = 0, live = 0;
    for (int t = 0; t < NTH; t++) {
        if (s->pc[t] == P_PARKED) parked++;
        else if (s->pc[t] != P_DONE) live++;
        if (s->pc[t] == P_PARKED && (s->latch & WAITERS) == 0) return "parked without the waiters bit";
        if (s->pc[t] == P_PARKED && is_writer(t) && (s->latch & (EXCL | WWAIT)) == 0)
            return "parked writer with neither bit 31 nor bit 29 set";
    }
    if (parked != 0 && live == 0 && (s->latch & HOLD_MASK) == 0) return "lost wake-up: every live thread is parked and the latch is free";
    if (s->inflight > 1 || s->io != s->inflight) return "write in flight without its IO bit";
    if (!s->dirty && !s->io && s->disk != s->ver) return "clean frame differs from disk: a change was lost";
    return NULL;
}

static void action_name(const m7_state *s, int a, char *buf, size_t cap) {
    static const char *const who[NTH] = {"R0", "R1", "W0", "W1", "C0", "C1"};
    if (a < NTH) {
        const char *verb = "none";
        switch (s->pc[a]) {
        case P_TRY:
            if (is_writer(a)) verb = "try exclusive";
            else if (a < NREAD) verb = "try shared";
            else verb = "try shared, skip if busy";
            break;
        case P_PARK: verb = "park on the latch word"; break;
        case P_HOLD: verb = is_writer(a) ? "change the frame (DIRTY, new version)" : "hold shared"; break;
        case P_CLAIM: verb = "copy the frame and claim it for a write"; break;
        case P_REL: verb = is_writer(a) ? "release exclusive, unpark waiters" : "release shared, unpark waiters"; break;
        default: break;
        }
        snprintf(buf, cap, "%s %s", who[a], verb);
    } else if (a == NTH) {
        snprintf(buf, cap, "write completion (clears IO)");
    } else if (a <= NTH + NHIT) {
        snprintf(buf, cap, "hit %d sets REF", a - NTH);
    } else {
        snprintf(buf, cap, "clock hand clears REF");
    }
}

static int report(uint32_t idx, const char *msg) {
    uint32_t depth = 0;
    for (uint32_t i = idx; i != 0; i = nodes[i].parent) path[depth++] = i;
    printf("FAIL: %s\n", msg);
    printf("shortest trace, %u steps:\n", depth);
    char buf[80];
    for (uint32_t j = depth; j-- > 0;) {
        uint32_t i = path[j];
        action_name(&nodes[nodes[i].parent].s, nodes[i].act, buf, sizeof buf);
        printf("%3u. %s\n", depth - j, buf);
    }
    return 1;
}

int main(void) {
    m7_state init;
    memset(&init, 0, sizeof init);
    for (int t = 0; t < NTH; t++) init.pc[t] = P_TRY;
    for (int t = WIDX0; t < CIDX0; t++) init.left[t] = (uint8_t)(WRITER_TURNS - 1);
    init.hand_left = HAND_STEPS;

    uint32_t root;
    insert(&init, 0, 0, &root);
    const char *msg = check(&init);
    if (msg) return report(root, msg);

    for (uint32_t head = 0; head < n_nodes; head++) {
        m7_state cur = nodes[head].s;
        bool any = false;
        for (int a = 0; a < NACT; a++) {
            if (!enabled(&cur, a)) continue;
            any = true;
            n_transitions++;
            m7_state next = cur;
            apply(&next, a);
            uint32_t idx;
            if (!insert(&next, head, a, &idx)) continue;
            msg = check(&next);
            if (msg) return report(idx, msg);
        }
        if (!any) {
            for (int t = 0; t < NTH; t++)
                if (cur.pc[t] != P_DONE) return report(head, "deadlock: a thread is parked and nothing can run");
        }
    }
    printf("m7: %u states, %llu transitions, all invariants hold\n", n_nodes, (unsigned long long)n_transitions);
    return 0;
}
