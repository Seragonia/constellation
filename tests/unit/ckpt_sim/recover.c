/* Creation, recovery R1 to R11, the accept-loss open, sequences and the halt, on os_sim. */
#include "ck_test.h"

CN_TEST(u_recover_create_reopen)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 1, "C:\\ck.db") && ck_create(tst));
    CN_CHECK(ck_recover(tst, 0) == CN_OK);
    CN_CHECK(tst->info.batches == 0 && tst->info.txns == 0 && tst->info.unreadable_blocks == 0 &&
             !tst->info.log_ignored);
    CN_CHECK(tst->info.dropped_from_block == LOG_SCAN_ACCEPT_NONE && ckpt_halted(tst->ckp) == CN_OK);
    CN_CHECK(ckpt_txn_mgr(tst->ckp) != nullptr && ckpt_corruption_page(tst->ckp) == 0);
    uint64_t writes = ck_writes(), sync_before = os_sim_calls(OS_SIM_CALL_SYNC);
    // Nothing to repair: only R4's one sync, and no root written.
    CN_CHECK(ck_recover(tst, 0) == CN_OK && ck_writes() - writes == 1 &&
             os_sim_calls(OS_SIM_CALL_SYNC) - sync_before == 1);
    CN_CHECK(ck_recover(tst, CKPT_OPEN_READ_ONLY) == CN_OK);
    ck_stop(tst);
}

CN_TEST(u_recover_version_refuse)
{
    struct ck_test *tst = &ck_test;
    for (uint8_t slot = 0; slot < 2; slot++) {
        CN_CHECK(ck_start(tst, 2, "C:\\ck.db") && ck_create(tst));
        ck_slot_edit(tst, slot, 1);
        uint64_t writes = ck_writes();
        CN_CHECK(ck_recover(tst, 0) == CN_ERR_FORMAT_VERSION && tst->err.code == CN_ERR_FORMAT_VERSION);
        CN_CHECK(ck_recover(tst, CKPT_OPEN_READ_ONLY) == CN_ERR_FORMAT_VERSION);
        CN_CHECK(ck_writes() == writes && tst->ckp == nullptr);
        ck_stop(tst);
    }
    // An unknown feature_ro_compat bit: a read-write open is refused before any write, and a read-only one is allowed.
    CN_CHECK(ck_start(tst, 2, "C:\\ck.db") && ck_create(tst));
    ck_slot_edit(tst, 0, 2);
    uint64_t writes = ck_writes();
    CN_CHECK(ck_recover(tst, 0) == CN_ERR_FORMAT_FEATURE && ck_writes() == writes);
    CN_CHECK(ck_recover(tst, CKPT_OPEN_READ_ONLY) == CN_OK && ck_writes() == writes);
    ck_stop(tst);
}

/* Worker: the slots of a new database, written whole at the device's slot size. */
static void sector_file_body(void *arg, uint32_t, int *failed)
{
    struct ck_test *tst = arg;
    uint32_t slot_bytes = 0;
    struct fmt_root root = {.prologue = {.magic = FMT_ROOT_MAGIC, .page_size = FMT_PAGE_SIZE},
                            .generation = 1,
                            .epoch = 1,
                            .file_pages = FMT_LOG_RUN_OFFSET / FMT_PAGE_SIZE + CK_LOG_BYTES / FMT_PAGE_SIZE,
                            .log_epoch = 1,
                            .log_start_page = FMT_LOG_RUN_OFFSET / FMT_PAGE_SIZE,
                            .log_blocks = CK_LOG_BYTES / FMT_PAGE_SIZE,
                            .sm_height = 1,
                            .txn_id_bound = 1,
                            .writer_version = "constellation 0.1"};
    memcpy(root.prologue.db_id, ck_db_id, sizeof ck_db_id);
    CN_CHECK(ckpt_slot_bytes(tst->file, &slot_bytes) == CN_OK && slot_bytes == 8192);
    CN_CHECK(os_file_resize(tst->file, root.file_pages * FMT_PAGE_SIZE) == CN_OK);
    for (uint8_t slot = 0; slot < 2; slot++)
        CN_CHECK(ckpt_root_write(tst->base.sch, tst->file, slot, &root, tst->base.scratch, slot_bytes) == CN_OK);
}

