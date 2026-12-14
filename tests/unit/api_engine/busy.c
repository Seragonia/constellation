/* The default busy timeout under a checkpoint, over the real engine. */
#include "engine_test.h"

/* A zero-initialized options struct writes 48 MB, over 10,000 pages, through the 8 MiB log in transactions of 500
 * nodes with a 900-byte inline string each, so log checkpoints run while the writes go on: no statement gets
 * CN_ERR_BUSY. */
CN_TEST(u_api_busy_default)
{
    char path[MAX_PATH];
    scratch_path(path, sizeof path, "busy_default");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options};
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
    DeleteFileA(path);
}
