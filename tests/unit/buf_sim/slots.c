/* os_sim: what a file slot promises around its binding. The first halt wins, a halted batch wakes the collector, a
 * lease fails once the binding has ended, and the pool outlives the completions of its own requests. */
#include "buf_test.h"
#include "os_sim.h"

struct slot_run {
    struct buf_test test;
    struct buf_test_file db;
    uint32_t caught;
};

static cn_status slot_open(struct slot_run *run, uint64_t seed, uint32_t n_workers, const char *name)
{
    os_sim_reset(seed);
    *run = (struct slot_run){0};
    CN_TRY(buf_test_start(&run->test, n_workers, 64ull << 20));
    return buf_test_file_open(&run->test, &run->db, name, false, BUF_TEST_SEED) ? CN_OK : CN_ERR_IO;
}

static void slot_discard_body(void *arg, uint32_t, int *)
{
    struct slot_run *run = arg;
    buf_discard_file(run->test.pool, run->db.slot);
}

static void slot_close(struct slot_run *run)
{
    (void)buf_test_run(&run->test, 1, slot_discard_body, run);
    buf_test_file_close(&run->db);
    buf_test_stop(&run->test);
}

/* Page 1 of epoch 1 is dirty, then the epoch advances, so buf_flush_gen(1) has it to write. */
static void halt_setup_body(void *arg, uint32_t, int *failed)
{
    struct slot_run *run = arg;
    buf_frame *frame = nullptr;
    buf_epoch_set(run->test.pool, run->db.slot, 1);
    for (uint64_t id = 1; id <= 2; id++) {
        CN_CHECK(buf_test_new(&run->test, &run->db, id, (uint8_t)id, &frame) == CN_OK);
        buf_unfix(run->test.pool, frame, BUF_EXCLUSIVE);
    }
    buf_epoch_advance(run->test.pool, run->db.slot);
}

static void halt_first_body(void *arg, uint32_t, int *failed)
{
    struct slot_run *run = arg;
    struct buf_test *test = &run->test;
    buf_frame *frame = nullptr;
    buf_file_halt(test->pool, run->db.slot, CN_ERR_DISK_FULL);
    buf_file_halt(test->pool, run->db.slot, CN_ERR_IO);
    uint64_t writes = os_sim_calls(OS_SIM_CALL_WRITE);
    CN_CHECK(buf_test_new(test, &run->db, 3, 3, &frame) == CN_ERR_DISK_FULL && frame == nullptr);
    buf_clean_step(test->pool, BUF_BATCH);
    buf_clean_step(test->pool, 0);
    CN_CHECK(buf_flush_gen(test->pool, run->db.slot, 1) == CN_ERR_DISK_FULL);
    CN_CHECK(os_sim_calls(OS_SIM_CALL_WRITE) == writes && buf_test_stats(test).frames_dirty == 2);
    struct buf_file_stats stats;
    buf_file_stats(test->pool, run->db.slot, &stats);
    CN_CHECK(stats.halted == CN_ERR_DISK_FULL && stats.dirty == 2 && stats.written == 0);
}

CN_TEST(u_buf_file_halt)
{
    static struct slot_run run;
    CN_CHECK(slot_open(&run, 21, 1, "halt") == CN_OK);
    CN_CHECK(buf_test_run(&run.test, 1, halt_setup_body, &run));
    CN_CHECK(buf_test_run(&run.test, 1, halt_first_body, &run));
    slot_close(&run);
}

/* Task 0 flushes. Task 1 halts the file once the write of page 1 is claimed, and waits for it as the collector. */
static void halt_race_body(void *arg, uint32_t index, int *failed)
{
    struct slot_run *run = arg;
    struct buf_test *test = &run->test;
    if (index == 0) {
        cn_status flushed = buf_flush_gen(test->pool, run->db.slot, 1);
        CN_CHECK(flushed == CN_OK || flushed == CN_ERR_IO);
        return;
    }
    buf_frame *frame = buf_test_lookup(test->pool, run->db.slot, 1);
    CN_CHECK(frame != nullptr);
    if (frame == nullptr) return;
    _Atomic uint32_t tick = 0;
    for (uint32_t i = 0; i < 8; i++) {
        if ((atomic_load_explicit(&frame->state, memory_order_acquire) & BUF_IO) != 0) {
            buf_file_halt(test->pool, run->db.slot, CN_ERR_IO);
            run->caught++;
            sch_wait_frame(test->sch, &frame->state, BUF_IO, BUF_IO);
            return;
        }
        os_park(&tick, 0, 1);
    }
}

