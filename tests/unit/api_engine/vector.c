/* cn_value_text on vectors. */
#include "engine_test.h"

static bool text_is(const cn_value *value, uint32_t style, uint64_t offset, const char *want)
{
    char buf[256];
    uint32_t n = 0;
    uint8_t done = 0;
    return cn_value_text(value, style, offset, buf, sizeof buf, &n, &done) == CN_OK && done == 1 && n == strlen(want) &&
           memcmp(buf, want, n) == 0;
}

/* Each element kind prints as float64 or integer text, plainly and as JSON, from an offset. A cell from a statement
 * prints the same. An unknown element kind is refused. */
CN_TEST(u_api_engine_vector_text)
{
    const float f32[] = {1.5f, 2.0f, -3.0f};
    const uint8_t f16[] = {0x66, 0x3c, 0xff, 0x7b, 0x01, 0x00}; /* 1.0996094, 65504, the smallest subnormal */
    const int8_t i8[] = {-128, 7};
    const double f64[] = {0.1};
    cn_value v = {.type = CN_TYPE_VECTOR, .u.vector = {.element = CN_VEC_F32, .dim = 3, .data = f32}};
    CN_CHECK(text_is(&v, CN_TEXT_PLAIN, 0, "[1.5, 2.0, -3.0]") && text_is(&v, CN_TEXT_JSON, 0, "[1.5,2.0,-3.0]"));
    CN_CHECK(text_is(&v, CN_TEXT_PLAIN, 6, "2.0, -3.0]"));
    v.u.vector = (typeof(v.u.vector)){.element = CN_VEC_F16, .dim = 3, .data = f16};
    CN_CHECK(text_is(&v, CN_TEXT_PLAIN, 0, "[1.099609375, 65504.0, 5.9604644775390625E-8]"));
    v.u.vector = (typeof(v.u.vector)){.element = CN_VEC_I8, .dim = 2, .data = i8};
    CN_CHECK(text_is(&v, CN_TEXT_JSON, 0, "[-128,7]"));
    v.u.vector = (typeof(v.u.vector)){.element = CN_VEC_F64, .dim = 1, .data = f64};
    CN_CHECK(text_is(&v, CN_TEXT_PLAIN, 0, "[0.1]"));
    v.u.vector.dim = 0;
    CN_CHECK(text_is(&v, CN_TEXT_PLAIN, 0, "[]"));
    v.u.vector.element = 9;
    char buf[8];
    uint32_t n = 0;
    uint8_t done = 0;
    CN_CHECK(cn_value_text(&v, CN_TEXT_PLAIN, 0, buf, sizeof buf, &n, &done) == CN_ERR_ARGUMENT);

    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    scratch_path(path, sizeof path, "vector_text");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    const char *query = "RETURN vector([1.5, 2, -3], 'f32') AS v";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, query, strlen(query), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &v) == CN_OK && text_is(&v, CN_TEXT_PLAIN, 0, "[1.5, 2.0, -3.0]"));
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}
