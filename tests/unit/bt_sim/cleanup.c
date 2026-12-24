/* The cleanup paths of sm and bt after one fault at each fallible call before them, on os_sim: reservations, claims,
 * pins, slabs, temp extents and allocated pages come back, and the next write works. */
#include "bt_test.h"
#include "os_sim.h"

enum : uint32_t {
    SWEEP_TREE = 96,
    SWEEP_KEYS = 60,
    SWEEP_LOB = 300000,
    SWEEP_SLABS_MAX = 64,
    SWEEP_FRAMES_MAX = 1024,
    SWEEP_LEFT_MAX = 64,
    SWEEP_WAIT = 1u << 22,
    SWEEP_HOLD = 4096
};

enum sweep_case : uint8_t {
    CASE_UNRESERVE,
    CASE_CLAIM,
    CASE_BUILD,
    CASE_LOB_DB,
    CASE_LOB_TEMP,
    CASE_DROP_TEMP,
    CASE_RELEASE,
    CASE_RECLAIM,
    CASE_RETIRE,
    CASE_CLOSE,
    CASES,
};

enum sweep_fault : uint8_t { FAULT_NONE, FAULT_READ, FAULT_WRITE, FAULT_SLAB, FAULT_FRAME };

/* The two tasks of a frame run: the runner asks for the fill, operates, then waits for the frames to come back. */
enum sweep_phase : uint32_t { PHASE_FILL = 1, PHASE_RUN, PHASE_DONE, PHASE_FREE };

struct sweep_counts {
    uint64_t held; /* allocated pages less those of KS_FREED rows and of the trees */
    uint64_t slabs;
    uint64_t extents;
    uint32_t fixed;
};

struct sweep {
    struct bt_test test;
    bt_tree tree;
    lob_loc loc;
    uint64_t owner;
    enum sweep_case kind;
    enum sweep_fault fault;
    uint64_t nth;      /* the faulted call of its class, or for slabs and frames one more than the free ones left */
    uint64_t calls[2]; /* reads and writes from the window's start to the cleanup */
    struct sweep_counts end;
    cn_status status;
    _Atomic uint32_t phase;
    bool refused, halted, open;
    bool stalled; /* the holder gave its frames back before the operation ended */
};

static struct sweep sweep;
static uint8_t kbuf[BT_TEST_KEY_MAX], vbuf[4096];

static bool halted(struct bt_test *test)
{
    struct buf_file_stats stats;
    buf_file_stats(bt_test_pool(test), test->s.file.slot, &stats);
    return stats.halted != CN_OK;
}

static uint32_t pins(struct bt_test *test)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < bt_test_pool(test)->n_workers; i++)
        n += atomic_load_explicit(&bt_test_pool(test)->workers[i].pins, memory_order_relaxed);
    return n;
}

static uint64_t freed_pages(struct bt_test *test)
{
    static bt_cursor cur;
    const uint8_t tag[2] = {0x80, 0x04};
    uint64_t n = 0;
    cn_status status = bt_seek(&cur, bt_test_pool(test), test->s.sm, &test->meta.tree, (cn_slice){tag, 2}, BT_GE);
    for (; status == CN_OK; status = bt_next(&cur)) {
        cn_slice key, val;
        bool lob = false;
        struct fmt_freed_row row;
        if (bt_entry(&cur, &key, &val, &lob) != CN_OK || key.len < 2 || memcmp(key.ptr, tag, 2) != 0) break;
        base_cursor src = {val.ptr, val.ptr + val.len};
        if (fmt_freed_row_decode(&src, &row) && row.kind == FMT_FREED_RUN) n += row.n_pages;
    }
    bt_cursor_close(&cur);
    return n;
}

static struct sweep_counts counts(struct sweep *run)
{
    struct bt_test *test = &run->test;
    struct mem_stats mem;
    struct tmp_stats tmp;
    mem_stats_read(test->s.base.runtime, &mem);
    tmp_space_stats(test->temp, &tmp);
    struct sweep_counts out = {.slabs = mem.used_slabs[MEM_ACC_FIRST_DYNAMIC],
                               .extents = tmp.extents_used,
                               .fixed = mem.used_slabs[MEM_ACC_FIXED]};
    if (test->s.sm != nullptr)
        out.held = test->s.sm->file_pages - test->s.sm->free_pages - freed_pages(test) -
                   atomic_load(&test->meta.tree.n_pages) - atomic_load(&run->tree.n_pages);
    return out;
}