CN_TEST(u_recover_sector_8k)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 3, "D:\\ck.db"));
    CN_CHECK(os_sim_volume_add('D', &(struct os_sim_volume){.logical_sector = 512, .physical_sector = 8192}) == CN_OK);
    CN_CHECK(ck_attach(tst, true) == CN_OK && buf_test_run(&tst->base, 1, create_body, tst));
    CN_CHECK(tst->status == CN_ERR_SECTOR_SIZE);
    // A file of 4,096-byte pages on that device: both slots are read as 8,192 bytes, then the open is refused.
    CN_CHECK(buf_test_run(&tst->base, 1, sector_file_body, tst));
    uint64_t writes = ck_writes();
    CN_CHECK(ck_recover(tst, 0) == CN_ERR_SECTOR_SIZE && ck_writes() == writes);
    CN_CHECK(ck_recover(tst, CKPT_OPEN_READ_ONLY) == CN_ERR_SECTOR_SIZE && ck_writes() == writes);
    ck_stop(tst);
    CN_CHECK(ck_start(tst, 3, "E:\\ck.db"));
    CN_CHECK(os_sim_volume_add('E', &(struct os_sim_volume){.logical_sector = 512, .physical_sector = 131072}) ==
             CN_OK);
    CN_CHECK(ck_attach(tst, true) == CN_OK && buf_test_run(&tst->base, 1, create_body, tst));
    CN_CHECK(tst->status == CN_ERR_UNSUPPORTED_DEVICE);
    ck_stop(tst);
}

CN_TEST(f_recover_unreadable_slot)
{
    struct ck_test *tst = &ck_test;
    for (uint8_t slot = 0; slot < 2; slot++) {
        CN_CHECK(ck_start(tst, 4, "C:\\ck.db") && ck_create(tst));
        ck_detach(tst);
        CN_CHECK(ck_attach(tst, false) == CN_OK);
        // The read of the slot and its retry fail: the other slot is used, and a read-write open rewrites this one.
        uint64_t reads = os_sim_calls(OS_SIM_CALL_READ);
        uint64_t first = reads + 1 + slot;
        os_sim_fail_nth(OS_SIM_CALL_READ, first, OS_SIM_FAIL, CN_ERR_IO, false);
        os_sim_fail_nth(OS_SIM_CALL_READ, first + 1, OS_SIM_FAIL, CN_ERR_IO, false);
        tst->flags = 0;
        uint64_t writes = os_sim_calls(OS_SIM_CALL_WRITE);
        CN_CHECK(buf_test_run(&tst->base, 1, recover_body, tst) && tst->status == CN_OK);
        CN_CHECK(tst->info.slot_used == 1 - slot && tst->info.slots_repaired &&
                 os_sim_calls(OS_SIM_CALL_WRITE) > writes);
        // R3 rewrites the slot before the log scan, so an open that the scan then refuses has already written it.
        ck_detach(tst);
        CN_CHECK(ck_attach(tst, false) == CN_OK);
        reads = os_sim_calls(OS_SIM_CALL_READ);
        os_sim_fail_nth(OS_SIM_CALL_READ, reads + 1 + slot, OS_SIM_FAIL, CN_ERR_IO, false);
        os_sim_fail_nth(OS_SIM_CALL_READ, reads + 2 + slot, OS_SIM_FAIL, CN_ERR_IO, false);
        for (uint64_t i = 0; i < 4; i++)
            os_sim_fail_nth(OS_SIM_CALL_READ, reads + 4 + i, OS_SIM_FAIL, CN_ERR_IO, false);
        writes = os_sim_calls(OS_SIM_CALL_WRITE);
        CN_CHECK(buf_test_run(&tst->base, 1, recover_body, tst) && tst->status == CN_ERR_IO && tst->err.position == 0);
        CN_CHECK(os_sim_calls(OS_SIM_CALL_WRITE) == writes + 1);
        ck_stop(tst);
        // Both unreadable: CN_ERR_IO, nothing written.
        CN_CHECK(ck_start(tst, 5, "C:\\ck.db") && ck_create(tst));
        ck_detach(tst);
        CN_CHECK(ck_attach(tst, false) == CN_OK);
        reads = os_sim_calls(OS_SIM_CALL_READ);
        os_sim_fail_nth(OS_SIM_CALL_READ, reads + 1, OS_SIM_FAIL, CN_ERR_IO, true);
        writes = ck_writes();
        CN_CHECK(buf_test_run(&tst->base, 1, recover_body, tst) && tst->status == CN_ERR_IO && ck_writes() == writes);
        ck_stop(tst);
    }
}

