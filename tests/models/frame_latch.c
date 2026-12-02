/* Frame latch with readers, writers and cleaners, and the frame state word they share. */
#include <stdbool.h>
#include <stdint.h>

#define NREADERS        2
#define NWRITERS        2
#define NCLEANERS       2
#define NTHREADS        (NREADERS + NWRITERS + NCLEANERS)
#define FIRST_WRITER    NREADERS
#define FIRST_CLEANER   (NREADERS + NWRITERS)
#define WRITER_TURNS    2
#define NACTIONS        (NTHREADS + 1)
#define EXCL_BIT        (1u << 31)
#define WAITERS_BIT     (1u << 30)
#define WRITER_WAIT_BIT (1u << 29)
#define COUNT_MASK      (WRITER_WAIT_BIT - 1)
#define HOLD_MASK       (EXCL_BIT | COUNT_MASK)

enum { PHASE_TRY, PHASE_PARK, PHASE_PARKED, PHASE_HOLD, PHASE_RELEASE, PHASE_CLAIM, PHASE_DONE };

typedef struct {
    uint32_t latch;
    uint32_t latch_at_park[NTHREADS];
    uint8_t phase[NTHREADS];
    uint8_t writes_left[NTHREADS];
    uint8_t dirty, write_in_flight, frame_version, disk_version, write_image_version;
    uint8_t padding[3]; /* no trailing padding: states compare as bytes */
} model_state;
static_assert(sizeof(model_state) == 4 + 4 * NTHREADS + 2 * NTHREADS + 5 + 3, "model_state must have no padding");

/* Actions 0..NTHREADS-1 step a thread; action NTHREADS completes the write in flight. */
#define MODEL_NAME       "frame_latch"
#define MODEL_MAX_ACTS   NACTIONS
#define MODEL_MAX_STATES (1u << 21)
#include "state_search.h"

static bool is_writer(int thread)
{
    return thread >= FIRST_WRITER && thread < FIRST_CLEANER;
}
static bool can_take_shared(const model_state *state)
{
    return (state->latch & (EXCL_BIT | WRITER_WAIT_BIT)) == 0;
}
static bool can_take_exclusive(const model_state *state)
{
    return (state->latch & HOLD_MASK) == 0;
}

static void wake_all(model_state *state)
{
    state->latch &= ~WAITERS_BIT;
    for (int i = 0; i < NTHREADS; i++)
        if (state->phase[i] == PHASE_PARKED) state->phase[i] = PHASE_TRY;
}

static void step_thread(model_state *state, int thread)
{
    switch (state->phase[thread]) {
    case PHASE_TRY:
        if (is_writer(thread)) {
            if (can_take_exclusive(state)) {
                state->latch = (state->latch | EXCL_BIT) & ~WRITER_WAIT_BIT;
                state->phase[thread] = PHASE_HOLD;
            } else {
#if CN_MODEL_BROKEN
                /* Broken: a failed exclusive acquire does not set bit 29, so a parked writer can have both bits clear.
                 */
                state->latch |= WAITERS_BIT;
#else
                state->latch |= WAITERS_BIT | WRITER_WAIT_BIT;
#endif
                state->latch_at_park[thread] = state->latch;
                state->phase[thread] = PHASE_PARK;
            }
        } else if (can_take_shared(state)) {
            state->latch += 1;
            state->phase[thread] = thread < NREADERS ? PHASE_HOLD : PHASE_CLAIM;
        } else if (thread < NREADERS) {
            state->latch |= WAITERS_BIT;
            state->latch_at_park[thread] = state->latch;
            state->phase[thread] = PHASE_PARK;
        } else {
            /* cppcheck-suppress arrayIndexOutOfBoundsCond ; model_apply passes only thread < NTHREADS */
            state->phase[thread] = PHASE_DONE;
        }
        break;
    case PHASE_PARK:
        state->phase[thread] = state->latch == state->latch_at_park[thread] ? PHASE_PARKED : PHASE_TRY;
        state->latch_at_park[thread] = 0;
        break;
    case PHASE_HOLD:
        if (is_writer(thread)) {
            state->dirty = 1;
            state->frame_version++;
        }
        state->phase[thread] = PHASE_RELEASE;
        break;
    case PHASE_CLAIM:
        if (state->dirty && !state->write_in_flight) {
            state->dirty = 0;
            state->write_in_flight = 1;
            state->write_image_version = state->frame_version;
        }
        state->phase[thread] = PHASE_RELEASE;
        break;
    case PHASE_RELEASE:
        if (is_writer(thread))
            state->latch &= ~EXCL_BIT;
        else
            state->latch -= 1;
        if ((state->latch & HOLD_MASK) == 0 && (state->latch & WAITERS_BIT)) wake_all(state);
        if (is_writer(thread) && state->writes_left[thread] > 0) {
            state->writes_left[thread]--;
            state->phase[thread] = PHASE_TRY;
        } else {
            state->phase[thread] = PHASE_DONE;
        }
        break;
    default: break;
    }
}

