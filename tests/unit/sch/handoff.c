/* A worker task and the host thread in sch_request_run pass one slab back and forth, and the task ends before, after
 * and during the host's turn with the slab. */
#include "sch_test.h"

static const uint8_t from_host[5] = {'g', 'r', 'a', 'p', 'h'};
static const uint8_t to_host[5] = {'n', 'o', 'd', 'e', 's'};

enum handoff_mode { HANDOFF_STREAM, HANDOFF_EARLY, HANDOFF_LATE, HANDOFF_DURING, HANDOFF_FAILING };

struct handoff_run {
    struct sch *sch;
    struct sch_handoff slot;
    struct sch_owner *owner;
    enum handoff_mode mode;
    uint32_t phase;
    uint32_t provider_calls;
    bool received;
    bool matched;
    _Atomic uint32_t cancel;
    _Atomic uint32_t never;
    _Atomic uint32_t ended;
};

static enum sch_turn_result stream_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct handoff_run *run = state;
    switch (run->phase++) {
    case 0: *status = sch_handoff(&run->slot, SCH_HANDOFF_FROM_HOST, wait); break;
    case 1:
        run->received = run->slot.len == 5 && memcmp(run->slot.slab.ptr, from_host, 5) == 0;
        memcpy(run->slot.slab.ptr, to_host, 5);
        run->slot.len = 5;
        *status = sch_handoff(&run->slot, SCH_HANDOFF_TO_HOST, wait);
        break;
    default: *status = CN_OK; return SCH_DONE;
    }
    return *status == CN_WAIT ? SCH_WAIT : SCH_DONE;
}

// cppcheck-suppress constParameterCallback ; sch_handoff_fn fixes the signature
static cn_status stream_provider(void *ctx, uint8_t *slab, uint32_t *len)
{
    struct handoff_run *run = ctx;
    if (run->provider_calls++ == 0) {
        memcpy(slab, from_host, 5);
        *len = 5;
    } else {
        run->matched = *len == 5 && memcmp(slab, to_host, 5) == 0;
        *len = 0;
    }
    return CN_OK;
}

/* Hands the slab over once, then waits until cancelled; the early task is cancelled before its first turn. */
static enum sch_turn_result cancelled_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct handoff_run *run = state;
    if (run->mode == HANDOFF_EARLY || sch_cancelled(run->owner)) {
        // The task gives its slot up while the host may still hold the slab.
        if (run->mode == HANDOFF_DURING) sch_handoff_deinit(&run->slot);
        atomic_store_explicit(&run->ended, 1, memory_order_release);
        *status = CN_ERR_CANCELLED;
        return SCH_DONE;
    }
    if (run->phase++ == 0) {
        *status = sch_handoff(&run->slot, SCH_HANDOFF_FROM_HOST, wait);
        return SCH_WAIT;
    }
    sch_wait_arm(wait, &run->never, 0);
    return SCH_WAIT;
}

/* During: cancels and lets the task end, then still writes the whole slab. Failing: returns an error. */
// cppcheck-suppress constParameterCallback ; sch_handoff_fn fixes the signature
static cn_status cancel_provider(void *ctx, uint8_t *slab, uint32_t *len)
{
    struct handoff_run *run = ctx;
    run->provider_calls++;
    if (run->mode == HANDOFF_FAILING) return CN_ERR_IO;
    if (run->mode == HANDOFF_DURING) {
        atomic_store_explicit(&run->cancel, 1, memory_order_release);
        sch_wake(run->sch, &run->cancel);
        if (!sch_test_wait_count(&run->ended, 1)) return CN_ERR_IO;
        memset(slab, 7, MEM_SLAB_BYTES);
    }
    *len = 5;
    return CN_OK;
}

static int cancel_now(void *)
{
    return 1;
}

static cn_status handoff_case(struct sch_test *test, mem_account account, enum handoff_mode mode,
                              struct handoff_run *run)
{
    *run = (struct handoff_run){.sch = test->sch, .mode = mode};
    if (sch_handoff_init(test->runtime, account, &run->slot) != CN_OK ||
        sch_owner_open(test->sch, SCH_TICKETS_DEFAULT, &run->cancel, &run->owner) != CN_OK)
        return CN_ERR_INTERNAL;
    bool stream = mode == HANDOFF_STREAM;
    struct sch_request request = {.turn = stream ? stream_turn : cancelled_turn,
                                  .state = run,
                                  .owner = run->owner,
                                  .handoff = &run->slot,
                                  .provider = stream ? stream_provider : cancel_provider,
                                  .provider_ctx = run};
    cn_status status = sch_request_run(test->sch, &request, mode == HANDOFF_LATE ? 5 : 0,
                                       mode == HANDOFF_LATE ? cancel_now : nullptr, nullptr);
    sch_owner_close(test->sch, run->owner);
    return status;
}

CN_TEST(u_sch_handoff)
{
    static struct handoff_run run;
    struct sch_test test;
    struct sch_handoff spare;
    mem_account account = 0;
    CN_CHECK(sch_test_start(&test, 1) == CN_OK);
    CN_CHECK(mem_account_open(test.runtime, 1, 1, &account) == CN_OK);
    CN_CHECK(handoff_case(&test, account, HANDOFF_STREAM, &run) == CN_OK);
    CN_CHECK(run.received && run.matched && run.provider_calls == 2);
    // The account holds one slab, which the slot has until deinit.
    CN_CHECK(sch_handoff_init(test.runtime, account, &spare) == CN_ERR_NO_GRANT);
    sch_handoff_deinit(&spare);
    sch_handoff_deinit(&run.slot);
    mem_account_close(test.runtime, account);
    sch_test_stop(&test);
}

CN_TEST(u_sch_handoff_cancel)
{
    static struct handoff_run run;
    struct sch_test test;
    struct sch_handoff again;
    mem_account account = 0;
    CN_CHECK(sch_test_start(&test, 1) == CN_OK);
    CN_CHECK(mem_account_open(test.runtime, 1, 1, &account) == CN_OK);

    // Ended before any handover: the slot is closed, so a host that still waits on it returns.
    CN_CHECK(handoff_case(&test, account, HANDOFF_EARLY, &run) == CN_ERR_CANCELLED && run.provider_calls == 0);
    CN_CHECK(sch_handoff_host(test.sch, &run.slot, cancel_provider, &run) == CN_ERR_CANCELLED);
    sch_handoff_deinit(&run.slot);

    // Cancelled by the host's poll after the last handover.
    CN_CHECK(handoff_case(&test, account, HANDOFF_LATE, &run) == CN_ERR_CANCELLED && run.provider_calls == 1);
    sch_handoff_deinit(&run.slot);

    // A provider error cancels the task and is what the request returns.
    CN_CHECK(handoff_case(&test, account, HANDOFF_FAILING, &run) == CN_ERR_IO && run.ended == 1);
    sch_handoff_deinit(&run.slot);

    // The task ends and drops its slot while the provider still writes the slab; the host returns the slab.
    CN_CHECK(handoff_case(&test, account, HANDOFF_DURING, &run) == CN_ERR_CANCELLED && run.provider_calls == 1);
    CN_CHECK(sch_handoff_init(test.runtime, account, &again) == CN_OK);
    sch_handoff_deinit(&again);
    mem_account_close(test.runtime, account);
    sch_test_stop(&test);
}
