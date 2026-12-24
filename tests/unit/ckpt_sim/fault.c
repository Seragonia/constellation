/* Faults of the commit paths, the repair retry and creation, on os_sim. */
#include "ck_test.h"
#include "txn_internal.h"

struct ck_alloc {
    struct ckpt *ckp;
    struct sm_edit *edit;
    uint32_t n;
};

static cn_status alloc_body(void *arg)
{
    const struct ck_alloc *job = arg;
    for (uint32_t page = 0; page < job->n; page++) (void)sm_alloc(job->ckp->sm, job->edit, 0);
    return CN_OK;
}

/* Worker: a reservation of n pages, made as a status insert makes it. Allocates them all when take is set. */
static cn_status ck_reserve(struct ckpt *ckp, uint32_t n, bool take)
{
    // Only one task reserves at a time, and the edit is too large for a task's stack.
    static struct sm_edit edit;
    memset(&edit, 0, sizeof edit);
    struct sch_wait_desc wait = {0};
    if (sch_edit_begin(ckp->deps.sch, &ckp->gate, &wait) != CN_OK) return CN_ERR_INTERNAL;
    cn_status status = sm_reserve_pages(ckp->sm, &edit, n, SM_MAINTENANCE);
    struct ck_alloc job = {ckp, &edit, n};
    if (status == CN_OK && take)
        status = buf_with_reserve(ckp->deps.buf, ckp->deps.db_slot, MEM_ACC_RES_COMMIT, alloc_body, &job);
    sm_unreserve_pages(ckp->sm, &edit);
    sch_edit_end(ckp->deps.sch, &ckp->gate);
    return status;
}

/* Worker: the database file keeps room for one status insert and not for a second (none with ck_no_room). The volume
 * holds two more temp extents but not the database's next growth. */
static bool ck_no_room;

static void exhaust_body(void *arg, uint32_t, int *failed)
{
    struct ck_test *tst = arg;
    struct ckpt *ckp = tst->ckp;
    uint32_t need = 5 * bt_op_pages(&ckp->meta.tree, ckp->sm), probe = ck_no_room ? need : need + 1;
    os_sim_disk_limit(1);
    while (ck_reserve(ckp, probe, false) == CN_OK) CN_CHECK(ck_reserve(ckp, 1, true) == CN_OK);
    CN_CHECK(ck_reserve(ckp, need, false) == (ck_no_room ? CN_ERR_DISK_FULL : CN_OK));
    uint64_t db_bytes = 0, temp_bytes = 0;
    CN_CHECK(os_file_size(tst->file, &db_bytes) == CN_OK && os_file_size(tst->temp_file, &temp_bytes) == CN_OK);
    os_sim_disk_limit(db_bytes + temp_bytes + 2ull * TMP_EXTENT_BYTES);
}

CN_TEST(f_commit_status_disk_full)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 40, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    struct ck_many many[3] = {0};
    for (uint64_t i = 0; i < 3; i++) {
        many[i].txn = ck_txn_put(tst, i, 20);
        CN_CHECK(many[i].txn != nullptr);
    }
    CN_CHECK(buf_test_run(&tst->base, 1, exhaust_body, tst));
    // The first entry takes the room left, the second must grow the file while the volume is full, and the third grows
    // it.
    os_sim_disk_limit(UINT64_MAX);
    os_sim_fail_nth(OS_SIM_CALL_RESIZE, os_sim_calls(OS_SIM_CALL_RESIZE) + 1, OS_SIM_FAIL, CN_ERR_DISK_FULL, false);
    CN_CHECK(ck_commit_many(tst, many, 3, true));
    CN_CHECK(many[0].status == CN_OK && many[1].status == CN_ERR_DISK_FULL && many[2].status == CN_OK);
    CN_CHECK(many[2].info.csn == many[0].info.csn + 1 && ckpt_halted(tst->ckp) == CN_OK);
    // A freeze waits for every open edit, so the checkpoint ends only if no turn left one open.
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK);
    CN_CHECK(ck_recover(tst, 0) == CN_OK);
    CN_CHECK(ck_outcome(tst, many[0].info.token, nullptr) == CN_OUTCOME_COMMITTED);
    CN_CHECK(ck_outcome(tst, many[1].info.token, nullptr) == CN_OUTCOME_NOT_COMMITTED);
    CN_CHECK(ck_outcome(tst, many[2].info.token, nullptr) == CN_OUTCOME_COMMITTED);
    ck_stop(tst);
}

