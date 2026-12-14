/* The background full check of a database whose root records corruption, as cn_db_health reports it. */
#include "engine_test.h"

#include "ckpt.h"

enum : uint32_t { PAGE = 4096 };

/* Waits for the check to leave RUNNING, at most a minute. */
static struct cn_db_health check_end(cn_db database)
{
    struct cn_db_health health = {.struct_size = sizeof health};
    for (uint32_t i = 0; i < 3000; i++) {
        if (cn_db_health(database, &health) != CN_OK || health.check_state != CN_HEALTH_CHECK_RUNNING) break;
        Sleep(20);
    }
    return health;
}

/* Flips one byte of the k-th copy of marker in the file, saving that page first; false when there is no k-th copy. */
static bool spoil(const char *path, const char *marker, uint32_t k, uint64_t *page_at, uint8_t *saved)
{
    FILE *file = fopen(path, "r+b");
    if (file == nullptr) return false;
    static uint8_t page[PAGE];
    size_t len = strlen(marker);
    uint32_t seen = 0;
    bool found = false;
    for (uint64_t at = 0; !found && fseek(file, (long)at, SEEK_SET) == 0 && fread(page, 1, PAGE, file) == PAGE;
         at += PAGE) {
        for (size_t i = 0; i + len <= PAGE && !found; i++) {
            if (memcmp(page + i, marker, len) != 0 || seen++ != k) continue;
            memcpy(saved, page, PAGE);
            page[i] ^= 0x20;
            *page_at = at;
            found = fseek(file, (long)at, SEEK_SET) == 0 && fwrite(page, 1, PAGE, file) == PAGE;
        }
    }
    fclose(file);
    return found;
}

static bool restore(const char *path, uint64_t page_at, const uint8_t *saved)
{
    FILE *file = fopen(path, "r+b");
    if (file == nullptr) return false;
    bool done = fseek(file, (long)page_at, SEEK_SET) == 0 && fwrite(saved, 1, PAGE, file) == PAGE;
    return fclose(file) == 0 && done;
}

/* A page that fails its checksum when a scan reads it is recorded and the record outlives the close; the next
 * read-write open checks the database in the background and reports PROBLEMS; with the page repaired, CLEAN. */
CN_TEST(u_api_health)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "health");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "UNWIND range(1, 3000) AS i CREATE (:N {s: 'MARK' + toString(100000 + i)})") == CN_OK);
    struct cn_db_health health = check_end(database);
    CN_CHECK(health.check_state == CN_HEALTH_CHECK_NONE && health.corruption_page == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);

    // The copy a scan reads: a copy in the log fails the open, a stale one fails no scan.
    static uint8_t saved[PAGE];
    uint64_t page_at = 0;
    bool recorded = false;
    for (uint32_t k = 0; !recorded && spoil(path, "MARK101500", k, &page_at, saved); k++) {
        cn_open_options options = {.struct_size = sizeof options, .flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                                   .memory_limit = 256ull << 20, .threads = 2};
        cn_error error;
        cn_status opened = cn_open(path, strlen(path), &options, &database, &error);
        if (opened == CN_ERR_CORRUPT_PAGE || opened == CN_ERR_CORRUPT_LOG)
            CN_CHECK(strcmp(cn_error_message(&error), "the database could not be opened") != 0);
        if (opened == CN_OK) {
            CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
            recorded = exec_text(conn, "MATCH (n:N) RETURN count(size(n.s))") == CN_ERR_CORRUPT_PAGE;
            CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
        }
        if (!recorded) CN_CHECK(restore(path, page_at, saved));
    }
    CN_CHECK(recorded);

    cn_recovery_info info = {.struct_size = sizeof info};
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_db_recovery_info(database, &info) == CN_OK);
    CN_CHECK(info.corruption_page != 0);
    health = check_end(database);
    if (health.check_state != CN_HEALTH_CHECK_PROBLEMS)
        printf("  spoiled: check state %u, problems %llu\n", health.check_state,
               (unsigned long long)health.check_problems);
    CN_CHECK(health.check_state == CN_HEALTH_CHECK_PROBLEMS && health.check_problems >= 1);
    CN_CHECK(health.corruption_page == info.corruption_page);
    CN_CHECK(cn_close(database) == CN_OK);

    // Repaired, the next open's check ends clean; the clean pass clears the record at the next checkpoint.
    CN_CHECK(restore(path, page_at, saved));
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    health = check_end(database);
    if (health.check_state != CN_HEALTH_CHECK_CLEAN)
        printf("  repaired: check state %u, problems %llu\n", health.check_state,
               (unsigned long long)health.check_problems);
    CN_CHECK(health.check_state == CN_HEALTH_CHECK_CLEAN && health.check_problems == 0);
    CN_CHECK(cn_close(database) == CN_OK);
#ifdef CKPT_CORRUPTION_CLEAR
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_db_recovery_info(database, &info) == CN_OK);
    CN_CHECK(info.corruption_page == 0 && check_end(database).check_state == CN_HEALTH_CHECK_NONE);
    CN_CHECK(cn_close(database) == CN_OK);
#endif
    DeleteFileA(path);
}