static int model_acts(const model_state *state, uint32_t *acts)
{
    int n = 0;
    for (int i = 0; i < NACTIONS; i++) {
        bool enabled =
            i < NTHREADS ? state->phase[i] != PHASE_PARKED && state->phase[i] != PHASE_DONE : state->write_in_flight;
        if (enabled) acts[n++] = (uint32_t)i;
    }
    return n;
}

static const char *model_apply(const model_state *state, uint32_t act, model_state *next)
{
    *next = *state;
    if (act < NTHREADS) {
        step_thread(next, (int)act);
    } else {
        next->disk_version = next->write_image_version;
        next->write_in_flight = 0;
        next->write_image_version = 0;
    }
    return NULL;
}

static const char *model_check(const model_state *state, const uint32_t *, int n)
{
    uint32_t shared_holders = 0, exclusive_holders = 0;
    for (int thread = 0; thread < NTHREADS; thread++) {
        uint8_t phase = state->phase[thread];
        if (is_writer(thread)) {
            if (phase == PHASE_HOLD || phase == PHASE_RELEASE) exclusive_holders++;
        } else if (phase == PHASE_HOLD || phase == PHASE_RELEASE || phase == PHASE_CLAIM) {
            shared_holders++;
        }
    }
    if (exclusive_holders > 1) return "two writers hold the latch";
    if (exclusive_holders == 1 && shared_holders != 0) return "a reader holds the latch together with the writer";
    if ((state->latch & COUNT_MASK) != shared_holders) return "shared count differs from the shared holders";
    if (((state->latch & EXCL_BIT) != 0) != (exclusive_holders == 1)) return "exclusive bit differs from the writer";
    uint32_t parked = 0, live = 0;
    for (int thread = 0; thread < NTHREADS; thread++) {
        if (state->phase[thread] == PHASE_PARKED)
            parked++;
        else if (state->phase[thread] != PHASE_DONE)
            live++;
        if (state->phase[thread] == PHASE_PARKED && (state->latch & WAITERS_BIT) == 0)
            return "parked without the waiters bit";
        if (state->phase[thread] == PHASE_PARKED && is_writer(thread) &&
            (state->latch & (EXCL_BIT | WRITER_WAIT_BIT)) == 0)
            return "parked writer with neither bit 31 nor bit 29 set";
    }
    if (parked != 0 && live == 0 && (state->latch & HOLD_MASK) == 0)
        return "lost wake-up: every live thread is parked and the latch is free";
    if (!state->dirty && !state->write_in_flight && state->disk_version != state->frame_version)
        return "clean frame differs from disk: a change was lost";
    if (n == 0)
        for (int thread = 0; thread < NTHREADS; thread++)
            if (state->phase[thread] != PHASE_DONE) return "deadlock: a thread is parked and nothing can run";
    return NULL;
}

static void model_print(const model_state *before, uint32_t act)
{
    static const char *const thread_names[NTHREADS] = {"R0", "R1", "W0", "W1", "C0", "C1"};
    int action = (int)act;
    if (action < NTHREADS) {
        const char *verb = "none";
        switch (before->phase[action]) {
        case PHASE_TRY:
            if (is_writer(action))
                verb = "try exclusive";
            else if (action < NREADERS)
                verb = "try shared";
            else
                verb = "try shared, skip if busy";
            break;
        case PHASE_PARK: verb = "park on the latch word"; break;
        case PHASE_HOLD: verb = is_writer(action) ? "change the frame (DIRTY, new version)" : "hold shared"; break;
        case PHASE_CLAIM: verb = "copy the frame and claim it for a write"; break;
        case PHASE_RELEASE:
            verb = is_writer(action) ? "release exclusive, unpark waiters" : "release shared, unpark waiters";
            break;
        default: break;
        }
        printf("%s %s", thread_names[action], verb);
    } else {
        printf("write completion (clears IO)");
    }
}

int main(void)
{
    model_state initial_state;
    uint32_t explored = 0;
    memset(&initial_state, 0, sizeof initial_state);
    for (int thread = 0; thread < NTHREADS; thread++) initial_state.phase[thread] = PHASE_TRY;
    for (int thread = FIRST_WRITER; thread < FIRST_CLEANER; thread++)
        initial_state.writes_left[thread] = WRITER_TURNS - 1;
    int result = search_run(&initial_state, &explored);
    if (result == 0) printf("frame_latch: %u states explored, no violation\n", explored);
    return result;
}
