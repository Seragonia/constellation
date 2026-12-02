/* Frame latch with readers, writers and cleaners, and the frame state word they share. */
#include <stdbool.h>
#include <stdint.h>

#define NREAD        2
#define NWRIT        2
#define NCLEAN       2
#define NTH          (NREAD + NWRIT + NCLEAN)
#define WIDX0        NREAD
#define CIDX0        (NREAD + NWRIT)
#define WRITER_TURNS 2
#define NACT         (NTH + 1)
#define EXCL         (1u << 31)
#define WAITERS      (1u << 30)
#define WWAIT        (1u << 29)
#define COUNT_MASK   (WWAIT - 1)
#define HOLD_MASK    (EXCL | COUNT_MASK)

enum { P_TRY, P_PARK, P_PARKED, P_HOLD, P_REL, P_CLAIM, P_DONE };

typedef struct {
    uint32_t latch;
    uint32_t expect[NTH];
    uint8_t pc[NTH];
    uint8_t left[NTH];
    uint8_t dirty, io, ver, disk, img;
    uint8_t pad[3]; /* no trailing padding: states compare as bytes */
} model_state;
static_assert(sizeof(model_state) == 4 + 4 * NTH + 2 * NTH + 5 + 3, "model_state must have no padding");

/* Actions 0..NTH-1 step a thread; NTH completes the write in flight. */
#define MODEL_NAME       "frame_latch"
#define MODEL_MAX_ACTS   NACT
#define MODEL_MAX_STATES (1u << 21)
#include "state_search.h"

static bool is_writer(int t)
{
    return t >= WIDX0 && t < CIDX0;
}
static bool can_share(const model_state *s)
{
    return (s->latch & (EXCL | WWAIT)) == 0;
}
static bool can_excl(const model_state *s)
{
    return (s->latch & HOLD_MASK) == 0;
}

static void wake_all(model_state *s)
{
    s->latch &= ~WAITERS;
    for (int u = 0; u < NTH; u++)
        if (s->pc[u] == P_PARKED) s->pc[u] = P_TRY;
}

static void step_thread(model_state *s, int t)
{
    switch (s->pc[t]) {
    case P_TRY:
        if (is_writer(t)) {
            if (can_excl(s)) {
                s->latch = (s->latch | EXCL) & ~WWAIT;
                s->pc[t] = P_HOLD;
            } else {
#if CN_MODEL_BROKEN
                /* Broken: a failed exclusive acquire does not set bit 29, so a parked writer can have both bits clear.
                 */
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
            s->ver++;
        }
        s->pc[t] = P_REL;
        break;
    case P_CLAIM:
        if (s->dirty && !s->io) {
            s->dirty = 0;
            s->io = 1;
            s->img = s->ver;
        }
        s->pc[t] = P_REL;
        break;
    case P_REL:
        if (is_writer(t))
            s->latch &= ~EXCL;
        else
            s->latch -= 1;
        if ((s->latch & HOLD_MASK) == 0 && (s->latch & WAITERS)) wake_all(s);
        if (is_writer(t) && s->left[t] > 0) {
            s->left[t]--;
            s->pc[t] = P_TRY;
        } else {
            s->pc[t] = P_DONE;
        }
        break;
    default: break;
    }
}

static int model_acts(const model_state *s, uint32_t *acts)
{
    int n = 0;
    for (int a = 0; a < NACT; a++) {
        bool on = a < NTH ? s->pc[a] != P_PARKED && s->pc[a] != P_DONE : s->io;
        if (on) acts[n++] = (uint32_t)a;
    }
    return n;
}

static const char *model_apply(const model_state *s, uint32_t act, model_state *out)
{
    int a = (int)act;
    *out = *s;
    if (a < NTH) {
        step_thread(out, a);
    } else {
        out->disk = out->img;
        out->io = 0;
        out->img = 0;
    }
    return NULL;
}

static const char *model_check(const model_state *s, const uint32_t *, int n)
{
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
        if (s->pc[t] == P_PARKED)
            parked++;
        else if (s->pc[t] != P_DONE)
            live++;
        if (s->pc[t] == P_PARKED && (s->latch & WAITERS) == 0) return "parked without the waiters bit";
        if (s->pc[t] == P_PARKED && is_writer(t) && (s->latch & (EXCL | WWAIT)) == 0)
            return "parked writer with neither bit 31 nor bit 29 set";
    }
    if (parked != 0 && live == 0 && (s->latch & HOLD_MASK) == 0)
        return "lost wake-up: every live thread is parked and the latch is free";
    if (!s->dirty && !s->io && s->disk != s->ver) return "clean frame differs from disk: a change was lost";
    if (n == 0)
        for (int t = 0; t < NTH; t++)
            if (s->pc[t] != P_DONE) return "deadlock: a thread is parked and nothing can run";
    return NULL;
}

static void model_print(const model_state *before, uint32_t act)
{
    static const char *const who[NTH] = {"R0", "R1", "W0", "W1", "C0", "C1"};
    int a = (int)act;
    if (a < NTH) {
        const char *verb = "none";
        switch (before->pc[a]) {
        case P_TRY:
            if (is_writer(a))
                verb = "try exclusive";
            else if (a < NREAD)
                verb = "try shared";
            else
                verb = "try shared, skip if busy";
            break;
        case P_PARK: verb = "park on the latch word"; break;
        case P_HOLD: verb = is_writer(a) ? "change the frame (DIRTY, new version)" : "hold shared"; break;
        case P_CLAIM: verb = "copy the frame and claim it for a write"; break;
        case P_REL: verb = is_writer(a) ? "release exclusive, unpark waiters" : "release shared, unpark waiters"; break;
        default: break;
        }
        printf("%s %s", who[a], verb);
    } else {
        printf("write completion (clears IO)");
    }
}

int main(void)
{
    model_state init;
    uint32_t n = 0;
    memset(&init, 0, sizeof init);
    for (int t = 0; t < NTH; t++) init.pc[t] = P_TRY;
    for (int t = WIDX0; t < CIDX0; t++) init.left[t] = WRITER_TURNS - 1;
    int r = search_run(&init, &n);
    if (r == 0) printf("frame_latch: %u states explored, no violation\n", n);
    return r;
}