CN_TEST(f_recover_readonly_unchanged)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 6, "C:\\ck.db") && ck_create(tst));
    ck_slot_edit(tst, 0, 0);
    uint64_t writes = ck_writes();
    CN_CHECK(ck_recover(tst, CKPT_OPEN_READ_ONLY) == CN_OK && tst->info.slot_used == 1 && !tst->info.slots_repaired);
    CN_CHECK(ck_writes() == writes);
    CN_CHECK(ck_recover(tst, 0) == CN_OK && tst->info.slots_repaired && ck_writes() > writes);
    ck_stop(tst);
}

/* Arms the block-0 reads of the next scan to fail twice each: the slab, then the block alone. */
static void fail_block0(uint64_t reads)
{
    for (uint64_t i = 0; i < 4; i++) os_sim_fail_nth(OS_SIM_CALL_READ, reads + 3 + i, OS_SIM_FAIL, CN_ERR_IO, false);
}

CN_TEST(f_recover_accept_log_loss)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 7, "C:\\ck.db") && ck_create(tst));
    ck_detach(tst);
    CN_CHECK(ck_attach(tst, false) == CN_OK);
    // Block 0 is the candidate batch of an empty log: the open is refused and names it.
    fail_block0(os_sim_calls(OS_SIM_CALL_READ));
    tst->flags = 0;
    uint64_t writes = ck_writes();
    CN_CHECK(buf_test_run(&tst->base, 1, recover_body, tst) && tst->status == CN_ERR_IO && tst->err.position == 0);
    CN_CHECK(ck_writes() - writes <= 1);
    // The flag that names another block opens as it would without the flag.
    ck_detach(tst);
    CN_CHECK(ck_attach(tst, false) == CN_OK);
    fail_block0(os_sim_calls(OS_SIM_CALL_READ));
    tst->flags = CKPT_OPEN_ACCEPT_LOG_LOSS;
    tst->deps.accept_log_loss_block = 1;
    CN_CHECK(buf_test_run(&tst->base, 1, recover_body, tst) && tst->status == CN_ERR_IO);
    // With block 0 named, the open succeeds and zeroes the block, and the next plain open reads it.
    ck_detach(tst);
    CN_CHECK(ck_attach(tst, false) == CN_OK);
    fail_block0(os_sim_calls(OS_SIM_CALL_READ));
    tst->deps.accept_log_loss_block = 0;
    uint64_t block_writes = os_sim_calls(OS_SIM_CALL_WRITE);
    CN_CHECK(buf_test_run(&tst->base, 1, recover_body, tst) && tst->status == CN_OK);
    // Both slots already hold r, so the one write is the zero block.
    CN_CHECK(os_sim_calls(OS_SIM_CALL_WRITE) - block_writes == 1);
    CN_CHECK(tst->info.unreadable_blocks == 1 && tst->info.dropped_from_block == 0 && !tst->info.lost_acknowledged);
    CN_CHECK(ck_recover(tst, 0) == CN_OK && tst->info.unreadable_blocks == 0);
    // A read-only open never takes the flag.
    ck_detach(tst);
    CN_CHECK(ck_attach(tst, false) == CN_OK);
    fail_block0(os_sim_calls(OS_SIM_CALL_READ));
    tst->deps.accept_log_loss_block = 0;
    tst->flags = CKPT_OPEN_READ_ONLY | CKPT_OPEN_ACCEPT_LOG_LOSS;
    CN_CHECK(buf_test_run(&tst->base, 1, recover_body, tst) && tst->status == CN_ERR_IO);
    ck_stop(tst);
}

