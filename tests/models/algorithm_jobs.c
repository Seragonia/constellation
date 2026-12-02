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
    uint8_t graph_version;
    uint8_t view_dirty;
    uint8_t frozen_unsynced;
    uint8_t drain_count;
    uint8_t submit_tried;
    uint8_t phase;
    uint8_t submit_version;
    uint8_t pinned_version;
    uint8_t root_version[2];
    uint8_t root_durable[2];
    uint8_t root_has_pin[2];
    uint8_t last_slot;
    uint8_t crash_count;
    uint8_t row_inflight;
    uint8_t acked_position;
    uint8_t row_mismatch;
    uint8_t output_rows[NROWS];
} model_state;

#define MODEL_NAME       "algorithm_jobs"
#define MODEL_MAX_ACTS   A_COUNT
#define MODEL_MAX_STATES (1u << 20)
#include "state_search.h"

static uint8_t row_of(uint8_t version, uint8_t position)
{
    return (uint8_t)((version + 1) * 10 + position);
}

static bool action_enabled(const model_state *state, int action)
{
    switch (action) {
    case A_COMMIT: return (state->phase == PH_IDLE || state->phase == PH_RUNNING) && state->graph_version < GMAX;
    case A_DRAIN: return state->drain_count < DRAINS_MAX;
    case A_HOLD: return state->phase == PH_IDLE && !state->submit_tried;
    case A_SYNC: return state->phase == PH_FROZEN;
    case A_ROOT_A:
#if CN_MODEL_BROKEN
        /* Broken rule: the first root with the pin is written before the frozen view is synced. */
        return state->phase == PH_FROZEN || (state->phase == PH_SYNCED && state->frozen_unsynced == 0);
#else
        return state->phase == PH_SYNCED && state->frozen_unsynced == 0;
#endif
    case A_ROOT_B: return state->phase == PH_ROOT_A;
    case A_DELIVER: return state->phase == PH_RUNNING && !state->row_inflight && state->acked_position < NROWS;
    case A_ACK: return state->phase == PH_RUNNING && state->row_inflight;
    case A_CRASH: return state->crash_count < CRASHES_MAX;
    default: return false;
    }
}

static int model_acts(const model_state *state, uint32_t *acts)
{
    int n = 0;
    for (int action = 0; action < A_COUNT; action++)
        if (action_enabled(state, action)) acts[n++] = (uint32_t)action;
    return n;
}

static const char *model_apply(const model_state *state, uint32_t action, model_state *out)
{
    model_state next = *state;
    uint8_t other_slot = (uint8_t)(1 - state->last_slot);
    switch (action) {
    case A_COMMIT:
        next.graph_version = (uint8_t)(next.graph_version + 1);
        next.view_dirty = 1;
        break;
    case A_DRAIN:
        next.drain_count = (uint8_t)(next.drain_count + 1);
        next.view_dirty = 1;
        break;
    case A_HOLD:
        next.submit_tried = 1;
        next.phase = PH_FROZEN;
        next.submit_version = state->graph_version;
        next.frozen_unsynced = state->view_dirty;
        next.view_dirty = 0;
        break;
    case A_SYNC:
        next.frozen_unsynced = 0;
        next.phase = PH_SYNCED;
        break;
    case A_ROOT_A:
        next.root_version[other_slot] = state->submit_version;
        next.root_durable[other_slot] = (uint8_t)(state->frozen_unsynced == 0);
        next.root_has_pin[other_slot] = 1;
        next.last_slot = other_slot;
        next.phase = PH_ROOT_A;
        break;
    case A_ROOT_B:
        next.root_version[other_slot] = state->root_version[state->last_slot];
        next.root_durable[other_slot] = state->root_durable[state->last_slot];
        next.root_has_pin[other_slot] = state->root_has_pin[state->last_slot];
        next.phase = PH_RUNNING;
        next.pinned_version = state->submit_version;
        break;
    case A_DELIVER: {
        if (state->acked_position >= NROWS) return "a row was delivered past the last position";
        uint8_t position = state->acked_position;
        uint8_t row = row_of(state->pinned_version, position);
        if (state->output_rows[position] == 0) {
            next.output_rows[position] = row;
        } else if (state->output_rows[position] != row) {
            next.row_mismatch = 1;
        }
        next.row_inflight = 1;
        break;
    }
    case A_ACK:
        next.row_inflight = 0;
        next.acked_position = (uint8_t)(state->acked_position + 1);
        break;
    case A_CRASH:
        next.crash_count = (uint8_t)(state->crash_count + 1);
        next.row_inflight = 0;
        next.view_dirty = 0;
        next.frozen_unsynced = 0;
        next.phase = state->root_has_pin[state->last_slot] ? PH_RUNNING : PH_IDLE;
        next.pinned_version = state->root_has_pin[state->last_slot] ? state->root_version[state->last_slot] : 0;
        break;
    default: break;
    }
    *out = next;
    return NULL;
}

static const char *model_check(const model_state *state, const uint32_t *, int)
{
    for (uint8_t slot = 0; slot < 2; slot++) {
        if (state->root_has_pin[slot] && !state->root_durable[slot]) {
            return "a root record pins an image that is not durable";
        }
        if (!state->root_durable[slot]) {
            return "a root record names an image that is not durable";
        }
    }
    if (state->row_mismatch) {
        return "a position was delivered again with another row";
    }
    if (state->phase == PH_RUNNING && state->pinned_version != state->submit_version) {
        return "the job reads a version other than the one at its submission";
    }
    for (uint8_t position = 0; position < NROWS; position++) {
        if (state->output_rows[position] == 0) {
            continue;
        }
        if (position > state->acked_position) {
            return "a position is delivered beyond the acknowledged one";
        }
        if (position > 0 && state->output_rows[position - 1] == 0) {
            return "output positions have a gap";
        }
        if (state->phase == PH_RUNNING && state->output_rows[position] != row_of(state->pinned_version, position)) {
            return "a delivered row is not the row of the pinned version";
        }
    }
    if (state->acked_position == NROWS) {
        for (uint8_t position = 0; position < NROWS; position++) {
            if (state->output_rows[position] != row_of(state->submit_version, position)) {
                return "the finished job's rows differ from the rows at its submission";
            }
        }
    }
    return NULL;
}

static void model_print(const model_state *, uint32_t action)
{
    printf("%s", action_name[action]);
}

int main(void)
{
    model_state initial = {.root_durable = {1, 1}};
    uint32_t state_count = 0;
    int status = search_run(&initial, &state_count);
    if (status == 0) printf("algorithm_jobs: %u states explored, no violation\n", state_count);
    return status;
}