static bool sm_idle(const struct sm *map)
{
    bool idle = map->reserved == 0;
    for (uint32_t i = 0; i < SM_SLOTS_MAX; i++) idle = idle && map->slots[i].kind == 0;
    return idle;
}

static cn_status edit_puts(struct bt_test *test, bt_tree *tree, uint64_t first, uint32_t n, bool del)
{
    struct sm_edit *edit = &test->s.edit;
    CN_TRY(bt_test_begin(test, edit, tree, n));
    cn_status status = CN_OK;
    for (uint64_t id = first; id < first + n && status == CN_OK; id++)
        status = del ? bt_del(bt_test_pool(test), test->s.sm, edit, tree, bt_test_key(kbuf, id, 300, 0), nullptr)
                     : bt_put(bt_test_pool(test), test->s.sm, edit, tree, bt_test_key(kbuf, id, 300, 0),
                              bt_test_val(vbuf, id, 1, 400), BT_PUT_UPSERT, nullptr);
    return bt_test_end(test, edit, status);
}

static cn_status stage_runs(struct sweep *run, uint32_t n)
{
    struct bt_test *test = &run->test;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t first = 0;
        memset(&test->s.edit, 0, sizeof test->s.edit);
        CN_TRY(bt_meta_stage_run(&test->meta, test->s.sm, &test->s.edit, run->owner, 0, 16, SM_ORDINARY, &test->wait,
                                 &first));
    }
    return CN_OK;
}

static cn_status lob_fill(struct lob_writer *writer, uint64_t len)
{
    for (uint64_t pos = 0; pos < len; pos += sizeof vbuf) {
        uint64_t n = len - pos < sizeof vbuf ? len - pos : sizeof vbuf;
        CN_TRY(lob_write(writer, bt_test_val(vbuf, pos, 3, (uint32_t)n)));
    }
    return CN_OK;
}

static cn_status setup(struct sweep *run)
{
    struct bt_test *test = &run->test;
    static struct lob_writer writer;
    run->owner = bt_test_owner(test);
    for (uint64_t id = 0; id < SWEEP_KEYS; id += 4) CN_TRY(edit_puts(test, &run->tree, id, 4, false));
    if (run->kind == CASE_RELEASE) {
        bt_test_publish(test);
        CN_TRY(edit_puts(test, &run->tree, 8, 24, true));
        bt_test_publish(test);
    }
    if (run->kind == CASE_RECLAIM || run->kind == CASE_RETIRE) CN_TRY(stage_runs(run, 3));
    if (run->kind == CASE_RETIRE) {
        struct sm_edit *edit = &test->s.edit;
        CN_TRY(bt_test_begin(test, edit, &test->meta.tree, 1));
        CN_TRY(bt_test_end(test, edit, bt_meta_publish(&test->meta, test->s.sm, edit, run->owner)));
    }
    if (run->kind == CASE_DROP_TEMP) {
        const struct lob_target target = {.ctx = &test->ctx};
        CN_TRY(lob_write_begin(&writer, &target, FMT_TAG_BYTES));
        CN_TRY(lob_fill(&writer, SWEEP_LOB));
        CN_TRY(lob_write_end(&writer, &run->loc));
    }
    return CN_OK;
}

/* Publishes and flushes, then evicts the pages of the database file. Returns true when it wrote and every resident page
 * went. */
static bool evict_db(struct bt_test *test)
{
    buf_pool *pool = bt_test_pool(test);
    uint8_t slot = test->s.file.slot;
    bt_test_publish(test);
    bool all = buf_flush_gen(pool, slot, buf_epoch(pool, slot) - 1) == CN_OK;
    for (uint64_t page = 0; page < test->s.sm->file_pages; page++)
        all = (buf_test_lookup(pool, slot, page) == nullptr || buf_test_evicts(pool, slot, page)) && all;
    return all;
}

/* Inside the window, so that its writes and the reads after its evictions can fail. */
static void settle(struct bt_test *test)
{
    buf_pool *pool = bt_test_pool(test);
    uint8_t temp = tmp_space_slot(test->temp);
    struct tmp_stats tmp;
    (void)evict_db(test);
    for (uint32_t i = 0; i < 16; i++) buf_clean_step(pool, 64);
    tmp_space_stats(test->temp, &tmp);
    for (uint64_t page = 0; page < tmp.file_extents * TMP_EXTENT_PAGES; page++) (void)buf_test_evicts(pool, temp, page);
}