static void write_log_body(void *arg, uint32_t, int *failed)
{
    struct ck_test *tst = arg;
    CN_CHECK(log_test_write_batch(&tst->ckp->log, 0, 2, tst->ckp->root.ckpt_csn + 1, 100) == CN_OK);
}

static uint64_t ck_base_csn;

/* Transaction 1 of the workload logged next = its csn, two past that of the created file, for (FMT_SEQ_TXN, 1). */
static void seq_txn_body(void *arg, uint32_t, int *failed)
{
    uint64_t next = 0;
    CN_CHECK(ckpt_seq_peek(arg, FMT_SEQ_TXN, 1, &next) == CN_OK && next == ck_base_csn + 2);
}

/* Transaction 0 (id 1000) replays as T' = bound = 1002 with statement 0, and its ADD key holds that suffix. */
static void replayed_body(void *arg, uint32_t, int *failed)
{
    struct ckpt *ckp = arg;
    uint8_t key[FMT_KEY_MAX + FMT_VERSION_SUFFIX_BYTES];
    cn_slice logical = log_test_key(key, 0, 10);
    base_wcursor wcur = {key + logical.len, key + sizeof key};
    CN_CHECK(base_wr_u64be(&wcur, ~1002ull) && base_wr_u32be(&wcur, ~0u));
    static bt_cursor cur;
    cn_slice got_key, got_val;
    bool lob = false;
    CN_CHECK(bt_seek(&cur, ckp->deps.buf, ckp->sm, &ckp->delta, (cn_slice){key, logical.len + 12}, BT_GE) == CN_OK);
    CN_CHECK(bt_entry(&cur, &got_key, &got_val, &lob) == CN_OK && got_key.len == logical.len + 12 &&
             memcmp(got_key.ptr, key, got_key.len) == 0);
    CN_CHECK(got_val.len == 9 && got_val.ptr[0] == 2);
    bt_cursor_close(&cur);
}

CN_TEST(u_recover_image_only)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 8, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    const struct fmt_root created = tst->ckp->root;
    ck_base_csn = created.ckpt_csn;
    CN_CHECK(buf_test_run(&tst->base, 1, write_log_body, tst));
    CN_CHECK(ck_recover(tst, CKPT_OPEN_IMAGE_ONLY) == CN_ERR_ARGUMENT);
    uint64_t writes = ck_writes();
    CN_CHECK(ck_recover(tst, CKPT_OPEN_READ_ONLY) == CN_ERR_RECOVERY_REQUIRED);
    CN_CHECK(strcmp(tst->err.message,
                    "the log holds commits to replay: open read-write, or read-only with CN_OPEN_IMAGE_ONLY") == 0);
    CN_CHECK(ck_recover(tst, CKPT_OPEN_READ_ONLY | CKPT_OPEN_IMAGE_ONLY) == CN_OK && tst->info.log_ignored);
    CN_CHECK(ck_writes() == writes);
    // The read-write open replays both transactions and moves the log epoch. The next open finds no batch.
    CN_CHECK(ck_recover(tst, 0) == CN_OK && tst->info.batches == 1 && tst->info.txns == 2);
    CN_CHECK(buf_test_run(&tst->base, 1, seq_txn_body, tst->ckp) &&
             buf_test_run(&tst->base, 1, replayed_body, tst->ckp));
    CN_CHECK(tst->ckp->root.generation == created.generation + 1 && tst->ckp->root.log_epoch == created.log_epoch + 1 &&
             tst->ckp->root.ckpt_csn == ck_base_csn + 2);
    CN_CHECK(ck_recover(tst, 0) == CN_OK && tst->info.batches == 0 && tst->ckp->root.txn_id_bound >= 1002);
    CN_CHECK(buf_test_run(&tst->base, 1, seq_txn_body, tst->ckp));
    ck_stop(tst);
}

