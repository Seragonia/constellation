/* A decimal of 1,000,000 digits that is bound, returned, stored, and read back after a reopen. */
#include "engine_test.h"

enum : uint32_t { DIGITS = 1000000, SCALE = 3, TEXT_LEN = DIGITS + 2 };

static char digits[DIGITS], text[TEXT_LEN], got[TEXT_LEN];

/* The cell is a large decimal whose lob is the text. */
static bool cell_is_text(cn_batch batch, uint32_t col)
{
    cn_value value = {0};
    cn_lob lob;
    uint64_t size = 0;
    uint32_t n = 0;
    bool ok = cn_batch_value(batch, col, 0, &value) == CN_OK && value.type == CN_TYPE_DECIMAL &&
              value.flags == CN_VALUE_LARGE && cn_lob_open(batch, col, 0, &lob, nullptr) == CN_OK;
    if (!ok) return false;
    ok = cn_lob_size(lob, &size) == CN_OK && size == TEXT_LEN;
    for (uint64_t off = 0; ok && off < size; off += n)
        ok = cn_lob_read(lob, off, got + off, 1u << 16, &n, nullptr) == CN_OK && n > 0;
    ok = ok && memcmp(got, text, TEXT_LEN) == 0;
    return cn_lob_close(lob) == CN_OK && ok;
}

static bool run(cn_conn conn, const char *query, const cn_value *bound, bool equal_column)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value same = {0};
    bool ok = cn_prepare(conn, CN_LANG_OPENCYPHER, query, strlen(query), 0, &stmt, nullptr) == CN_OK;
    ok = ok && cn_bind_value(stmt, "d", 1, bound) == CN_OK && cn_execute(stmt, &result, nullptr) == CN_OK;
    if (!ok) return false;
    ok = cn_result_next(result, &batch, nullptr) == CN_OK;
    if (ok) {
        ok = cell_is_text(batch, 0);
        if (equal_column)
            ok = ok && cn_batch_value(batch, 1, 0, &same) == CN_OK && same.type == CN_TYPE_BOOL && same.u.boolean;
        ok = cn_batch_release(batch) == CN_OK && ok;
    }
    return cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK && ok;
}

CN_TEST(x_api_roundtrip)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    for (uint32_t i = 0; i < DIGITS; i++) digits[i] = (char)('1' + i % 9);
    text[0] = '-';
    memcpy(text + 1, digits, DIGITS - SCALE);
    text[DIGITS - SCALE + 1] = '.';
    memcpy(text + DIGITS - SCALE + 2, digits + DIGITS - SCALE, SCALE);
    const cn_value big = {.type = CN_TYPE_DECIMAL,
                          .u.decimal = {.digits = digits, .digits_len = DIGITS, .scale = SCALE, .negative = 1}};
    scratch_path(path, sizeof path, "roundtrip");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(run(conn, "CREATE (n:D {d: $d}) RETURN n.d", &big, false));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(run(conn, "MATCH (n:D) RETURN n.d, n.d = $d", &big, true));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}