static cn_status reclaim_all(struct sweep *run)
{
    struct bt_test *test = &run->test;
    bool done = false;
    for (uint32_t i = 0; i < 16 && !done; i++)
        CN_TRY(bt_meta_reclaim_step(&test->meta, test->s.sm, &test->s.edit, run->owner, 64, &test->wait, &done));
    return done ? CN_OK : CN_ERR_BUSY;
}

static cn_status retire_all(struct sweep *run)
{
    struct bt_test *test = &run->test;
    bool done = false;
    for (uint32_t i = 0; i < 16 && !done; i++)
        CN_TRY(bt_meta_retire_step(&test->meta, test->s.sm, &test->s.edit, run->owner, 16, &test->wait, &done));
    return done ? CN_OK : CN_ERR_BUSY;
}

static struct bt_builder bld;
static struct lob_writer open_writer;

/* The operation before the cleanup, which the fault may stop. */
static cn_status op(struct sweep *run)
{
    struct bt_test *test = &run->test;
    struct sm_edit *edit = &test->s.edit;
    bool done = false;
    uint64_t first = 0;
    uint32_t n = 0;
    switch (run->kind) {
    case CASE_UNRESERVE:
    case CASE_CLOSE: {
        CN_TRY(bt_test_begin(test, edit, &run->tree, 2));
        cn_status status = bt_put(bt_test_pool(test), test->s.sm, edit, &run->tree, bt_test_key(kbuf, 3, 300, 0),
                                  bt_test_val(vbuf, 3, 2, 400), BT_PUT_UPSERT, nullptr);
        if (status == CN_OK)
            status = bt_put(bt_test_pool(test), test->s.sm, edit, &run->tree, bt_test_key(kbuf, 51, 300, 0),
                            bt_test_val(vbuf, 51, 2, 400), BT_PUT_UPSERT, nullptr);
        return bt_test_end(test, edit, status);
    }
    case CASE_CLAIM:
        CN_TRY(bt_test_begin(test, edit, &run->tree, 1));
        run->open = true;
        return sm_claim_run(test->s.sm, edit, 64, &first);
    case CASE_BUILD:
        CN_TRY(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, run->owner, 0, FMT_PAGE_LEAF_SLOTTED, 0, 0,
                              SWEEP_TREE + 1, false));
        for (uint64_t id = 0; id < 1500; id++)
            CN_TRY(bt_build_add(&bld, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 0, 200), false));
        return CN_OK;
    case CASE_LOB_DB:
    case CASE_LOB_TEMP: {
        const struct lob_target database = {&test->ctx, &test->meta, test->s.sm, run->owner, test->s.file.slot};
        const struct lob_target temp = {.ctx = &test->ctx};
        CN_TRY(lob_write_begin(&open_writer, run->kind == CASE_LOB_DB ? &database : &temp, FMT_TAG_BYTES));
        return lob_fill(&open_writer, SWEEP_LOB);
    }
    case CASE_DROP_TEMP:
        for (uint64_t off = 0; off < SWEEP_LOB; off += n)
            CN_TRY(lob_read(bt_test_pool(test), test->s.sm, &run->loc, off, vbuf, sizeof vbuf, &n));
        return CN_OK;
    case CASE_RELEASE:
        return bt_meta_release_from(&test->meta, test->s.sm, edit, buf_epoch(bt_test_pool(test), test->s.file.slot) - 2,
                                    nullptr, 0, 64, &(struct bt_release_pos){0}, &test->wait);
    case CASE_RECLAIM: return bt_meta_reclaim_step(&test->meta, test->s.sm, edit, run->owner, 64, &test->wait, &done);
    case CASE_RETIRE: return bt_meta_retire_step(&test->meta, test->s.sm, edit, run->owner, 16, &test->wait, &done);
    case CASES: break;
    }
    return CN_ERR_ARGUMENT;
}