static void seq_limit_body(void *arg, uint32_t, int *failed)
{
    struct ckpt *ckp = arg;
    uint64_t first = 0;
    CN_CHECK(ckpt_seq_take(ckp, FMT_SEQ_NODE, 7, 1, nullptr, &first) == CN_OK && first == 1);
    CN_CHECK(ckpt_seq_take(ckp, FMT_SEQ_NODE, 7, 4, nullptr, &first) == CN_OK && first == 2);
    CN_CHECK(ckpt_seq_raise(ckp, FMT_SEQ_NODE, 8, CKPT_ID_SPACE - 5) == CN_OK);
    CN_CHECK(ckpt_seq_take(ckp, FMT_SEQ_NODE, 8, 1, nullptr, &first) == CN_OK && first == CKPT_ID_SPACE - 5);
    CN_CHECK(ckpt_seq_take(ckp, FMT_SEQ_NODE, 8, 4, nullptr, &first) == CN_OK && first == CKPT_ID_SPACE - 4);
    CN_CHECK(ckpt_seq_take(ckp, FMT_SEQ_NODE, 8, 1, nullptr, &first) == CN_ERR_ID_SPACE);
    CN_CHECK(ckpt_seq_peek(ckp, FMT_SEQ_NODE, 8, &first) == CN_OK && first == CKPT_ID_SPACE);
    CN_CHECK(ckpt_seq_take(ckp, FMT_SEQ_NODE, 7, 1, nullptr, &first) == CN_OK && first == 6);
    // A raise below next moves nothing.
    CN_CHECK(ckpt_seq_raise(ckp, FMT_SEQ_NODE, 7, 2) == CN_OK);
    CN_CHECK(ckpt_seq_take(ckp, FMT_SEQ_NODE, 7, 1, nullptr, &first) == CN_OK && first == 7);
}

CN_TEST(u_ckpt_seq_near_limit)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 9, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    CN_CHECK(buf_test_run(&tst->base, 1, seq_limit_body, tst->ckp));
    ck_stop(tst);
}

CN_TEST(u_ckpt_halt_first_wins)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 10, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    ckpt_halt(tst->ckp, CN_OK);
    CN_CHECK(ckpt_halted(tst->ckp) == CN_OK);
    ckpt_halt(tst->ckp, CN_ERR_IO);
    ckpt_halt(tst->ckp, CN_ERR_DISK_FULL);
    CN_CHECK(ckpt_halted(tst->ckp) == CN_ERR_IO);
    struct buf_file_stats stats;
    buf_file_stats(tst->base.pool, tst->slot, &stats);
    CN_CHECK(stats.halted == CN_ERR_IO);
    ck_stop(tst);
}

CN_TEST(f_recover_crash_in_recover)
{
    struct ck_test *tst = &ck_test;
    const uint32_t classes[] = {OS_SIM_CALL_WRITE, OS_SIM_CALL_RESIZE, OS_SIM_CALL_SYNC};
    for (uint32_t i = 0; i < 3; i++) {
        for (uint64_t nth = 1;; nth++) {
            bool verified;
            CN_CHECK(ck_start(tst, 51, "C:\\ck.db") && ck_create(tst));
            CN_CHECK(os_file_create_durable(tst->file, tst->path, &verified) == CN_OK && ck_recover(tst, 0) == CN_OK);
            for (uint32_t row = 0; row < 50; row++) CN_CHECK(rl_load(tst, row, 1) == CN_OK);
            os_sim_crash(OS_SIM_CRASH_LOSE, 0);
            CN_CHECK(ck_temp_reopen(tst));
            uint64_t cut = os_sim_calls(classes[i]) + nth;
            os_sim_crash_at(classes[i], cut, OS_SIM_CRASH_LOSE, 0);
            cn_status status = ck_recover(tst, 0);
            bool crashed = os_sim_calls(classes[i]) >= cut;
            os_sim_fail_clear();
            if (crashed) {
                CN_CHECK(ck_temp_reopen(tst) && ck_recover(tst, 0) == CN_OK);
            } else {
                CN_CHECK(status == CN_OK && tst->info.batches == 50);
            }
            CN_CHECK(rl_check_rows(tst, 50));
            ck_stop(tst);
            if (!crashed) break;
        }
    }
}