/* A batch claimed before the halt fails without a transfer, so no completion comes for the collector that waits on
 * it. */
CN_TEST(s_buf_flush_halted_wake)
{
    static struct slot_run run;
    uint32_t caught = 0;
    for (uint64_t seed = 1; seed <= 100; seed++) {
        CN_CHECK(slot_open(&run, seed, 2, "halted_wake") == CN_OK);
        CN_CHECK(buf_test_run(&run.test, 1, halt_setup_body, &run));
        CN_CHECK(buf_test_run(&run.test, 2, halt_race_body, &run));
        caught += run.caught;
        slot_close(&run);
    }
    CN_CHECK(caught != 0);
}

struct lease_run {
    struct slot_run *run;
    uint32_t lease;
};

static void lease_put_body(void *arg, uint32_t, int *failed)
{
    struct slot_run *run = arg;
    CN_CHECK(buf_test_put(&run->test, &run->db, 1, 0, (uint8_t)(run->caught + 1)) == CN_OK);
}

/* Fixes page 1 through the lease until the binding ends. After that, no frame of the slot is left behind. */
static void lease_fix_body(void *arg, uint32_t index, int *failed)
{
    struct lease_run *lease = arg;
    struct slot_run *run = lease->run;
    buf_pool *pool = run->test.pool;
    if (index == 1) {
        buf_discard_file(pool, run->db.slot);
        return;
    }
    for (uint32_t i = 0; i < 64; i++) {
        buf_frame *frame = nullptr;
        cn_status status = buf_fix_leased(pool, run->db.slot, lease->lease, (fmt_pref){1, 0}, FMT_PAGE_LEAF_SLOTTED, 1,
                                          BUF_SHARED, &frame);
        if (status == CN_ERR_HANDLE_CLOSED) return;
        CN_CHECK(status == CN_OK && buf_data(frame)[BUF_TEST_FILL_AT] == 1);
        if (frame == nullptr) return;
        buf_unfix(pool, frame, BUF_SHARED);
        CN_CHECK(buf_pages_detach(pool, run->db.slot, 1, 1));
    }
}

static void lease_check_body(void *arg, uint32_t, int *failed)
{
    struct lease_run *lease = arg;
    struct slot_run *run = lease->run;
    buf_pool *pool = run->test.pool;
    buf_frame *frame = nullptr;
    // The slot is now bound to another file. The old lease reads none of its pages and leaves no frame.
    CN_CHECK(buf_file_lease(pool, run->db.slot) != lease->lease);
    CN_CHECK(buf_fix_leased(pool, run->db.slot, lease->lease, (fmt_pref){1, 0}, FMT_PAGE_LEAF_SLOTTED, 1, BUF_SHARED,
                            &frame) == CN_ERR_HANDLE_CLOSED &&
             frame == nullptr);
    CN_CHECK(buf_test_lookup(pool, run->db.slot, 1) == nullptr);
    CN_CHECK(buf_fix_leased(pool, run->db.slot, buf_file_lease(pool, run->db.slot), (fmt_pref){1, 0},
                            FMT_PAGE_LEAF_SLOTTED, 1, BUF_SHARED, &frame) == CN_OK);
    if (frame == nullptr) return;
    CN_CHECK(buf_data(frame)[BUF_TEST_FILL_AT] == 2);
    buf_unfix(pool, frame, BUF_SHARED);
}

/* A reference kept past the discard of its file, fixed while the discard runs, after it, and once the slot is bound
 * again. */