/* The cleanup under test, then what finishes the work when the file still writes. */
static void cleanup(struct sweep *run, cn_status status)
{
    struct bt_test *test = &run->test;
    bool writes = !halted(test);
    switch (run->kind) {
    case CASE_CLAIM:
        if (run->open) {
            sm_claim_drop(test->s.sm, &test->s.edit);
            (void)bt_test_end(test, &test->s.edit, status);
        }
        break;
    case CASE_BUILD:
        bt_build_abort(&bld);
        if (writes) (void)reclaim_all(run);
        break;
    case CASE_LOB_DB:
    case CASE_LOB_TEMP:
        lob_write_abort(&open_writer);
        if (writes && run->kind == CASE_LOB_DB) (void)reclaim_all(run);
        break;
    case CASE_DROP_TEMP: lob_drop_temp(&test->ctx, &run->loc); break;
    case CASE_RELEASE:
        if (writes) {
            for (uint32_t i = 0; i < 2; i++) bt_test_publish(test);
            (void)bt_test_release(test);
        }
        break;
    case CASE_RECLAIM:
        if (writes) (void)reclaim_all(run);
        break;
    case CASE_RETIRE:
        if (writes) (void)retire_all(run);
        break;
    case CASE_CLOSE:
        sm_close(test->s.sm);
        test->s.sm = nullptr;
        break;
    case CASE_UNRESERVE:
    case CASES: break;
    }
}

/* Steps and a successful edit change pages on purpose, and their end state is that of the fault-free run. */
static bool completed(const struct sweep *run)
{
    return run->kind >= CASE_RELEASE || (run->kind == CASE_UNRESERVE && run->status == CN_OK);
}

static bool phase_wait(struct sweep *run, enum sweep_phase phase, uint32_t spins)
{
    for (uint32_t i = 0; i < spins; i++) {
        if (atomic_load_explicit(&run->phase, memory_order_acquire) >= phase) return true;
        (void)os_now_monotonic_ns(); // a switch point, so that the other task runs
    }
    return false;
}

/* The second task of a frame run: every frame that the cache can have, except nth - 1, is taken out of use while the
 * runner operates. A refusal under latches makes bt and sm clean and restart until a frame comes, so after SWEEP_HOLD
 * switch points the frames come back anyway. */
static void frames_hold(struct sweep *run, int *failed)
{
    static buf_frame *frames[SWEEP_FRAMES_MAX];
    buf_pool *pool = bt_test_pool(&run->test);
    mem_runtime *runtime = run->test.s.base.runtime;
    CN_CHECK(phase_wait(run, PHASE_FILL, SWEEP_WAIT));
    // A grant of every free slab keeps the cache from growing past what it holds.
    mem_account ballast = 0;
    if (mem_account_open(runtime, 1, UINT32_MAX, &ballast) != CN_OK) ballast = 0;
    uint32_t n = 0;
    while (n < SWEEP_FRAMES_MAX && buf_frame_take(pool, false, BUF_LIST_CACHE, &frames[n]) == CN_OK) n++;
    bool full = n < SWEEP_FRAMES_MAX;
    for (uint64_t i = 1; i < run->nth && n > 0; i++) buf_frame_free(pool, frames[--n]);
    atomic_store_explicit(&run->phase, PHASE_RUN, memory_order_release);
    run->stalled = !phase_wait(run, PHASE_DONE, SWEEP_HOLD);
    while (n > 0) buf_frame_free(pool, frames[--n]);
    if (ballast != 0) mem_account_close(runtime, ballast);
    atomic_store_explicit(&run->phase, PHASE_FREE, memory_order_release);
    CN_CHECK(full);
}

