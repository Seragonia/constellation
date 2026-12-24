/* The default busy timeout under a checkpoint, over the real engine. */
#include "ckpt_internal.h"
#include "engine_test.h"

/* A zero-initialized options struct writes 48 MB, over 10,000 pages, through the 8 MiB log in transactions of 500
 * nodes with a 900-byte inline string each, so log checkpoints run while the writes go on: no statement gets
 * CN_ERR_BUSY. */
CN_TEST(u_api_busy_default)
{
    char path[CN_TEST_PATH];
    scratch_path(path, sizeof path, "busy_default");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS, .struct_size = sizeof options};
    cn_db database;
    cn_conn conn;
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    static char text[1100];
    int k = snprintf(text, sizeof text, "UNWIND range(1, 500) AS i CREATE (:N {i: i, s: '");
    memset(text + k, 'x', 900);
    memcpy(text + k + 900, "'})", 4);
    uint64_t logged = 0;
    for (uint32_t i = 0; i < 110; i++) {
        CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
        CN_CHECK(exec_text(conn, text) == CN_OK);
        cn_commit_info info = {.struct_size = sizeof info};
        CN_CHECK(cn_commit(conn, &info, nullptr) == CN_OK);
        logged += info.log_bytes;
    }
    CN_CHECK(logged > 5 * (8ull << 20)); // the log was restarted by checkpoints several times
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
    cn_test_remove(path);
}

cn_status api_db_ckpt(cn_db handle, struct ckpt **out);

CN_TEST(u_api_reader_across_checkpoints)
{
    char path[CN_TEST_PATH];
    scratch_path(path, sizeof path, "reader_checkpoints");
    cn_open_options opts = {.struct_size = sizeof opts,
                            .threads = 2,
                            .memory_limit = 64ull << 20,
                            .flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                            .log_bytes = FMT_LOG_BYTES_MIN};
    cn_db db;
    cn_conn reader, writer;
    CN_CHECK(cn_open(path, strlen(path), &opts, &db, nullptr) == CN_OK);
    CN_CHECK(cn_connect(db, &reader, nullptr) == CN_OK && cn_connect(db, &writer, nullptr) == CN_OK);
    struct ckpt *ckp;
    CN_CHECK(api_db_ckpt(db, &ckp) == CN_OK);
    const char *count = "MATCH (n:A) RETURN count(n)";
    CN_CHECK(cn_begin(reader, CN_TXN_READ_ONLY, nullptr) == CN_OK && query_i64(reader, count) == 0);
    uint64_t start = buf_epoch(ckp->deps.buf, ckp->deps.db_slot);
    uint32_t writes = 20 * (FMT_LOG_BYTES_MIN / FMT_PAGE_SIZE);
    for (uint32_t i = 0; i < writes; i++) CN_CHECK(exec_text(writer, "CREATE (:A)") == CN_OK);
    CN_CHECK(buf_epoch(ckp->deps.buf, ckp->deps.db_slot) >= start + 20);
    CN_CHECK(query_i64(reader, count) == 0 && query_i64(writer, count) == writes);
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    CN_CHECK(cn_memory_stats(db, &stats) == CN_OK && stats.oldest_view_age_ms > 0);
    CN_CHECK(sm_file_pages(ckp->sm) * FMT_PAGE_SIZE < (32ull << 20));
    CN_CHECK(cn_rollback(reader) == CN_OK && query_i64(reader, count) == writes);
    CN_CHECK(cn_memory_stats(db, &stats) == CN_OK && stats.oldest_view_age_ms == 0);
    CN_CHECK(cn_disconnect(reader) == CN_OK && cn_disconnect(writer) == CN_OK && cn_close(db) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}
