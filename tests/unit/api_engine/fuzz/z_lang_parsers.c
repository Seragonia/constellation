/* libFuzzer: cn_prepare of any bytes, in the language that the first byte picks, on an in-memory database. The
 * statement compiles, or fails with a public status whose error names it, and no handle but the connection stays
 * open. */
#include "fuzz_api.h"

// NOLINTNEXTLINE(readability-identifier-naming,misc-use-internal-linkage): libFuzzer names its entry point
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

// NOLINTNEXTLINE(readability-identifier-naming)
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static cn_conn conn;
    static bool connected;
    if (size < 1) return 0;
    const cn_db database = fuzz_db();
    if (!connected) {
        FUZZ_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
        connected = true;
    }
    const uint32_t lang = CN_LANG_OPENCYPHER + data[0] % 6;
    cn_stmt stmt;
    cn_error err;
    const cn_status status = cn_prepare(conn, lang, (const char *)data + 1, size - 1, 0, &stmt, &err);
    fuzz_error_check(status, &err);
    if (status == CN_OK) {
        uint32_t params = 0;
        FUZZ_CHECK(cn_stmt_param_count(stmt, &params) == CN_OK);
        FUZZ_CHECK(cn_stmt_close(stmt) == CN_OK);
    }
    FUZZ_CHECK(fuzz_only_conns(database, 1));
    return 0;
}