enum : uint32_t { SEQ_GRAPHS = 100 };
enum : uint64_t { SEQ_SMALL_ARENA = 1ull << 20 };

struct seq_many {
    struct txn *txn;
    cn_status status;
};

/* Worker: one statement that takes a node id of each graph 1 to SEQ_GRAPHS, so the commit logs that many SEQ records.
 */
static void seq_many_body(void *arg, uint32_t, int *failed)
{
    struct seq_many *job = arg;
    uint32_t stmt = 0;
    job->status = txn_stmt_begin(job->txn, true, &stmt);
    for (uint64_t graph = 1; graph <= SEQ_GRAPHS && job->status == CN_OK; graph++) {
        struct sch_wait_desc wait = {0};
        uint64_t first = 0;
        job->status = txn_seq_take(job->txn, FMT_SEQ_NODE, graph, 1, &wait, &first);
        CN_CHECK(job->status != CN_OK || first == 1);
    }
    job->status = txn_stmt_end(job->txn, job->status);
}

/* Worker: every graph's next node id is 2, the take logged before the crash. */
static void seq_many_check_body(void *arg, uint32_t, int *failed)
{
    struct ckpt *ckp = arg;
    for (uint64_t graph = 1; graph <= SEQ_GRAPHS; graph++) {
        uint64_t next = 0;
        CN_CHECK(ckpt_seq_peek(ckp, FMT_SEQ_NODE, graph, &next) == CN_OK && next == 2);
    }
}

/* ck_recover with the sequence table sized for an arena of arena_bytes. */
static cn_status recover_arena(struct ck_test *tst, uint64_t arena_bytes)
{
    ck_detach(tst);
    CN_TRY(ck_attach(tst, false));
    tst->deps.arena_bytes = arena_bytes;
    tst->flags = 0;
    if (!buf_test_run(&tst->base, 1, recover_body, tst)) return CN_ERR_INTERNAL;
    if (tst->status == CN_OK) CN_TRY(store_start(ckpt_store(tst->ckp)));
    return tst->status;
}

/* A log written at the full arena changes more sequences than the table of a small arena holds: recovery there puts
 * them in the tree it publishes and opens, also after a crash in the middle of that recovery, and every next id
 * survives. */
CN_TEST(f_recover_seq_small_arena)
{
    struct ck_test *tst = &ck_test;
    bool verified = false;
    CN_CHECK(ck_start(tst, 52, "C:\\ck.db") && ck_create(tst));
    CN_CHECK(os_file_create_durable(tst->file, tst->path, &verified) == CN_OK && ck_recover(tst, 0) == CN_OK);
    CN_CHECK(tst->ckp->n_seqs > SEQ_GRAPHS);
    struct seq_many job = {.txn = ck_txn_put(tst, 3, 100)};
    CN_CHECK(job.txn != nullptr && buf_test_run(&tst->base, 1, seq_many_body, &job) && job.status == CN_OK);
    CN_CHECK(ck_commit(tst, job.txn, nullptr) == CN_OK && tst->ckp->log.next_block > 0);
    // Crash, then crash again at the first write of the small open's recovery.
    os_sim_crash(OS_SIM_CRASH_LOSE, 0);
    CN_CHECK(ck_temp_reopen(tst));
    os_sim_crash_at(OS_SIM_CALL_WRITE, os_sim_calls(OS_SIM_CALL_WRITE) + 1, OS_SIM_CRASH_LOSE, 0);
    CN_CHECK(recover_arena(tst, SEQ_SMALL_ARENA) != CN_OK);
    os_sim_fail_clear();
    CN_CHECK(ck_temp_reopen(tst));
    CN_CHECK(recover_arena(tst, SEQ_SMALL_ARENA) == CN_OK && tst->info.txns == 1 && tst->ckp->n_seqs < SEQ_GRAPHS);
    CN_CHECK(buf_test_run(&tst->base, 1, seq_many_check_body, tst->ckp));
    CN_CHECK(recover_arena(tst, SEQ_SMALL_ARENA) == CN_OK && tst->info.batches == 0);
    CN_CHECK(buf_test_run(&tst->base, 1, seq_many_check_body, tst->ckp));
    ck_stop(tst);
}