CN_TEST(f_commit_redo_read_retry)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 41, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    // A first commit leaves the status pages resident. Then come two values past one temp extent, so the only reads of
    // the next commit are P4's of its redo list.
    struct txn *txn = ck_txn_put(tst, 9, 20);
    CN_CHECK(txn != nullptr && ck_commit(tst, txn, nullptr) == CN_OK);
    txn = ck_txn_big(tst, 1, 2, 60000);
    uint64_t reads = os_sim_calls(OS_SIM_CALL_READ);
    os_sim_fail_nth(OS_SIM_CALL_READ, reads + 1, OS_SIM_FAIL, CN_ERR_IO, false);
    struct cn_commit_info info;
    CN_CHECK(txn != nullptr && ck_commit(tst, txn, &info) == CN_OK && info.log_bytes > 120000);
    CN_CHECK(os_sim_calls(OS_SIM_CALL_READ) >= reads + 2 && ckpt_halted(tst->ckp) == CN_OK);
    // Twice at the same place: the batch is never completed, and writes halt.
    txn = ck_txn_big(tst, 2, 2, 60000);
    reads = os_sim_calls(OS_SIM_CALL_READ);
    os_sim_fail_nth(OS_SIM_CALL_READ, reads + 1, OS_SIM_FAIL, CN_ERR_IO, false);
    os_sim_fail_nth(OS_SIM_CALL_READ, reads + 2, OS_SIM_FAIL, CN_ERR_IO, false);
    struct cn_commit_info lost;
    CN_CHECK(txn != nullptr && ck_commit(tst, txn, &lost) == CN_COMMIT_UNKNOWN && ckpt_halted(tst->ckp) != CN_OK);
    CN_CHECK(ck_recover(tst, 0) == CN_OK && tst->info.txns == 2);
    CN_CHECK(ck_outcome(tst, info.token, nullptr) == CN_OUTCOME_COMMITTED);
    CN_CHECK(ck_outcome(tst, lost.token, nullptr) == CN_OUTCOME_NOT_COMMITTED);
    ck_stop(tst);
}

static void seq_move_body(void *arg, uint32_t, int *failed)
{
    uint64_t first = 0;
    CN_CHECK(ckpt_seq_take(arg, FMT_SEQ_NODE, 77, 1, nullptr, &first) == CN_OK);
}