CN_TEST(u_buf_file_lease)
{
    static struct slot_run run;
    static struct lease_run lease;
    for (uint64_t seed = 1; seed <= 50; seed++) {
        CN_CHECK(slot_open(&run, seed, 2, "lease") == CN_OK);
        CN_CHECK(buf_test_run(&run.test, 1, lease_put_body, &run));
        // Started at its wrap, so the discard crosses it.
        atomic_store_explicit(&run.test.pool->slots[run.db.slot].lease, UINT32_MAX, memory_order_relaxed);
        lease = (struct lease_run){.run = &run, .lease = buf_file_lease(run.test.pool, run.db.slot)};
        CN_CHECK(buf_test_run(&run.test, 2, lease_fix_body, &lease));
        uint32_t used = atomic_load_explicit(&run.test.pool->frames_used, memory_order_relaxed);
        for (uint32_t i = 0; i < used; i++) {
            const buf_frame *frame = buf_frame_at(run.test.pool, i);
            CN_CHECK(buf_residency(atomic_load_explicit(&frame->state, memory_order_relaxed)) == BUF_FREE);
        }
        uint8_t slot = run.db.slot;
        buf_test_file_close(&run.db);
        CN_CHECK(buf_test_file_open(&run.test, &run.db, "lease_next", false, BUF_TEST_SEED) && run.db.slot == slot);
        run.caught = 1;
        CN_CHECK(buf_test_run(&run.test, 1, lease_put_body, &run));
        CN_CHECK(buf_test_run(&run.test, 1, lease_check_body, &lease));
        slot_close(&run);
    }
}

struct deinit_run {
    _Atomic uint32_t *done[2];
    uint32_t stored;
};

/* A collector that ran the handlers of a cleaning write and a read-ahead, and stores their done words a moment
 * later. */
static void deinit_collector(void *arg)
{
    struct deinit_run *run = arg;
    _Atomic uint32_t tick = 0;
    for (uint32_t i = 0; i < 2; i++) {
        os_park(&tick, 0, 5);
        run->stored++;
        atomic_store_explicit(run->done[i], 1, memory_order_release);
        os_unpark_all(run->done[i]);
    }
}

CN_TEST(s_buf_deinit_waits)
{
    static struct buf_test test;
    static struct deinit_run run;
    os_sim_reset(31);
    CN_CHECK(buf_test_start(&test, 1, 64ull << 20) == CN_OK);
    run = (struct deinit_run){
        .done = {&test.pool->clean_reqs[BUF_BATCH - 1].io.done, &test.pool->prefetch_reqs[0].io.done}};
    for (uint32_t i = 0; i < 2; i++) atomic_store_explicit(run.done[i], 0, memory_order_relaxed);
    CN_CHECK(os_thread_start(8, deinit_collector, &run, 1u << 16) == CN_OK);
    buf_pool_deinit(test.pool);
    CN_CHECK(run.stored == 2);
    os_thread_join(8);
    test.pool = nullptr;
    buf_test_stop(&test);
}

/* The reserve slabs that a database holds and the frames listed for them, as mem and the pool count them. */
struct attach_count {
    uint32_t commit;
    uint32_t ckpt;
    uint32_t listed;
    uint32_t frames;
};

static struct attach_count attach_count(struct buf_test *test)
{
    struct mem_stats stats;
    mem_stats_read(test->runtime, &stats);
    return (struct attach_count){stats.used_slabs[MEM_ACC_RES_COMMIT], stats.used_slabs[MEM_ACC_RES_CKPT],
                                 atomic_load_explicit(&test->pool->reserve_listed, memory_order_relaxed),
                                 atomic_load_explicit(&test->pool->reserve_frames, memory_order_relaxed)};
}

static bool attach_same(struct attach_count left, struct attach_count right)
{
    return left.commit == right.commit && left.ckpt == right.ckpt && left.listed == right.listed &&
           left.frames == right.frames;
}