/* Worker: block 1 of the log run holds a written page, which os_sim then makes unreadable. */
static void damage_block1_body(void *arg, uint32_t, int *failed)
{
    struct ck_test *tst = arg;
    const uint64_t offset = FMT_LOG_RUN_OFFSET + FMT_PAGE_SIZE;
    memset(tst->base.scratch, 0x5A, FMT_PAGE_SIZE);
    os_io req = {
        .file = tst->file, .offset = offset, .buf = tst->base.scratch, .len = FMT_PAGE_SIZE, .op = OS_IO_WRITE};
    os_io *one = &req;
    CN_CHECK(os_io_submit(&one, 1) == CN_OK);
    sch_wait_io(tst->base.sch, &req);
    CN_CHECK(req.status == CN_OK && os_file_sync(tst->file) == CN_OK);
    os_sim_unreadable(tst->file, offset, FMT_PAGE_SIZE);
}

static cn_status recover_accept(struct ck_test *tst, uint32_t flags, uint64_t accept_block)
{
    ck_detach(tst);
    CN_TRY(ck_attach(tst, false));
    tst->flags = flags;
    tst->deps.accept_log_loss_block = accept_block;
    if (!buf_test_run(&tst->base, 1, recover_body, tst)) return CN_ERR_INTERNAL;
    return tst->status;
}

/* A good batch in block 0 and block 1 unreadable on every read: the open refuses, naming block 1; the flag naming any
 * other block changes nothing; naming block 1 replays block 0, drops from 1 and zeroes it, and the next open is plain.
 */
CN_TEST(f_recover_accept_loss_after_batch)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 53, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    const uint64_t csn = tst->ckp->root.ckpt_csn;
    struct txn *txn = ck_txn_put(tst, 3, 100);
    CN_CHECK(txn != nullptr && ck_commit(tst, txn, nullptr) == CN_OK && tst->ckp->log.next_block == 1);
    ck_detach(tst);
    CN_CHECK(ck_attach(tst, false) == CN_OK && buf_test_run(&tst->base, 1, damage_block1_body, tst));
    CN_CHECK(recover_accept(tst, 0, LOG_SCAN_ACCEPT_NONE) == CN_ERR_IO && tst->err.position == 1);
    CN_CHECK(recover_accept(tst, CKPT_OPEN_ACCEPT_LOG_LOSS, 0) == CN_ERR_IO && tst->err.position == 1);
    CN_CHECK(recover_accept(tst, CKPT_OPEN_ACCEPT_LOG_LOSS, 2) == CN_ERR_IO && tst->err.position == 1);
    CN_CHECK(recover_accept(tst, CKPT_OPEN_READ_ONLY | CKPT_OPEN_ACCEPT_LOG_LOSS, 1) == CN_ERR_IO);
    CN_CHECK(recover_accept(tst, CKPT_OPEN_ACCEPT_LOG_LOSS, 1) == CN_OK);
    CN_CHECK(tst->info.batches == 1 && tst->info.txns == 1 && tst->info.dropped_from_block == 1 &&
             tst->info.unreadable_blocks == 1 && tst->ckp->root.ckpt_csn == csn + 1);
    CN_CHECK(recover_accept(tst, 0, LOG_SCAN_ACCEPT_NONE) == CN_OK && tst->info.batches == 0 &&
             tst->info.unreadable_blocks == 0 && tst->ckp->root.ckpt_csn == csn + 1);
    ck_stop(tst);
}