CN_TEST(f_ckpt_log_full_disk_full)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 42, "C:\\ck.db") && ck_attach(tst, true) == CN_OK);
    tst->log_bytes = FMT_LOG_BYTES_MIN;
    CN_CHECK(buf_test_run(&tst->base, 1, create_body, tst) && tst->status == CN_OK && ck_recover(tst, 0) == CN_OK);
    // Two transactions as large as a batch holds fill half the run, then the volume is full and a sequence has moved.
    uint32_t len = (uint32_t)((tst->ckp->batch_payload_max - 1000) / 3);
    struct txn *txns[4];
    for (uint64_t i = 0; i < 4; i++) {
        txns[i] = i < 2 ? ck_txn_big(tst, i, 3, len) : ck_txn_put(tst, i, 20);
        CN_CHECK(txns[i] != nullptr);
    }
    for (uint64_t i = 0; i < 2; i++) CN_CHECK(ck_commit(tst, txns[i], nullptr) == CN_OK);
    CN_CHECK(2 * tst->ckp->log.next_block == tst->ckp->log.log_blocks);
    CN_CHECK(buf_test_run(&tst->base, 1, seq_move_body, tst->ckp));
    ck_no_room = true;
    CN_CHECK(buf_test_run(&tst->base, 1, exhaust_body, tst));
    ck_no_room = false;
    // The log cannot fill: each commit fails its status insert before it takes a block of the run.
    CN_CHECK(ck_commit(tst, txns[2], nullptr) == CN_ERR_DISK_FULL && ckpt_halted(tst->ckp) == CN_OK);
    CN_CHECK(2 * tst->ckp->log.next_block == tst->ckp->log.log_blocks);
    // The checkpoint fails in C1's upsert, changes nothing durable and halts nothing.
    uint64_t generation = tst->ckp->root.generation;
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_ERR_DISK_FULL && ckpt_halted(tst->ckp) == CN_OK);
    CN_CHECK(tst->ckp->root.generation == generation && 2 * tst->ckp->log.next_block == tst->ckp->log.log_blocks);
    CN_CHECK(ck_commit(tst, txns[3], nullptr) == CN_ERR_DISK_FULL && ckpt_halted(tst->ckp) == CN_OK);
    os_sim_disk_limit(UINT64_MAX);
    // Space is freed: the full run asks for a checkpoint, which now succeeds, and every commit goes through.
    for (uint64_t key = 4; key < 8; key++) {
        struct txn *txn = ck_txn_big(tst, key, 3, len);
        CN_CHECK(txn != nullptr && ck_commit(tst, txn, nullptr) == CN_OK);
    }
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK);
    ck_stop(tst);
}

static bool ck_ring_settled(struct ckpt *ckp, uint32_t n)
{
    for (uint32_t round = 0; round < 1000; round++) {
        uint32_t seen = atomic_load(&ckp->queue_word);
        os_mutex_lock(&ckp->queue_mutex);
        uint32_t queued = ckp->ring_count;
        os_mutex_unlock(&ckp->queue_mutex);
        if (queued == n) return true;
        os_park(&ckp->queue_word, seen, 100);
    }
    return false;
}

static bool ck_ring_path(const struct ckpt *ckp, uint32_t place)
{
    return ckp->ring[(ckp->ring_head + place) % ckp->ring_cap]->ckpt_path;
}

