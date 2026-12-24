/* The rank checker over latches, gates and turns: wrong orders, latches held across waits, and edits left open at the
 * end of a turn all trap. */
#include "sch_test.h"

static enum sch_turn_result latched_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    sch_latch_shared(state, OS_RANK_TREE_LATCH);
    *status = CN_OK;
    return SCH_DONE; // traps: the turn ends holding a latch
}

struct open_edit {
    struct sch *sch;
    struct sch_gate gate;
};

static enum sch_turn_result open_edit_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct open_edit *edit = state;
    *status = sch_edit_begin(edit->sch, &edit->gate, wait);
    return *status == CN_WAIT ? SCH_WAIT : SCH_DONE; // traps: the turn ends with the edit open
}

/* Runs turn as the only task of a one-worker scheduler and waits for the trap to end the process; *sch is set before
 * the turn runs. */
static void rank_checker_turn(sch_turn_fn *turn, void *state, struct sch **sch)
{
    struct sch_test test;
    struct sch_owner *owner = nullptr;
    struct sch_task *task = nullptr;
    if (sch_test_start(&test, 1) != CN_OK) return;
    *sch = test.sch;
    if (sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK &&
        sch_task_spawn(test.sch, owner, SCH_CLASS_STATEMENT, turn, state, &task) == CN_OK) {
        _Atomic uint32_t never = 0;
        for (;;) os_park(&never, 0, UINT32_MAX);
    }
}

static enum sch_turn_result parked_turn(void *state, struct sch_wait_desc *wait, cn_status *)
{
    sch_wait_arm(wait, state, 0);
    return SCH_WAIT;
}

/* An owner whose one task stays parked, so closing it parks the host. */
static struct sch_owner *rank_checker_parked_owner(struct sch **sch)
{
    static _Atomic uint32_t never;
    struct sch_test test;
    struct sch_owner *owner = nullptr;
    struct sch_task *task = nullptr;
    if (sch_test_start(&test, 1) != CN_OK || sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) != CN_OK ||
        sch_task_spawn(test.sch, owner, SCH_CLASS_STATEMENT, parked_turn, &never, &task) != CN_OK)
        return nullptr;
    *sch = test.sch;
    return owner;
}

static void rank_checker_child(const char *mode)
{
    _Atomic uint32_t path = 0, leaf = 0;
    struct sch_wait_desc wait = {0};
    struct sch_gate gate = {0};
    if (strcmp(mode, "leaf_first") == 0) {
        sch_latch_excl(&leaf, OS_RANK_SPACE_MAP_LATCH);
        sch_latch_excl(&path, OS_RANK_TREE_LATCH); // traps
    } else if (strcmp(mode, "edit_latched") == 0) {
        sch_latch_shared(&path, OS_RANK_TREE_LATCH);
        (void)sch_edit_begin(nullptr, &gate, &wait); // traps
    } else if (strcmp(mode, "park_latched") == 0) {
        struct sch *sch = nullptr;
        struct sch_owner *owner = rank_checker_parked_owner(&sch);
        sch_latch_shared(&path, OS_RANK_TREE_LATCH);
        if (owner != nullptr) sch_owner_close(sch, owner); // traps in its park
    } else if (strcmp(mode, "turn_latched") == 0) {
        struct sch *sch = nullptr;
        rank_checker_turn(latched_turn, &path, &sch);
    } else if (strcmp(mode, "edit_open") == 0) {
        static struct open_edit edit;
        rank_checker_turn(open_edit_turn, &edit, &edit.sch);
    }
    _Exit(0);
}

struct page_read {
    struct sch *sch;
    struct sch_gate gate;
    os_io req;
    uint32_t handled;
    cn_status status;
    _Atomic uint32_t done;
};

static void page_read_complete(os_io *req)
{
    struct page_read *read = req->owner;
    read->handled++;
}

static enum sch_turn_result page_read_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct page_read *read = state;
    *status = sch_edit_begin(read->sch, &read->gate, wait);
    if (*status == CN_WAIT) return SCH_WAIT;
    os_io *batch = &read->req;
    read->status = os_io_submit(&batch, 1);
    if (read->status == CN_OK) {
        sch_wait_io(read->sch, &read->req);
        read->status = read->req.status;
    }
    sch_edit_end(read->sch, &read->gate);
    atomic_store_explicit(&read->done, 1, memory_order_release);
    return SCH_DONE;
}

CN_TEST(u_sch_rank_checker)
{
    const char *mode = os_test_mode();
    if (mode[0] != 0) rank_checker_child(mode);
    CN_CHECK(os_test_child("u_sch_rank_checker", "leaf_first", "") != 0);
    CN_CHECK(os_test_child("u_sch_rank_checker", "edit_latched", "") != 0);
    CN_CHECK(os_test_child("u_sch_rank_checker", "park_latched", "") != 0);
    CN_CHECK(os_test_child("u_sch_rank_checker", "turn_latched", "") != 0);
    CN_CHECK(os_test_child("u_sch_rank_checker", "edit_open", "") != 0);
    CN_CHECK(os_test_child("u_sch_rank_checker", "none", "") == 0);

    // The staged-run hold: first the space-map leaf pinned with BUF_PIN, which takes no rank, then the path (parent,
    // then child), then the leaf latched. Also a try toward a lower rank.
    _Atomic uint32_t parent = 0, child = 0, leaf = 0, clock_frame = 0;
    sch_latch_shared(&parent, OS_RANK_TREE_LATCH);
    sch_latch_excl(&child, OS_RANK_TREE_LATCH);
    sch_latch_excl(&leaf, OS_RANK_SPACE_MAP_LATCH);
    os_mutex clock_lock;
    os_mutex_init(&clock_lock, OS_RANK_CLOCK);
    os_mutex_lock(&clock_lock);
    CN_CHECK(sch_latch_try_shared(&clock_frame, OS_RANK_TREE_LATCH));
    sch_latch_release_shared(&clock_frame, OS_RANK_TREE_LATCH);
    os_mutex_unlock(&clock_lock);
    os_mutex_deinit(&clock_lock);
    sch_latch_release_excl(&leaf, OS_RANK_SPACE_MAP_LATCH);
    sch_latch_release_excl(&child, OS_RANK_TREE_LATCH);
    sch_latch_release_shared(&parent, OS_RANK_TREE_LATCH);
    CN_CHECK(os_rank_held() == 0);

    // An edit that waits for a page read with no latch held passes, and the collector has run the handler of the read
    // once.
    static struct sch_test_file pages;
    static struct page_read read;
    CN_CHECK(sch_test_file_open(&pages, "sch_rank"));
    read = (struct page_read){.req = sch_test_read(&pages, 0, page_read_complete, &read)};
    struct sch_test test;
    struct sch_owner *owner = nullptr;
    struct sch_task *task = nullptr;
    CN_CHECK(sch_test_start(&test, 1) == CN_OK);
    read.sch = test.sch;
    CN_CHECK(sch_owner_open(test.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK);
    CN_CHECK(sch_task_spawn(test.sch, owner, SCH_CLASS_STATEMENT, page_read_turn, &read, &task) == CN_OK);
    sch_test_wait_count(&read.done, 1);
    CN_CHECK(read.status == CN_OK && read.handled == 1);
    sch_owner_close(test.sch, owner);
    sch_test_stop(&test);
    sch_test_file_close(&pages);
}