/* A second database's attach fails at each of its three slab commits in turn, and when mem has no room for its share:
 * each time the slot stays free, the reserves and their frames go back, and the next attach works. */
CN_TEST(f_buf_attach_fail)
{
    static struct slot_run run;
    static struct slot_run second;
    for (uint32_t nth = 1; nth <= 4; nth++) {
        CN_CHECK(slot_open(&run, 40 + nth, 1, "attach_first") == CN_OK);
        struct attach_count before = attach_count(&run.test);
        mem_account hog = 0;
        if (nth <= 3)
            os_sim_fail_nth(OS_SIM_CALL_COMMIT, os_sim_calls(OS_SIM_CALL_COMMIT) + nth, OS_SIM_FAIL, CN_ERR_OS_COMMIT,
                            false);
        else
            CN_CHECK(mem_account_open(run.test.runtime, 0, UINT32_MAX, &hog) == CN_OK);
        second = (struct slot_run){.test = run.test};
        CN_CHECK(!buf_test_file_open(&run.test, &second.db, "attach_second", false, BUF_TEST_SEED));
        CN_CHECK(attach_same(attach_count(&run.test), before));
        if (hog != 0) mem_account_close(run.test.runtime, hog);
        CN_CHECK(second.db.file != nullptr &&
                 buf_file_attach(run.test.pool, second.db.file, false, BUF_TEST_SEED, &second.db.slot) == CN_OK);
        CN_CHECK(attach_same(attach_count(&run.test), (struct attach_count){before.commit + 1, before.ckpt + 2,
                                                                            before.listed + 32, before.frames + 32}));
        CN_CHECK(buf_test_run(&run.test, 1, slot_discard_body, &second));
        CN_CHECK(attach_same(attach_count(&run.test), before));
        buf_test_file_close(&second.db);
        slot_close(&run);
    }
}

/* Two databases share the pool, and each file's dirty and written counts are its own. */
static void file_stats_body(void *arg, uint32_t, int *failed)
{
    struct slot_run *run = arg;
    struct buf_test *test = &run->test;
    struct buf_test_file other;
    buf_frame *frame = nullptr;
    CN_CHECK(buf_test_file_open(test, &other, "file_stats_other", false, BUF_TEST_SEED));
    for (uint64_t id = 1; id <= 3; id++) {
        CN_CHECK(buf_test_new(test, id == 3 ? &other : &run->db, id, (uint8_t)id, &frame) == CN_OK);
        buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    }
    struct buf_file_stats own, others;
    buf_file_stats(test->pool, run->db.slot, &own);
    buf_file_stats(test->pool, other.slot, &others);
    CN_CHECK(own.dirty == 2 && others.dirty == 1 && own.halted == CN_OK && others.halted == CN_OK);
    buf_clean_step(test->pool, BUF_BATCH);
    buf_clean_step(test->pool, 0);
    buf_file_stats(test->pool, run->db.slot, &own);
    buf_file_stats(test->pool, other.slot, &others);
    CN_CHECK(own.dirty == 0 && own.written == 2 && others.dirty == 0 && others.written == 1);
    // A dirty page dropped with its file leaves no count behind for the next file of the slot.
    CN_CHECK(buf_test_new(test, &other, 4, 4, &frame) == CN_OK);
    buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    uint8_t slot = other.slot;
    buf_discard_file(test->pool, slot);
    buf_test_file_close(&other);
    CN_CHECK(buf_test_file_open(test, &other, "file_stats_next", false, BUF_TEST_SEED) && other.slot == slot);
    buf_file_stats(test->pool, other.slot, &others);
    CN_CHECK(others.dirty == 0 && others.written == 0 && buf_test_stats(test).frames_dirty == 0);
    buf_discard_file(test->pool, other.slot);
    buf_test_file_close(&other);
}

CN_TEST(u_buf_file_stats)
{
    static struct slot_run run;
    CN_CHECK(slot_open(&run, 23, 1, "file_stats") == CN_OK);
    CN_CHECK(buf_test_run(&run.test, 1, file_stats_body, &run));
    slot_close(&run);
}