CN_TEST(f_ckpt_no_log_write)
{
    enum : uint32_t { LOGGED = 6 };
    struct ck_test *tst = &ck_test;
    struct ck_many many[LOGGED + 1] = {0};
    CN_CHECK(ck_start_n(tst, 43, "C:\\ck.db", 4));
    tst->log_bytes = 4ull << 20;
    CN_CHECK(ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    for (uint64_t i = 0; i < 20; i++) {
        struct txn *txn = ck_txn_store(tst, i * 1000, 100, 900);
        CN_CHECK(txn != nullptr && ck_commit(tst, txn, nullptr) == CN_OK);
    }
    for (uint32_t i = 0; i <= LOGGED; i++) {
        many[i].ckp = tst->ckp;
        many[i].txn = ck_txn_put(tst, i, 20);
        CN_CHECK(many[i].txn != nullptr);
    }
    // A durable pin sends the last one down the checkpoint path.
    CN_CHECK(ckpt_pin_add(tst->ckp, 5, many[LOGGED].txn) == CN_OK);
    // C1 of the checkpoint-path entry cleans with leadership free. The test takes leadership then, so the log-path
    // entries queue ahead of the checkpoint-path one and the leader meets all of them in one pass.
    struct sch_owner *owner = nullptr;
    struct sch_task *task = nullptr;
    struct txn_mgr *mgr = ckpt_txn_mgr(tst->ckp);
    const uint32_t ended = atomic_load(&tst->ckp->ended);
    CN_CHECK(sch_owner_open(tst->base.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK);
    CN_CHECK(sch_task_spawn(tst->base.sch, owner, SCH_CLASS_STATEMENT, many_turn, &many[LOGGED], &task) == CN_OK);
    bool gated = false;
    for (uint32_t seen = atomic_load(&mgr->wake_word); !gated && atomic_load(&tst->ckp->ended) == ended;
         seen = atomic_load(&mgr->wake_word)) {
        gated = (atomic_load(&mgr->gate_bits) & TXN_GATE_CKPT) != 0;
        if (!gated) os_park(&mgr->wake_word, seen, 1);
    }
    CN_CHECK(gated);
    os_mutex_lock(&tst->ckp->queue_mutex);
    bool took = ckpt_lead_try(tst->ckp);
    os_mutex_unlock(&tst->ckp->queue_mutex);
    CN_CHECK(took);
    for (uint32_t i = 0; i < LOGGED; i++)
        CN_CHECK(sch_task_spawn(tst->base.sch, owner, SCH_CLASS_STATEMENT, many_turn, &many[i], &task) == CN_OK);
    CN_CHECK(ck_ring_settled(tst->ckp, LOGGED + 1));
    CN_CHECK(!ck_ring_path(tst->ckp, 0) && ck_ring_path(tst->ckp, LOGGED));
    os_mutex_lock(&tst->ckp->queue_mutex);
    tst->ckp->leading = false;
    os_mutex_unlock(&tst->ckp->queue_mutex);
    ckpt_queue_kick(tst->ckp);
    sch_owner_close(tst->base.sch, owner);
    for (uint32_t i = 0; i <= LOGGED; i++) {
        CN_CHECK(many[i].status == CN_OK && (many[i].info.log_bytes == 0) == (i == LOGGED));
        txn_end(many[i].txn);
    }
    // A log block written from C2 to C8 would belong to an epoch that the new root abandons. Every commit survives a
    // crash.
    CN_CHECK(ck_recover(tst, 0) == CN_OK);
    for (uint32_t i = 0; i <= LOGGED; i++)
        CN_CHECK(ck_outcome(tst, many[i].info.token, nullptr) == CN_OUTCOME_COMMITTED);
    ck_stop(tst);
}

static uint8_t ck_slot_copy[FMT_SLOT_SPAN];

static void slots_same_body(void *arg, uint32_t, int *failed)
{
    struct ck_test *tst = arg;
    CN_CHECK(ck_slot(tst, 0, OS_IO_READ) == CN_OK);
    memcpy(ck_slot_copy, tst->base.scratch, FMT_ROOT_BYTES);
    CN_CHECK(ck_slot(tst, 1, OS_IO_READ) == CN_OK && memcmp(ck_slot_copy, tst->base.scratch, FMT_ROOT_BYTES) == 0);
}

/* A database on a volume without verified overwrite whose root write number fail_at fails, counted from the reopen
 * (seen) or from the checkpoint. With fail_at 0 the writes are only counted. */
static uint64_t repair_run(struct ck_test *tst, uint64_t seed, bool seen, uint64_t fail_at)
{
    if (!ck_start(tst, seed, "D:\\ck.db") ||
        os_sim_volume_add('D', &(struct os_sim_volume){.overwrite_unsafe = true}) != CN_OK || !ck_create(tst) ||
        ck_recover(tst, 0) != CN_OK)
        return 0;
    struct txn *txn = ck_txn_put(tst, 1, 20);
    if (txn == nullptr || ck_commit(tst, txn, nullptr) != CN_OK) return 0;
    uint64_t base = os_sim_calls(OS_SIM_CALL_WRITE);
    if (fail_at != 0) os_sim_fail_nth(OS_SIM_CALL_WRITE, base + fail_at, OS_SIM_FAIL, CN_ERR_DISK_FULL, false);
    // Not seen: C7 fails after C6 synced the newer root, so the epoch that the reopen finds is empty.
    if (!seen && ck_checkpoint(tst, CKPT_REASON_LOG) != (fail_at != 0 ? CN_ERR_DISK_FULL : CN_OK)) return 0;
    if (fail_at != 0 && !seen) os_sim_disk_limit(1);
    if (ck_recover(tst, 0) != CN_OK) return 0;
    return os_sim_calls(OS_SIM_CALL_WRITE) - base;
}

CN_TEST(f_recover_repair_pending)
{
    struct ck_test *tst = &ck_test;
    for (uint32_t seen = 0; seen < 2; seen++) {
        // A run without the fault finds the last root write: C7's, or that of R10 step 3.
        uint64_t writes = repair_run(tst, 44, seen, 0);
        uint64_t generation = tst->ckp->root.generation;
        CN_CHECK(writes > 0 && !tst->info.repair_pending);
        ck_stop(tst);
        CN_CHECK(repair_run(tst, 44, seen, writes) > 0);
        CN_CHECK(tst->info.repair_pending && tst->ckp->root.generation == generation);
        if (!seen) {
            // Commits fail in P1 after the retry, and write no log block.
            struct txn *txn = ck_txn_put(tst, 2, 20);
            CN_CHECK(txn != nullptr && ck_commit(tst, txn, nullptr) == CN_ERR_DISK_FULL);
            CN_CHECK(tst->ckp->log.next_block == 0 && atomic_load(&tst->ckp->repair_pending));
            os_sim_disk_limit(UINT64_MAX);
        }
        // With room for the commit, a retry that fails still fails it before any log write.
        os_sim_fail_nth(OS_SIM_CALL_WRITE, os_sim_calls(OS_SIM_CALL_WRITE) + 1, OS_SIM_FAIL, CN_ERR_DISK_FULL, false);
        struct txn *held = ck_txn_put(tst, 4, 20);
        CN_CHECK(held != nullptr && ck_commit(tst, held, nullptr) == CN_ERR_DISK_FULL);
        CN_CHECK(tst->ckp->log.next_block == 0 && atomic_load(&tst->ckp->repair_pending));
        // The next commit repairs the slot first.
        struct txn *txn = ck_txn_put(tst, 3, 20);
        CN_CHECK(txn != nullptr && ck_commit(tst, txn, nullptr) == CN_OK && !atomic_load(&tst->ckp->repair_pending));
        CN_CHECK(buf_test_run(&tst->base, 1, slots_same_body, tst));
        CN_CHECK(ck_recover(tst, 0) == CN_OK && !tst->info.slots_repaired && tst->info.txns == 1);
        ck_stop(tst);
    }
}

struct ck_default {
    struct ckpt *ckp;
    uint64_t graph;
    cn_status status;
};

static void default_body(void *arg, uint32_t, int *)
{
    struct ck_default *ask = arg;
    struct txn *txn = nullptr;
    uint64_t catalog = 0;
    ask->status = txn_begin(ckpt_txn_mgr(ask->ckp), TXN_READ_ONLY, nullptr, 0, &txn);
    if (ask->status == CN_OK) ask->status = store_graph_default(txn, &ask->graph, &catalog);
    if (txn != nullptr) txn_rollback(txn);
}

static void create_any_body(void *arg, uint32_t, int *)
{
    struct ck_test *tst = arg;
    struct ckpt_create_opts opts = {.log_bytes = CK_LOG_BYTES, .wall_ns = 1};
    memcpy(opts.db_id, ck_db_id, sizeof opts.db_id);
    tst->status = ckpt_create(&tst->deps, &opts, &tst->err);
}

static void resume_creation(void *arg, uint32_t, int *failed)
{
    struct ck_test *tst = arg;
    bool restart;
    uint8_t id[16];
    CN_CHECK(ckpt_probe(tst->base.sch, tst->file, id, &restart) == CN_OK);
    if (restart) {
        CN_CHECK(os_file_resize(tst->file, 0) == CN_OK);
        create_body(tst, 0, failed);
        CN_CHECK(tst->status == CN_OK);
    }
}

CN_TEST(f_ckpt_create_crash)
{
    struct ck_test *tst = &ck_test;
    static const uint32_t classes[3] = {OS_SIM_CALL_RESIZE, OS_SIM_CALL_WRITE, OS_SIM_CALL_SYNC};
    uint32_t opened = 0;
    for (uint32_t cls = 0; cls < 3; cls++) {
        for (uint64_t nth = 1;; nth++) {
            CN_CHECK(ck_start(tst, 45 + nth, "C:\\ck.db") && ck_attach(tst, true) == CN_OK);
            uint64_t call = os_sim_calls(classes[cls]) + nth;
            const uint64_t choice = nth;
            os_sim_crash_at(classes[cls], call, nth % 2 == 0 ? OS_SIM_CRASH_RANDOM : OS_SIM_CRASH_KEEP, choice);
            CN_CHECK(buf_test_run(&tst->base, 1, create_any_body, tst));
            // Past the last call of create the crash stays armed, and every test's recovery covers a whole create.
            bool crashed = os_sim_calls(classes[cls]) >= call;
            if (!crashed) {
                CN_CHECK(tst->status == CN_OK);
                ck_stop(tst);
                break;
            }
            CN_CHECK(ck_temp_reopen(tst));
            cn_status status = ck_attach(tst, false);
            if (status == CN_ERR_NOT_FOUND)
                CN_CHECK(ck_create(tst));
            else
                CN_CHECK(status == CN_OK && buf_test_run(&tst->base, 1, resume_creation, tst));
            CN_CHECK(ck_recover(tst, 0) == CN_OK);
            struct ck_default ask = {.ckp = tst->ckp};
            CN_CHECK(buf_test_run(&tst->base, 1, default_body, &ask) && ask.status == CN_OK && ask.graph == 1);
            CN_CHECK(tst->ckp->root.generation == 2 && tst->ckp->root.ckpt_csn == 1);
            opened++;
            ck_stop(tst);
        }
    }
    CN_CHECK(opened > 0);
}

static void wait_for_log(void *arg, uint32_t, int *failed)
{
    struct ck_many *many = arg;
    for (uint32_t i = 0; i < 8; i++) {
        struct sch_wait_desc wait = {0};
        CN_CHECK(ckpt_commit(many[i].ckp, many[i].txn, &wait, &many[i].info) == CN_WAIT);
    }
}

CN_TEST(f_ckpt_log_full_many)
{
    struct ck_test *tst = &ck_test;
    for (uint32_t seed = 1; seed <= 20; seed++) {
        CN_CHECK(ck_start(tst, seed, "C:\\ck.db"));
        tst->log_bytes = FMT_LOG_BYTES_MIN;
        CN_CHECK(ck_create(tst) && ck_recover(tst, 0) == CN_OK);
        struct ck_many many[8] = {0};
        for (uint32_t i = 0; i < 8; i++) {
            many[i].ckp = tst->ckp;
            CN_CHECK(rl_put(tst, i, 1, &many[i].txn) == CN_OK);
            uint64_t room = tst->ckp->batch_payload_max - txn_log_bytes(many[i].txn);
            struct ck_put pad = {.txn = many[i].txn, .n = i, .value_len = (uint32_t)room - 15};
            CN_CHECK(buf_test_run(&tst->base, 1, put_body, &pad) && pad.status == CN_OK);
            CN_CHECK(txn_log_bytes(many[i].txn) == tst->ckp->batch_payload_max);
        }
        // All eight wait for the same restart, which has room for only four.
        struct log *log = &tst->ckp->log;
        uint32_t tag;
        for (uint32_t left = log->log_blocks; left > 0; left -= log->batch_blocks_max)
            CN_CHECK(log_reserve(log, log->batch_blocks_max, &tag) == CN_OK);
        ckpt_test_hold(tst->ckp, true);
        CN_CHECK(buf_test_run(&tst->base, 1, wait_for_log, many));
        ckpt_test_hold(tst->ckp, false);
        CN_CHECK(ck_commit_many(tst, many, 8, false));
        for (uint32_t i = 0; i < 8; i++) CN_CHECK(many[i].status == CN_OK);
        CN_CHECK(ck_recover(tst, 0) == CN_OK && rl_check_rows(tst, 8));
        ck_stop(tst);
    }
}
