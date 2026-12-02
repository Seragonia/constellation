/* Resumable algorithm jobs: pinned views, durable acks and crashes. */
#include <stdbool.h>
#include <stdint.h>

#define GMAX        2
#define DRAINS_MAX  2
#define CRASHES_MAX 2
#define NROWS       3

enum { PH_IDLE, PH_FROZEN, PH_SYNCED, PH_ROOT_A, PH_RUNNING };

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
    uint8_t pos;
    uint8_t mismatch;
    uint8_t rows[NROWS];
} model_state;

#define MODEL_NAME       "algorithm_jobs"
#define MODEL_MAX_ACTS   A_COUNT
#define MODEL_MAX_STATES (1u << 20)
#include "state_search.h"

static uint8_t row_of(uint8_t snap, uint8_t p)
{
    return (uint8_t)((snap + 1) * 10 + p);
}

static bool enabled(const model_state *s, int a)
{
    switch (a) {
    case A_COMMIT: return (s->phase == PH_IDLE || s->phase == PH_RUNNING) && s->g < GMAX;
    case A_DRAIN: return s->drains < DRAINS_MAX;
    case A_HOLD: return s->phase == PH_IDLE && !s->sub_tried;
    case A_SYNC: return s->phase == PH_FROZEN;
    case A_ROOT_A:
#if CN_MODEL_BROKEN
        /* Broken rule: the first root with the pin is written before the frozen view is synced. */
        return s->phase == PH_FROZEN || (s->phase == PH_SYNCED && s->rdirty == 0);
#else
        return s->phase == PH_SYNCED && s->rdirty == 0;
#endif
    case A_ROOT_B: return s->phase == PH_ROOT_A;
    case A_DELIVER: return s->phase == PH_RUNNING && !s->inflight && s->pos < NROWS;
    case A_ACK: return s->phase == PH_RUNNING && s->inflight;
    case A_CRASH: return s->crashes < CRASHES_MAX;
    default: return false;
    }
}

static int model_acts(const model_state *s, uint32_t *acts)
{
    int n = 0;
    for (int a = 0; a < A_COUNT; a++)
        if (enabled(s, a)) acts[n++] = (uint32_t)a;
    return n;
}

static const char *model_apply(const model_state *s, uint32_t act, model_state *out)
{
    model_state n = *s;
    uint8_t other = (uint8_t)(1 - s->last);
    switch (act) {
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
        n.phase = PH_FROZEN;
        n.ref_g = s->g;
        n.rdirty = s->dirty;
        n.dirty = 0;
        break;
    case A_SYNC:
        n.rdirty = 0;
        n.phase = PH_SYNCED;
        break;
    case A_ROOT_A:
        n.slot_g[other] = s->ref_g;
        n.slot_dur[other] = (uint8_t)(s->rdirty == 0);
        n.slot_pin[other] = 1;
        n.last = other;
        n.phase = PH_ROOT_A;
        break;
    case A_ROOT_B:
        n.slot_g[other] = s->slot_g[s->last];
        n.slot_dur[other] = s->slot_dur[s->last];
        n.slot_pin[other] = s->slot_pin[s->last];
        n.phase = PH_RUNNING;
        n.pin_g = s->ref_g;
        break;
    case A_DELIVER:
        if (s->pos >= NROWS) return "a row was delivered past the last position";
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
        break;
    case A_CRASH:
        n.crashes = (uint8_t)(s->crashes + 1);
        n.inflight = 0;
        n.dirty = 0;
        n.rdirty = 0;
        n.phase = s->slot_pin[s->last] ? PH_RUNNING : PH_IDLE;
        n.pin_g = s->slot_pin[s->last] ? s->slot_g[s->last] : 0;
        break;
    default: break;
    }
    *out = n;
    return NULL;
}

static const char *model_check(const model_state *s, const uint32_t *, int)
{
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
    if (s->phase == PH_RUNNING && s->pin_g != s->ref_g) {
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
        if (s->phase == PH_RUNNING && s->rows[p] != row_of(s->pin_g, p)) {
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

static void model_print(const model_state *, uint32_t act)
{
    printf("%s", action_name[act]);
}

int main(void)
{
    model_state init = {.slot_dur = {1, 1}};
    uint32_t n = 0;
    int r = search_run(&init, &n);
    if (r == 0) printf("algorithm_jobs: %u states explored, no violation\n", n);
    return r;
}
