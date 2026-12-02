/* A worker task hands one slab to the host thread and back, in both directions. */
#include "sch_test.h"

static const uint8_t from_host[5] = {'g', 'r', 'a', 'p', 'h'};
static const uint8_t to_host[5] = {'n', 'o', 'd', 'e', 's'};

struct handoff_run {
    struct sch *sch;
    struct sch_handoff slot;
    uint32_t phase;
    _Atomic uint32_t done;
    bool received;
};

static enum sch_turn_result handoff_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct handoff_run *run = state;
    switch (run->phase++) {
    case 0: *status = sch_handoff(run->sch, &run->slot, SCH_HANDOFF_FROM_HOST, wait); break;
    case 1:
        run->received = run->slot.len == 5 && memcmp(run->slot.slab.ptr, from_host, 5) == 0;
        memcpy(run->slot.slab.ptr, to_host, 5);
        run->slot.len = 5;
        *status = sch_handoff(run->sch, &run->slot, SCH_HANDOFF_TO_HOST, wait);
        break;
    default:
        atomic_store_explicit(&run->done, 1, memory_order_release);
        *status = CN_OK;
        return SCH_DONE;
    }
    return *status == CN_WAIT ? SCH_WAIT : SCH_DONE;
}

static cn_status fill_provider(void *, uint8_t *slab, uint32_t *len)
{
    memcpy(slab, from_host, 5);
    *len = 5;
    return CN_OK;
}

// cppcheck-suppress constParameterCallback ; sch_handoff_fn fixes the signature
static cn_status drain_provider(void *ctx, uint8_t *slab, uint32_t *len)
{
    bool *matched = ctx;
    *matched = *len == 5 && memcmp(slab, to_host, 5) == 0;
    *len = 0;
    return CN_OK;
}

CN_TEST(u_sch_handoff)
{
    static struct handoff_run run;
    run = (struct handoff_run){0};
    struct sch_test test;
    struct sch_owner *owner = nullptr;
    struct sch_task *task = nullptr;
    struct sch_handoff spare;
    mem_account account = 0;
    bool matched = false;
    CN_CHECK(sch_test_start(&test, 1) == CN_OK);
    CN_CHECK(mem_account_open(test.runtime, 1, 1, &account) == CN_OK);
    CN_CHECK(sch_handoff_init(test.runtime, account, &run.slot) == CN_OK);
    CN_CHECK(sch_handoff_init(test.runtime, account, &spare) == CN_ERR_NO_GRANT);
    sch_handoff_deinit(&spare);
    run.sch = test.sch;
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK);
    CN_CHECK(sch_task_spawn(test.sch, owner, SCH_CLASS_STATEMENT, handoff_turn, &run, &task) == CN_OK);
    CN_CHECK(sch_handoff_host(test.sch, &run.slot, fill_provider, nullptr) == CN_OK);
    CN_CHECK(sch_handoff_host(test.sch, &run.slot, drain_provider, &matched) == CN_OK);
    CN_CHECK(sch_test_wait_count(&run.done, 1));
    CN_CHECK(run.received && matched);
    sch_handoff_deinit(&run.slot);
    mem_account_close(test.runtime, account);
    sch_owner_close(test.sch, owner);
    sch_test_stop(&test);
}