static void sweep_body(void *arg, uint32_t index, int *failed)
{
    struct sweep *run = arg;
    if (index == 1) {
        frames_hold(run, failed);
        return;
    }
    struct bt_test *test = &run->test;
    static mem_slab held[SWEEP_SLABS_MAX];
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_tree_init(&run->tree, &empty, SWEEP_TREE, 0);
    run->open = false;
    struct sweep_counts start = counts(run);
    CN_CHECK(setup(run) == CN_OK);
    start.held = counts(run).held;
    CN_CHECK(sm_idle(test->s.sm));
    uint64_t reads = os_sim_calls(OS_SIM_CALL_READ), writes = os_sim_calls(OS_SIM_CALL_WRITE);
    if (run->fault == FAULT_READ) os_sim_fail_nth(OS_SIM_CALL_READ, reads + run->nth, OS_SIM_FAIL, CN_ERR_IO, false);
    if (run->fault == FAULT_WRITE) os_sim_fail_nth(OS_SIM_CALL_WRITE, writes + run->nth, OS_SIM_FAIL, CN_ERR_IO, false);
    uint32_t n_held = 0;
    while (run->fault == FAULT_SLAB && n_held < SWEEP_SLABS_MAX &&
           mem_slab_get(test->s.base.runtime, test->account, &held[n_held]) == CN_OK)
        n_held++;
    for (uint64_t i = 1; i < run->nth && n_held > 0; i++)
        mem_slab_put(test->s.base.runtime, test->account, held[--n_held]);
    settle(test);
    if (run->fault == FAULT_FRAME) {
        atomic_store_explicit(&run->phase, PHASE_FILL, memory_order_release);
        CN_CHECK(phase_wait(run, PHASE_RUN, SWEEP_WAIT));
    }
    run->status = op(run);
    if (run->fault == FAULT_FRAME) {
        // The holder may have given the frames back already and moved on to PHASE_FREE.
        uint32_t running = PHASE_RUN;
        (void)atomic_compare_exchange_strong(&run->phase, &running, PHASE_DONE);
        CN_CHECK(phase_wait(run, PHASE_FREE, SWEEP_WAIT));
    }
    run->calls[0] = os_sim_calls(OS_SIM_CALL_READ) - reads;
    run->calls[1] = os_sim_calls(OS_SIM_CALL_WRITE) - writes;
    run->refused =
        run->fault == FAULT_FRAME ? run->status == CN_ERR_NO_FRAME || run->stalled : run->status == CN_ERR_NO_GRANT;
    while (n_held > 0) mem_slab_put(test->s.base.runtime, test->account, held[--n_held]);
    cleanup(run, run->status);
    run->end = counts(run);
    run->halted = run->kind != CASE_CLOSE && halted(test);
    CN_CHECK(pins(test) == 0);
    CN_CHECK(run->end.slabs == start.slabs && run->end.extents == start.extents);
    if (run->kind == CASE_CLOSE) {
        CN_CHECK(run->end.fixed + 1 == start.fixed);
        return;
    }
    CN_CHECK(sm_idle(test->s.sm));
    if (run->halted) return;
    if (!completed(run)) CN_CHECK(run->end.held == start.held);
    CN_CHECK(evict_db(test));
    CN_CHECK(edit_puts(test, &run->tree, 1000, 1, false) == CN_OK);
}

static bool sweep_run(enum sweep_case kind, enum sweep_fault fault, uint64_t nth)
{
    struct bt_test *test = &sweep.test;
    sweep.kind = kind;
    sweep.fault = fault;
    sweep.nth = nth;
    sweep.stalled = false;
    atomic_store(&sweep.phase, 0);
    uint32_t tasks = fault == FAULT_FRAME ? 2 : 1;
    os_sim_reset(1);
    bool ok = bt_test_start(test, tasks, 0) == CN_OK && buf_test_run(&test->s.base, tasks, sweep_body, &sweep);
    bt_test_stop(test);
    if (!ok) printf("  case %d fault %d call %llu: %d\n", kind, fault, (unsigned long long)nth, sweep.status);
    return ok;
}

/* Each fallible call of the window in turn, then fewer and fewer free slabs, then frames, until the operation takes all
 * it needs. */
static void sweep_calls(enum sweep_case kind, int *failed)
{
    CN_CHECK(sweep_run(kind, FAULT_NONE, 0));
    const uint64_t held = sweep.end.held, calls[2] = {sweep.calls[0], sweep.calls[1]};
    for (uint32_t cls = 0; cls < 2; cls++)
        for (uint64_t nth = 1; nth <= calls[cls]; nth++) {
            CN_CHECK(sweep_run(kind, cls == 0 ? FAULT_READ : FAULT_WRITE, nth));
            if (completed(&sweep) && kind != CASE_CLOSE && !sweep.halted) CN_CHECK(sweep.end.held == held);
        }
    for (enum sweep_fault fault = FAULT_SLAB; fault <= FAULT_FRAME; fault++) {
        bool refused = true;
        for (uint64_t nth = 1; refused && nth <= SWEEP_LEFT_MAX; nth++) {
            CN_CHECK(sweep_run(kind, fault, nth));
            CN_CHECK(nth > 1 || fault == FAULT_SLAB || sweep.refused);
            refused = sweep.refused;
        }
        CN_CHECK(!refused);
    }
}

CN_TEST(f_tree_cleanup_sweep)
{
    for (enum sweep_case kind = 0; kind < CASES; kind++) sweep_calls(kind, failed);
}
